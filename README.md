# BranchDB

A small educational relational database with Git-like versioning: commits, branches, diff
and three-way merge — for table rows instead of source files.

Written in C++20 with its own on-disk storage engine. No SQLite, no third-party
dependencies.

## Features

- Tables with `INTEGER`, `TEXT` and `BOOLEAN` columns and a primary key (composite keys
  are supported).
- A limited SQL dialect: `CREATE TABLE`, `INSERT`, `SELECT` with simple conditions,
  `UPDATE`, `DELETE`.
- `COMMIT` atomically saves all pending changes as an immutable snapshot; `ROLLBACK`
  discards them.
- Branches: create, switch, view history, read data as of any old commit.
- `DIFF` between two states: added, changed and removed rows.
- Three-way `MERGE` by primary key: independent changes merge automatically, different
  changes to the same row become conflicts that are resolved explicitly.
- CSV import and export.
- Crash safety: an interrupted write never leaves the database in a half-written state.

## How it works

The database is a single file of 4 KiB pages. Rows live in a B+tree keyed by the primary
key. Pages are never modified in place: a change writes a modified copy of the page to the
end of the file, together with the path up to the tree root (copy-on-write).

This one decision gives everything else:

- old pages stay intact, so every commit remains readable forever;
- versions share all unchanged pages, so a commit is cheap and creating a branch copies
  nothing;
- a commit becomes visible by overwriting one of two meta pages, so a crash leaves either
  the old state or the new one, never something in between.

The price is that the file only grows; there is no garbage collection yet.

See [DESIGN.md](DESIGN.md) for the storage format, command semantics, measurements and
the list of correctness checks.

## Build and run

Requires a C++20 compiler and `make`. Tested on macOS / Apple Silicon (clang 17).

```bash
make                # builds build/branchdb
make test           # runs the test suite
make demo           # runs the demo: a clean merge and a merge with conflicts
make bench ROWS=1000000
```

```bash
build/branchdb mydb                        # interactive shell; creates the database if missing
build/branchdb mydb -c "SELECT * FROM t;"  # run statements and exit
build/branchdb mydb --echo -f script.sql   # run a script
```

## Example

```sql
CREATE TABLE products (id INTEGER PRIMARY KEY, name TEXT NOT NULL, price INTEGER);
INSERT INTO products VALUES (1, 'bolt', 300), (2, 'nut', 120);
COMMIT 'initial catalog';

BRANCH supplier;
CHECKOUT supplier;
UPDATE products SET price = 130 WHERE id = 2;
COMMIT 'supplier prices';

CHECKOUT main;
UPDATE products SET price = 310 WHERE id = 1;
COMMIT 'our prices';

DIFF main supplier;
MERGE supplier;                 -- different rows were changed: merges automatically
SELECT * FROM products;
SELECT * FROM products AS OF main~1;   -- the state before the merge
LOG;
```

If both branches change the same row differently, `MERGE` stops and reports conflicts:

```sql
CONFLICTS;
RESOLVE products (1) USING THEIRS;   -- or OURS, DELETE, VALUES (...)
MERGE COMMIT;                        -- or MERGE ABORT
```

## Commands

| Group | Commands |
|---|---|
| SQL | `CREATE TABLE`, `INSERT`, `SELECT ... [AS OF ref] [WHERE ...] [LIMIT n]`, `UPDATE`, `DELETE`, `TABLES`, `DESCRIBE` |
| Transactions | `COMMIT ['message']`, `ROLLBACK`, `STATUS` |
| Branches and history | `BRANCH name [AT ref]`, `BRANCHES`, `CHECKOUT name`, `LOG`, `DIFF [ref [ref]]` |
| Merge | `MERGE branch`, `CONFLICTS`, `RESOLVE ...`, `RESOLVE ALL USING OURS\|THEIRS`, `MERGE COMMIT`, `MERGE ABORT` |
| Import and export | `IMPORT 'file.csv' INTO t [MODE INSERT\|UPSERT\|REPLACE]`, `EXPORT t [AS OF ref] TO 'file.csv'` |
| Maintenance | `CHECK` |

## Limitations

- Local, single process, console only; no network, no `JOIN`, no schema changes after a
  table is created.
- No garbage collection: the file only grows.
- A row must fit into 1 KiB.
- Uncommitted changes and an unfinished merge live in memory and are lost on exit.

## Project layout

```
src/storage/   file, pages, pager, copy-on-write B+tree
src/types/     values, schemas, key and row encoding
src/version/   commits, branches, diff, merge, the Database facade
src/sql/       tokenizer, parser, executor
src/io/        CSV import and export
src/cli/       the command-line shell
tests/         the test suite
bench/         the benchmark
demo/          the demo scenario
```
