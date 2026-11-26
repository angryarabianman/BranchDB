#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "storage/btree.h"
#include "storage/pager.h"
#include "types/schema.h"
#include "types/value.h"
#include "version/catalog.h"
#include "version/commit.h"
#include "version/diff.h"
#include "version/merge.h"
#include "version/refs.h"

namespace branchdb {

// A read-only view of the database: a commit or the working state.
// A commit snapshot is valid forever. The working snapshot returned by working() is valid
// until the next write.
struct Snapshot {
    PageId catalogRoot = kNullPage;
};

// Bounds of a primary-key scan, as encoded keys. Empty optional = unbounded.
struct KeyRange {
    std::optional<std::string> lower; // inclusive
    std::optional<std::string> upper; // exclusive
};

struct BranchInfo {
    std::string name;
    CommitId commit = 0;
    bool current = false;
};

struct Status {
    std::string branch;
    CommitId head = 0;
    std::vector<TableDiff> changes; // working state vs HEAD, counters only; empty = clean
    bool merging = false;
    std::string mergingBranch;
    size_t conflictsTotal = 0;
    size_t conflictsUnresolved = 0;
};

enum class MergeStatus { AlreadyUpToDate, FastForward, Merged, Conflicts };

struct MergeResult {
    MergeStatus status = MergeStatus::AlreadyUpToDate;
    std::optional<CommitId> commit; // new HEAD for FastForward / Merged
    CommitId base = 0;
    uint64_t rowsTakenFromTheirs = 0;
    size_t conflicts = 0;
};

enum class WriteMode {
    Insert, // key must be new
    Upsert, // insert or replace
};

// The engine facade: everything above (SQL executor, CSV, CLI, tests, benchmarks) uses
// only this class. One Database object = one session = the single writer.
//
// Working state. DML modifies an uncommitted working snapshot that starts equal to HEAD.
// commit() makes it a new commit; rollback() resets it to HEAD. Closing the database
// without commit discards it. checkout() and merge() require a clean working state.
//
// Savepoints. beginStatement()/endStatement()/abortStatement() bracket a multi-row
// operation that may fail halfway (CSV import): abort restores the working state exactly.
// A savepoint freezes the pages written so far (Pager::freeze), so the first change after
// it copies its tree path again — use it per bulk operation, not per row.
class Database {
public:
    struct Options {
        Pager::Options pager;
    };

    static constexpr const char* kDataFileName = "data.bdb";
    static constexpr size_t kMaxMessageSize = 500;

    // `directory` holds the data file. create() fails if a database already exists there;
    // it makes branch "main" with an empty root commit c0.
    static std::unique_ptr<Database> create(const std::string& directory, Options options);
    static std::unique_ptr<Database> create(const std::string& directory) { return create(directory, Options()); }
    static std::unique_ptr<Database> open(const std::string& directory, Options options);
    static std::unique_ptr<Database> open(const std::string& directory) { return open(directory, Options()); }
    static bool exists(const std::string& directory);
    // For tests: run on any File (e.g. CrashSimFile).
    static std::unique_ptr<Database> createOn(std::unique_ptr<File> file, Options options);
    static std::unique_ptr<Database> createOn(std::unique_ptr<File> file) { return createOn(std::move(file), Options()); }
    static std::unique_ptr<Database> openOn(std::unique_ptr<File> file, Options options);
    static std::unique_ptr<Database> openOn(std::unique_ptr<File> file) { return openOn(std::move(file), Options()); }

    ~Database();

    // ---- Snapshots and refs ----

    Snapshot working();
    Snapshot head() const { return Snapshot{headCatalog_}; }
    const std::string& currentBranch() const { return branch_; }
    CommitId headCommit() const { return head_; }
    // Resolves "<branch>", "HEAD", "c<id>", and any of them followed by "~N"
    // (N-th first-parent ancestor). Throws NotFound.
    CommitId resolve(std::string_view ref) const;
    Commit getCommit(CommitId id) const;
    Snapshot snapshotAt(CommitId commit) const;

    // ---- Schema ----

    void createTable(const TableSchema& schema);
    std::optional<TableInfo> findTable(Snapshot snapshot, std::string_view table) const;
    TableInfo getTable(Snapshot snapshot, std::string_view table) const; // throws NotFound
    std::vector<TableInfo> listTables(Snapshot snapshot) const;

    // ---- Rows ----

    std::optional<Row> getRow(Snapshot snapshot, std::string_view table,
                              const std::vector<Value>& key) const;
    // Calls `onRow` for rows in primary-key order until it returns false.
    void scan(Snapshot snapshot, std::string_view table, const KeyRange& range,
              const std::function<bool(const Row&)>& onRow) const;
    // Same, with the encoded key of each row.
    void scanRaw(Snapshot snapshot, const TableInfo& table, const KeyRange& range,
                 const std::function<bool(std::string_view key, std::string_view value)>& onRecord) const;

    void beginStatement();
    void endStatement();
    void abortStatement();

    // Insert mode throws Constraint if the key exists. Returns what happened to the row.
    PutResult writeRow(std::string_view table, const Row& row, WriteMode mode);
    // Returns false if there was no such row.
    bool deleteRow(std::string_view table, const std::vector<Value>& key);
    bool deleteRowByEncodedKey(std::string_view table, std::string_view key);

    // ---- Versioning ----

    // True if the working state differs from HEAD (row by row, not just by page ids).
    bool hasChanges();
    CommitId commit(const std::string& message); // throws State if nothing changed
    void rollback();                             // also aborts a merge in progress
    Status status();

    void createBranch(std::string_view name, std::optional<CommitId> at = std::nullopt);
    void checkout(std::string_view branch);
    std::vector<BranchInfo> branches() const;
    std::vector<Commit> log(CommitId from, size_t limit) const;

    std::vector<TableDiff> diff(Snapshot a, Snapshot b, const DiffOptions& options = {});

    // ---- Merge ----

    // Merges `branch` into the current branch. Without conflicts the merge is committed
    // right away; with conflicts the database enters the merging state, in which ordinary
    // writes are rejected until commitMerge() or abortMerge().
    MergeResult merge(std::string_view branch);
    bool isMerging() const { return merge_.has_value(); }
    const MergeState& mergeState() const; // throws State if not merging
    // `key` in primary-key order. The choice is applied to the working state at once and
    // may be changed until the merge is committed.
    void resolveConflict(std::string_view table, const std::vector<Value>& key,
                         const Resolution& resolution);
    // Resolves every still unresolved conflict; returns how many. Kind must not be Custom.
    size_t resolveAll(Resolution::Kind kind);
    CommitId commitMerge(const std::string& message); // empty message = default text
    void abortMerge();

    // ---- Maintenance ----

    struct CheckReport {
        uint64_t commits = 0;
        uint64_t branches = 0;
        uint64_t tablesChecked = 0;   // table versions (one per commit that has the table)
        uint64_t reachablePages = 0;  // distinct pages reachable from all commits and refs
        uint64_t filePages = 0;
        std::vector<std::string> problems; // empty = healthy
        bool ok() const { return problems.empty(); }
    };
    // Verifies checksums, tree invariants, row counts, row decodability and key/row
    // agreement for everything reachable from all commits.
    CheckReport check();

    const Pager::Stats& pagerStats() const { return pager_->stats(); }
    uint64_t fileSizeBytes() const { return pager_->fileSize(); }
    uint64_t committedFileSizeBytes() const { return pager_->meta().pageCount * kPageSize; }

private:
    struct WorkingTable {
        TableInfo info;
        bool dirty = false; // differs from what the working catalog tree holds
    };

    explicit Database(std::unique_ptr<Pager> pager);
    void initialize();   // first open of a fresh file: root commit and branch main
    void loadSession();  // (re)reads branch, HEAD and catalog roots from the durable meta

    WorkingTable& workingTable(std::string_view name);
    void syncCatalog();  // writes dirty table entries into the working catalog tree
    void resetWorking(PageId catalogRoot);
    void requireWritable() const; // throws State while merging
    void requireNoStatement() const;
    CommitId createCommit(std::vector<CommitId> parents, const std::string& message);
    void applyResolution(const Conflict& conflict, const Resolution& resolution);

    std::unique_ptr<Pager> pager_;
    BTree tree_;
    Catalog catalog_;
    CommitStore commits_;
    RefStore refs_;

    // Session state.
    std::string branch_;                // current branch
    CommitId head_ = 0;                 // commit of the current branch
    PageId headCatalog_ = kNullPage;    // its catalog root
    PageId workingCatalog_ = kNullPage; // equals headCatalog_ when clean
    // Decoded entries of the working catalog. Row writes update them here; the catalog
    // tree is brought up to date lazily (syncCatalog) instead of once per row.
    std::unordered_map<std::string, WorkingTable> tables_;

    struct StatementSavepoint {
        PageId workingCatalog;
        Pager::Savepoint pages;
    };
    std::optional<StatementSavepoint> statement_; // set while a statement is open
    std::optional<MergeState> merge_;
};

} // namespace branchdb
