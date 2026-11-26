#pragma once

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "storage/btree.h"
#include "types/value.h"
#include "version/catalog.h"
#include "version/commit.h"

namespace branchdb {

enum class ConflictKind {
    ModifyModify, // both sides changed the row differently
    ModifyDelete, // ours changed, theirs deleted
    DeleteModify, // ours deleted, theirs changed
    AddAdd,       // both sides added the key with different rows
};

const char* conflictKindName(ConflictKind kind);

// The three versions of one row; nullopt means "row absent in that version".
struct Conflict {
    std::string table;
    std::string key; // encoded primary key
    ConflictKind kind;
    std::optional<Row> base;
    std::optional<Row> ours;
    std::optional<Row> theirs;
};

struct Resolution {
    enum class Kind { Ours, Theirs, Delete, Custom };
    Kind kind = Kind::Ours;
    Row custom; // for Custom; its primary key must equal the conflict key
};

// Pure decision function for one key — the table from DESIGN.md 5.4. Operates on encoded
// rows, so "same change" is byte equality. Kept separate to be tested exhaustively.
struct RowMergeOutcome {
    enum class Action { KeepOurs, TakeTheirs, Conflict };
    Action action;
    ConflictKind conflict = ConflictKind::ModifyModify; // meaningful for Action::Conflict
};
RowMergeOutcome mergeRow(const std::optional<std::string>& base,
                         const std::optional<std::string>& ours,
                         const std::optional<std::string>& theirs);

// Result of merging the data of all tables.
struct MergeOutcome {
    PageId catalogRoot = kNullPage; // ours + non-conflicting changes of theirs
    std::vector<Conflict> conflicts; // rows left at "ours" in catalogRoot
    uint64_t rowsTakenFromTheirs = 0;
};

// Three-way merge of snapshots. Walks diff(base, theirs) and consults ours per key, so the
// cost is proportional to the changes on the incoming branch. Throws State when the same
// table has different schemas on the two sides.
MergeOutcome mergeSnapshots(BTree& tree, PageId baseCatalog, PageId oursCatalog,
                            PageId theirsCatalog);

// In-memory state of a merge that stopped on conflicts. Lives in Database until
// MERGE COMMIT / MERGE ABORT; it is never persisted.
struct MergeState {
    std::string theirsBranch;
    CommitId oursCommit = 0;
    CommitId theirsCommit = 0;
    CommitId baseCommit = 0;
    std::vector<Conflict> conflicts;
    // (table, encoded key) -> chosen resolution; a conflict may be re-resolved.
    std::map<std::pair<std::string, std::string>, Resolution> resolutions;

    size_t unresolvedCount() const { return conflicts.size() - resolutions.size(); }
};

} // namespace branchdb
