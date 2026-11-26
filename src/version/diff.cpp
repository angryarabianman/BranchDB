#include "version/diff.h"

#include <map>

#include "common/error.h"
#include "types/codec.h"

namespace branchdb {

void diffTrees(const BTree& tree, PageId rootA, PageId rootB,
               const std::function<bool(const RawChange&)>& onChange) {
    if (rootA == rootB) return;
    BTreeCursor a(tree, rootA), b(tree, rootB);
    a.seekFirstLazy();
    b.seekFirstLazy();
    while (a.valid() || b.valid()) {
        // Subtrees ahead that have not been read yet. Both cursors have consumed every key
        // below their position, so if the same page is ahead on both sides, everything in
        // it is identical: step over it without reading it.
        if (a.pending() && b.pending()) {
            if (a.pendingPage() == b.pendingPage()) {
                a.skipPending();
                b.skipPending();
                continue;
            }
            // Open the taller one (both if equal) so that the levels meet; an identical
            // page can only be found at the same level on both sides.
            const unsigned la = a.pendingLevel(), lb = b.pendingLevel();
            if (la >= lb) a.enterPending();
            if (lb >= la) b.enterPending();
            continue;
        }
        if (a.pending()) {
            a.enterPending();
            continue;
        }
        if (b.pending()) {
            b.enterPending();
            continue;
        }

        // Both are on records, or one side is exhausted.
        if (a.valid() && b.valid()) {
            const int order = a.key().compare(b.key());
            if (order == 0) {
                if (a.value() != b.value() &&
                    !onChange({ChangeKind::Modified, a.key(), a.value(), b.value()}))
                    return;
                a.nextLazy();
                b.nextLazy();
            } else if (order < 0) {
                if (!onChange({ChangeKind::Removed, a.key(), a.value(), {}})) return;
                a.nextLazy();
            } else {
                if (!onChange({ChangeKind::Added, b.key(), {}, b.value()})) return;
                b.nextLazy();
            }
        } else if (a.valid()) {
            if (!onChange({ChangeKind::Removed, a.key(), a.value(), {}})) return;
            a.nextLazy();
        } else {
            if (!onChange({ChangeKind::Added, b.key(), {}, b.value()})) return;
            b.nextLazy();
        }
    }
}

std::vector<TableDiff> diffSnapshots(BTree& tree, PageId catalogA, PageId catalogB,
                                     const DiffOptions& options) {
    std::vector<TableDiff> out;
    if (catalogA == catalogB) return out;

    Catalog catalog(tree);
    std::map<std::string, std::pair<std::optional<TableInfo>, std::optional<TableInfo>>> tables;
    for (TableInfo& t : catalog.list(catalogA)) tables[t.schema.name].first = std::move(t);
    for (TableInfo& t : catalog.list(catalogB)) tables[t.schema.name].second = std::move(t);

    for (auto& [name, pair] : tables) {
        if (!options.onlyTable.empty() && name != options.onlyTable) continue;
        const auto& [a, b] = pair;
        if (a && b && !(a->schema == b->schema))
            throw Error(ErrorCode::State, "table '" + name + "' has different schemas in the two versions");

        TableDiff d;
        d.table = name;
        d.schema = a ? a->schema : b->schema;
        d.tableAdded = !a;
        d.tableRemoved = !b;
        const PageId rootA = a ? a->dataRoot : kNullPage;
        const PageId rootB = b ? b->dataRoot : kNullPage;
        diffTrees(tree, rootA, rootB, [&](const RawChange& c) {
            switch (c.kind) {
                case ChangeKind::Added: ++d.added; break;
                case ChangeKind::Removed: ++d.removed; break;
                case ChangeKind::Modified: ++d.modified; break;
            }
            if (d.changes.size() < options.maxRowsPerTable) {
                RowChange rc{c.kind, {}, {}};
                if (c.kind != ChangeKind::Added) rc.before = decodeRow(d.schema, c.before);
                if (c.kind != ChangeKind::Removed) rc.after = decodeRow(d.schema, c.after);
                d.changes.push_back(std::move(rc));
            }
            return true;
        });
        if (d.total() > 0 || d.tableAdded || d.tableRemoved) out.push_back(std::move(d));
    }
    return out;
}

bool snapshotsEqual(BTree& tree, PageId catalogA, PageId catalogB) {
    DiffOptions options;
    options.maxRowsPerTable = 0;
    return diffSnapshots(tree, catalogA, catalogB, options).empty();
}

} // namespace branchdb
