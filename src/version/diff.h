#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "storage/btree.h"
#include "version/catalog.h"

namespace branchdb {

enum class ChangeKind { Added, Removed, Modified };

// One differing key between tree versions A ("before") and B ("after"), in encoded form.
// The views are valid only during the callback.
struct RawChange {
    ChangeKind kind;
    std::string_view key;
    std::string_view before; // unset for Added
    std::string_view after;  // unset for Removed
};

// Reports differences between two versions of one tree in key order. Subtrees with the
// same PageId on both sides are skipped without being read (DESIGN.md 5.3).
// The callback returns false to stop early.
void diffTrees(const BTree& tree, PageId rootA, PageId rootB,
               const std::function<bool(const RawChange&)>& onChange);

// Decoded row-level change, for presentation.
struct RowChange {
    ChangeKind kind;
    Row before; // empty for Added
    Row after;  // empty for Removed
};

struct TableDiff {
    std::string table;
    TableSchema schema;
    bool tableAdded = false;   // exists only in B
    bool tableRemoved = false; // exists only in A (cannot happen in v1: no DROP)
    uint64_t added = 0, removed = 0, modified = 0;
    std::vector<RowChange> changes; // filled up to `maxRowsPerTable`; counters are exact

    uint64_t total() const { return added + removed + modified; }
};

struct DiffOptions {
    std::string onlyTable;             // empty = all tables
    size_t maxRowsPerTable = SIZE_MAX; // how many changes to materialize
};

// Compares two snapshots given by their catalog roots. Tables whose data roots are equal
// are skipped entirely. Only tables that differ are returned.
std::vector<TableDiff> diffSnapshots(BTree& tree, PageId catalogA, PageId catalogB,
                                     const DiffOptions& options = {});

// True if the two snapshots hold the same tables with the same rows.
bool snapshotsEqual(BTree& tree, PageId catalogA, PageId catalogB);

} // namespace branchdb
