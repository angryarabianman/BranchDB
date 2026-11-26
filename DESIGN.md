# BranchDB — design

A local single-process database: ordinary tables and SQL, plus commits, branches, diff and
three-way merge modelled on Git. C++20, no third-party dependencies.

```bash
make            # build/branchdb
make test       # 54 tests, ~8 s
make demo       # "supplier catalog" scenario: a clean merge and a merge with conflicts
make bench ROWS=1000000
build/branchdb mydb                    # REPL; the database is created if it does not exist
build/branchdb mydb --echo -f script.sql
```

Only a C++20 compiler and `make` are required. Tested on macOS / Apple Silicon (clang 17).

---

## 1. Key decisions

| Question | Decision | Why |
|---|---|---|
| Data structure | Copy-on-write B+tree (as in LMDB) | A snapshot is one root page number; shared subtrees are shared for free |
| File | A single append-only page file | Old versions are never overwritten → snapshots are immutable by construction |
| Atomicity | Two meta pages with a CRC, switched by one write | No WAL needed: either the new meta is valid or the old one is in effect |
| Versions | A commit is a record with a catalog root and parents (DAG) | A branch is a name → commit id; creating a branch is one record in the refs tree |
| Refs and history | Also B+trees in the same file | Data, branches and HEAD change in one atomic meta switch |
| Row matching | By the encoded primary key | Tree key = PK, `memcmp` order = value order |
| Uncommitted changes | Pages beyond the durable part of the file | ROLLBACK and crash recovery are the same thing: drop the tail |

Deliberate simplifications of the first version:

- The working state (uncommitted changes and an unfinished merge) lives within one
  process. Exiting without `COMMIT` equals `ROLLBACK`.
- `CHECKOUT` and `MERGE` require a clean working state (`BRANCH` does not).
- An encoded row must fit into a leaf: key ≤ 512 bytes, key + value ≤ 1 KiB. There are no
  overflow pages for long `TEXT` values.
- There is no garbage collection (section 6).
- `UPDATE` cannot change primary key columns; there is no `DROP`/`ALTER`.

---

## 2. Layers

```
cli/        REPL and batch mode
sql/        lexer → parser → AST → executor
io/         CSV import/export
version/    Database (facade), catalog, commits, refs, diff, merge
types/      Value, TableSchema, key and row codecs
storage/    File → Pager (pages, meta, recovery) → BTree (COW)
common/     Error, ByteWriter/Reader, CRC32C
```

Dependencies go strictly top-down. `storage` knows nothing about tables or commits: it is
a "versioned store of key→value trees". `version` knows nothing about SQL. The only entry
point for the upper layers is `version/database.h`.

---

## 3. Storage format

### 3.1 File

The database directory contains a single file `data.bdb`: a sequence of 4096-byte pages.
`PageId` is the page number (u64). Pages 0 and 1 are the meta slots. `PageId 0` also means
"empty tree" (page 0 can never be a tree root). An exclusive `flock` is taken on the file:
a second process cannot open the database.

Common page header (16 bytes, little-endian):

```
0   u32  crc32c   checksum of bytes [4, 4096)
4   u8   type     1=Meta 2=Leaf 3=Branch
5   u8   level    tree nodes: 0 for a leaf, child level + 1 for an inner node
6   u16  count    number of records
8   u16  free_end start of the record area (grows downwards)
10  u16  live     total size of live records (deletions leave holes)
12  u8[4] reserved
```

The CRC is written every time a page is written to the file and verified every time a page
is read from the file. A mismatch is a `Corruption` error, not silent damage.

### 3.2 Meta page

```
magic "BRDB0001" | u32 format_version | u32 page_size
u64 txn_id          monotonic counter of meta switches
u64 page_count      durable file size in pages
u64 refs_root       tree: branch name → CommitId; key "\0HEAD" → current branch name
u64 commits_root    tree: CommitId (BE u64) → commit record
u64 next_commit_id
```

Transaction number `N` writes the meta into slot `N % 2`. On open, the valid slot
(magic + version + page size + CRC) with the larger `txn_id` is used.

### 3.3 B+tree nodes

A slotted page: the header is followed by an array of `u16` offsets (sorted by key);
records grow from the end of the page.

- Leaf: record = `u16 klen | u16 vlen | key | value`.
- Branch: record = `u16 klen | u64 child | key`; the key is the lower bound of the child's
  keys. The key of record 0 is ignored during search (it means −∞).

Balancing: an overflowing node is split (an append at the end does not split in half, so
sequential loading produces full leaves: ~51 bytes per row of the example with 44 bytes of
payload). On deletion, a node that is less than a quarter full is merged with a sibling if
together they take at most ¾ of a page; empty nodes are removed; a root with a single
child is dropped. All leaves are always at the same depth. Records are not borrowed from
siblings.

Leaves are not linked: with COW, sibling links would force copying the whole chain. The
cursor walks the tree using a stack of the path from the root.

### 3.4 Encoding

The key (PK, composite keys are supported) preserves order under bytewise comparison:

- `INTEGER`: 8 bytes big-endian with the sign bit inverted;
- `BOOLEAN`: 1 byte;
- `TEXT`: bytes, `0x00` → `0x00 0xFF`, terminator `0x00 0x00` (bytewise comparison).

The value is the whole row: a NULL bitmap followed by the fields (`INTEGER` i64 LE,
`BOOLEAN` u8, `TEXT` u32 length + bytes). PK columns cannot be NULL.

### 3.5 Logical objects

```
meta ─┬─ refs_root ────► B+tree { "main" → 7, "supplier" → 9, "\0HEAD" → "main" }
      └─ commits_root ─► B+tree { 7 → Commit, 9 → Commit, ... }

Commit { id, parents[0..2], catalog_root, timestamp, message }
catalog_root ─► B+tree { "products" → TableInfo{schema, data_root, row_count} }
data_root ────► B+tree { encodeKey(pk) → encodeRow(row) }
```

A database snapshot is fully defined by a single `catalog_root`. If two snapshots have the
same page in some place, everything below it is identical — data sharing and the fast diff
are built on this.

`CommitId` is a sequence number (`c12`). Numbers grow along any chain of parents; history
traversals rely on that.

---

## 4. Writing, atomicity, recovery

### 4.1 Copy-on-write

A page with `id < meta.page_count` is **immutable**. A page with a larger number was
created by the current transaction and is modified in place.

Changing a leaf: if the leaf is immutable it is copied into a new page, then the path to
the root is copied (tree height pages per "cold" write). Further changes in the same
transaction create no more copies. Writing a value equal to the stored one copies nothing.
A tree operation takes the old root and returns the new one: `root' = put(root, k, v)`.

Savepoints inside a transaction. Because a transaction modifies its own pages in place, an
old root inside the transaction is not a snapshot. The pager therefore has a freeze mark:
`freeze()` moves it to the end, after which all pages written by the transaction so far
are immutable too, and `rollbackTo(mark)` discards everything allocated later. This is
used for CSV import (one savepoint for the whole file).

Memory is bounded: the page cache is an LRU of 65536 pages (256 MiB). Pages that are
referenced are not evicted. Dirty pages are spilled to the file tail (beyond `page_count`)
on eviction; that region is garbage until a commit.

### 4.2 Meta switch (the only way to make anything durable)

```
1. write all dirty pages to the file tail
2. fsync (F_FULLFSYNC on macOS)
3. write the new meta into slot txn_id % 2 (with the new page_count and roots)
4. fsync
```

`COMMIT`, `MERGE COMMIT`, branch creation, `CHECKOUT` and fast-forward all go through this
procedure. If it is interrupted by an I/O error, the pager refuses to work further ("close
and reopen the database"): it is unknown whether the meta reached the disk, and page
numbers it may refer to must not be reused.

### 4.3 Recovery on open

1. Read both meta slots and take the valid one with the larger `txn_id`. If none is valid,
   the file is not a database or is damaged.
2. If the file is shorter than `page_count` pages it is an error; if longer, truncate it
   (the tail is the debris of an interrupted transaction).

| Crash | State after reopening |
|---|---|
| during steps 1–2 | the old meta is valid, the tail is truncated → state before the transaction |
| during step 3 (torn meta write) | the CRC of the new slot does not match → old meta |
| after step 3, before step 4 completes | either of the two metas; both are consistent with their pages |

A crash between file creation and the first transaction leaves a valid empty file;
initialization (root commit `c0`, branch `main`) is completed on open.

### 4.4 How this is verified

The pager works through the `File` interface. `CrashSimFile` is an in-memory file that
stops at the N-th write/`sync` operation and can produce three disk images: all writes
arrived (the last one torn at a given byte); nothing after the last `sync` arrived; an
arbitrary subset of the unsynced writes arrived. The tests enumerate **every** N and every
image — see section 9.

---

## 5. Command semantics

Commands end with `;`. Keywords are case-insensitive, `--` starts a comment. `<ref>` is a
branch name, `HEAD`, a commit id (`c12`), or any of them with `~N` (the N-th ancestor
along the first parent). Branch names are identifiers `[A-Za-z_][A-Za-z0-9_]*`.

### 5.1 SQL

```sql
CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT NOT NULL, active BOOLEAN);
CREATE TABLE t (a INTEGER, b TEXT, v TEXT, PRIMARY KEY (a, b));
INSERT INTO t [(cols)] VALUES (...), (...);
SELECT * | cols | COUNT(*) FROM t [AS OF <ref>] [WHERE cond] [LIMIT n];
UPDATE t SET col = literal, ... [WHERE cond];
DELETE FROM t [WHERE cond];
TABLES;   DESCRIBE t;
```

- `cond`: comparisons `col (= != <> < <= > >=) literal`, `col IS [NOT] NULL`, connectives
  `AND`/`OR`/`NOT`, parentheses. Logic is two-valued: a comparison with NULL is false.
- Literals: integers, `'string'` (`''` is a quote), `TRUE`/`FALSE`, `NULL`.
- The result of `SELECT` is ordered by primary key.
- Access path: `AND`-ed conditions that fix a PK prefix by equalities and possibly bound
  the next key column by a range are turned into an index key range. The full condition is
  still checked on every row.
- `INSERT` with an existing PK is an error. `UPDATE` of a PK column is an error.
- Statement atomicity: `INSERT`/`UPDATE`/`DELETE` first collect and validate everything
  they are going to write and only then write. A failing statement changes nothing.
  (A savepoint per statement would cost another copy of the path.)
- A table must have a primary key.
- `CREATE TABLE` is allowed on any branch; a merge carries over a table that appeared on
  one side as a whole. Tables with the same name and different schemas are a merge error.

### 5.2 Versioning

| Command | Effect |
|---|---|
| `COMMIT ['msg'];` | Atomically creates a commit from the working state and advances the current branch. An error if nothing changed (inserting and deleting the same row is not a change) |
| `ROLLBACK;` | Discards uncommitted changes (and an unfinished merge) |
| `STATUS;` | Current branch, HEAD, number of changed rows per table, merge state |
| `BRANCH name [AT <ref>];` | Creates a branch at a commit (HEAD by default). One record in the refs tree |
| `BRANCHES;` | Lists branches |
| `CHECKOUT name;` | Switches the current branch (remembered in the file) |
| `LOG [<ref>] [LIMIT n];` | History from a commit along its parents, newest first |
| `DIFF;` | Working state against HEAD |
| `DIFF <ref> [<ref>] [TABLE t] [LIMIT n];` | `+` added, `-` removed, `~` changed (changed columns are shown). With one argument: against the working state |
| `CHECK;` | Integrity check of the whole history |

A new database is created with the branch `main` and an empty root commit `c0`.

### 5.3 Diff

A synchronized walk over two trees in key order. The cursors are "lazy": before entering a
subtree, the page numbers are compared. If the same page is ahead on both sides it is
skipped **without being read**. If the pages differ, the one at the higher level is opened
(both when the levels are equal) so that the levels converge: an identical page can only
be met at the same level.

Cost ≈ number of differing pages × height, not the table size.

### 5.4 Merge

`MERGE <branch>;` merges a branch into the current one. `base` is the common ancestor (the
one with the largest id if there are several candidates), `ours` is HEAD, `theirs` is the
branch being merged.

- `theirs` is an ancestor of `ours`: nothing to do.
- `ours` is an ancestor of `theirs`: fast-forward, the branch is simply moved.
- Otherwise `diff(base, theirs)` is walked for every table; for each such key `ours` is
  looked up:

| base | ours | theirs | Result |
|---|---|---|---|
| A | A | B | B (take their change) |
| A | B | A | B (keep ours) |
| A | B | B | B (same change) |
| A | B | C | **conflict** modify/modify |
| A | — | A | deleted |
| A | A | — | deleted |
| A | — | — | deleted |
| A | B | — | **conflict** modify/delete |
| A | — | B | **conflict** delete/modify |
| — | B | — | B |
| — | — | B | B |
| — | B | B | B |
| — | B | C | **conflict** add/add |

The result is built in the working state on top of `ours`, so the cost is proportional to
the changes of the branch being merged. A table that our side did not touch is taken from
their side as a whole without copying pages.

- No conflicts → a merge commit with two parents is created right away.
- Conflicts → the database enters the "merging" state: the clean part is already applied
  to the working state, conflicting rows are still "ours", ordinary writes are forbidden.

```sql
CONFLICTS;                                   -- table, key, kind, base/ours/theirs, resolution
RESOLVE t (1) USING OURS;                    -- or THEIRS
RESOLVE t (1) USING DELETE;
RESOLVE t (1) USING VALUES (1, 'x', TRUE);   -- the PK must match the conflict key
RESOLVE ALL USING THEIRS;                    -- everything not resolved yet
MERGE COMMIT ['msg'];                        -- an error while unresolved conflicts remain
MERGE ABORT;
```

A resolution is applied to the working state immediately and can be changed until
`MERGE COMMIT`. A merge is applied as a whole: nothing is durable before `MERGE COMMIT`,
which itself is one meta switch. A crash or exit in the middle equals `MERGE ABORT`.

### 5.5 Import and export

```sql
IMPORT 'file.csv' INTO t [MODE INSERT | UPSERT | REPLACE];
EXPORT t [AS OF <ref>] TO 'file.csv';
```

CSV per RFC 4180; the first line is a header with column names (in any order; missing
columns are NULL). An empty unquoted field is NULL, `""` is an empty string. `BOOLEAN` is
`true`/`false`.

- `INSERT` — new keys only, a duplicate is an error;
- `UPSERT` — insert or replace; if a key repeats in the file, the last one wins;
- `REPLACE` — the table becomes equal to the file: rows missing from the file are deleted;
  a repeated key in the file is an error. The mode for "a new supplier catalog".

An import is one statement: on an error in any line (reported with the file line number)
nothing is applied. Rows equal to the stored ones are not rewritten, so re-importing an
almost unchanged file barely grows the database.

---

## 6. File growth

The file only grows. Every durable action appends the changed leaves, the path from them
to the root and new versions of the catalog, commit-tree and refs pages. Measurements
(a table of 1M rows, ~50 bytes per row):

| Action | File growth |
|---|---|
| branch creation | 4 KiB (one refs-tree page) |
| `CHECKOUT` | 4 KiB |
| commit with 1 changed row | 24 KiB |
| commit of 0.1 % random rows (1000) | 4.0 MiB — almost every row is in its own leaf |
| commit of 10 % random rows | 48 MiB — every leaf is touched, the table is rewritten |

The unit of copying is a page (~80 rows), so sparse random changes cost a page per row,
not a row per row.

The space of rolled-back transactions is reused. Pages unreachable from any branch and
previous versions of the service-tree pages are not freed. The postponed solution is
`VACUUM`: copy the pages reachable from all branches into a new file and atomically rename
it. `CHECK` reports the share of reachable pages.

---

## 7. Measurements

`make bench ROWS=N`. macOS, Apple Silicon, SSD, 256 MiB cache. Row:
`(id INTEGER, name TEXT ~14 bytes, price INTEGER, active BOOLEAN)`.

| Operation | 1M rows | 10M rows |
|---|---|---|
| insert, ascending keys | 2.8M rows/s | 2.3M rows/s |
| commit of the load | 0.22 s, file 48 MiB | 2.7 s, file 490 MiB |
| insert, random keys (N/4) | 1.6M rows/s | 1.0M rows/s |
| opening the database | 5.7 ms | 31 ms |
| point read, cold | 56 µs, 4 pages | 66 µs, 5 pages |
| point read, random keys | 1.9 µs | 8.7 µs |
| full scan | 17M rows/s | 5.2M rows/s |
| commit of 1 changed row | 10 ms, +24 KiB | 18 ms, +28 KiB |
| branch creation | 8.9 ms, +4 KiB | 8.9 ms, +4 KiB |
| diff, 0.001 % changed | 1.3 ms, 74 pages | 11 ms, 754 pages |
| merge, 0.001 % changed | 9.3 ms, 46 pages | 19 ms, 406 pages |
| diff, 0.1 % changed | 54 ms, 3.8K pages | 0.49 s, 38K pages |
| merge, 0.1 % changed | 52 ms | 0.45 s |
| diff, 10 % changed | 0.32 s | 3.4 s |
| merge, 10 % changed | 0.77 s | 7.9 s |
| merge with conflicts (N/1000) + resolution + commit | 30 ms | 0.23 s |
| CSV export | 3.8M rows/s | 2.4M rows/s |
| re-import of the same file, `REPLACE` | 1.4M rows/s, +0 KiB | 0.72M rows/s, +0 KiB |
| `CHECK` of the whole history (16 commits) | 0.5 s | 12 s |
| final file size | 239 MiB | 2.4 GiB |

What this shows:

- The time of a small commit and of branch creation is dominated by two `fsync` calls
  (~8 ms on this machine) and barely depends on the table size.
- Diff and merge scale with the number of touched pages, not the table size: on 10M rows
  with 100 changed rows the diff reads 754 pages out of 125K.
- With 10 % random changes every leaf is touched and data sharing no longer helps — the
  expected limit of the approach.
- On 10M rows the table (490 MiB) does not fit into the cache (256 MiB): random reads and
  writes slow down several times, and changing 10 % of the rows with a commit takes 20 s
  against 0.5 s on 1M.

---

## 8. Known limitations and what is next

- No `VACUUM`; the file grows (section 6).
- No overflow pages: a row is ≤ 1 KiB, and so is a table definition.
- The common-ancestor search and `isAncestor` walk the whole history — O(number of commits).
- `IMPORT ... MODE REPLACE` keeps the set of file keys in memory; `CHECK` keeps a record
  per reachable page in memory.
- The crash model covers lost and torn writes. Silent data corruption (bit rot) is only
  detected by the CRC, not repaired.
- The format assumes little-endian; other platforms were not tested.
- Next in line: `VACUUM`, overflow pages, `ORDER BY`, secondary indexes, keeping an
  unfinished merge across runs.

---

## 9. Correctness checks

`make test` — 54 tests in `tests/`, no external dependencies.

**Storage**

- `pager_crash_at_every_operation` — a scenario of 4 transactions (with a rollback and
  with pages spilled to disk before the commit) is interrupted at every file operation,
  with four lengths of the torn write; for each of the 5 disk images the database must
  open exactly in the state of the last completed transaction or of the one in progress,
  all pages must be intact, and it must accept further writes.
- `btree_random_against_model` — 30K random inserts, replacements and deletions
  (variable-length records, keys up to 400 bytes, a 16-page cache) are checked against
  `std::map`; every previously committed version reads the same as at commit time,
  including after the file is reopened.
- `btree_copy_on_write_touches_only_the_path` — changing one row adds exactly
  "tree height" pages.
- corruption detection: a flipped bit in a page, a truncated file, garbage.

**Versioning**

- `db_merge_random_against_model` — random histories on two branches; the merge result,
  the set of conflicts and the three versions of every conflicting row are checked against
  the definition of a three-way merge computed on `std::map`.
- `merge_row_decision_table` — the single-row rule is checked by enumerating all 64
  combinations of base/ours/theirs.
- `db_diff_random_and_selective` — the diff is checked against a naive comparison of full
  dumps while reading less than a third of the table's pages.
- `db_merge_conflicts_and_resolution` — all four kinds of conflicts, every way of
  resolving them, abort, the ban on writes during a merge, exit without `MERGE COMMIT`.
- `db_crash_at_every_operation` — the scenario "table → commit → branch → edits on both
  branches → merge with conflicts → fast-forward" is interrupted at every file operation;
  after reopening, the branches, HEAD and the contents of all branches must match the
  state before or after the interrupted step, and `CHECK` must pass.
- `db_real_file_survives_kill` — a child process commits batches of rows in a loop and
  receives `SIGKILL` at a random moment; after 8 rounds the file contains only whole
  batches, nothing committed is lost, and `CHECK` passes.
- `db_check_detects_damage` — a flipped bit in a page is detected on open or by `CHECK`.

**SQL and CSV**

- `sql_access_path_matches_brute_force` — 600 random `WHERE` clauses over a table with a
  composite key: choosing an index range loses no rows.
- atomicity of `INSERT`/`UPDATE`/`IMPORT` on an error in the middle; all syntax errors;
  CSV with commas, quotes, line breaks, NULL and the empty string, there and back;
  `REPLACE` of an almost unchanged 20K-row file adds fewer than 20 pages.

---

## 10. Demo

`make demo` (scripts and CSV files are in `demo/`):

1. The catalog is loaded from CSV and committed to `main`.
2. The supplier's December price list is imported into the branch `supplier_dec` in
   `REPLACE` mode, reviewed (`STATUS`, `DIFF`, a query for suspicious prices) and
   committed. Meanwhile the shop edits other rows on `main`. `MERGE` combines both sides
   automatically.
3. The January price list goes to the branch `supplier_jan` while the shop changes the
   same rows. `MERGE` stops at four conflicts — one of each kind; they are resolved with
   `THEIRS`, `OURS`, `DELETE` and `VALUES (...)`, followed by `MERGE COMMIT`. At the end:
   the history, a read of an old version, an export and `CHECK`.
