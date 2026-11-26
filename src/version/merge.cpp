#include "version/merge.h"

#include "common/error.h"
#include "types/codec.h"
#include "version/diff.h"

namespace branchdb {

const char* conflictKindName(ConflictKind kind) {
    switch (kind) {
        case ConflictKind::ModifyModify: return "modify/modify";
        case ConflictKind::ModifyDelete: return "modify/delete";
        case ConflictKind::DeleteModify: return "delete/modify";
        case ConflictKind::AddAdd: return "add/add";
    }
    return "?";
}

RowMergeOutcome mergeRow(const std::optional<std::string>& base,
                         const std::optional<std::string>& ours,
                         const std::optional<std::string>& theirs) {
    using Action = RowMergeOutcome::Action;
    // Both sides agree (same change, or neither changed), or only ours changed.
    if (ours == theirs || theirs == base) return {Action::KeepOurs};
    // Only theirs changed.
    if (ours == base) return {Action::TakeTheirs};
    // Both changed, differently.
    if (!base) return {Action::Conflict, ConflictKind::AddAdd};
    if (!ours) return {Action::Conflict, ConflictKind::DeleteModify};
    if (!theirs) return {Action::Conflict, ConflictKind::ModifyDelete};
    return {Action::Conflict, ConflictKind::ModifyModify};
}

MergeOutcome mergeSnapshots(BTree& tree, PageId baseCatalog, PageId oursCatalog,
                            PageId theirsCatalog) {
    Catalog catalog(tree);
    MergeOutcome out;
    out.catalogRoot = oursCatalog;

    for (const TableInfo& theirs : catalog.list(theirsCatalog)) {
        const std::string& name = theirs.schema.name;
        std::optional<TableInfo> ours = catalog.find(oursCatalog, name);
        std::optional<TableInfo> base = catalog.find(baseCatalog, name);

        if (!ours) {
            // Created on their side only: take the table as it is (its pages are shared).
            out.catalogRoot = catalog.put(out.catalogRoot, theirs);
            out.rowsTakenFromTheirs += theirs.rowCount;
            continue;
        }
        if (!(ours->schema == theirs.schema))
            throw Error(ErrorCode::State, "cannot merge: table '" + name +
                                              "' has different schemas on the two branches");

        const PageId baseRoot = base ? base->dataRoot : kNullPage;
        if (theirs.dataRoot == baseRoot || theirs.dataRoot == ours->dataRoot) continue; // no changes of theirs

        TableInfo result = *ours;
        if (ours->dataRoot == baseRoot) {
            // Our side did not touch the table: their version is the result, pages shared.
            diffTrees(tree, baseRoot, theirs.dataRoot, [&](const RawChange&) {
                ++out.rowsTakenFromTheirs;
                return true;
            });
            result.dataRoot = theirs.dataRoot;
            result.rowCount = theirs.rowCount;
            out.catalogRoot = catalog.put(out.catalogRoot, result);
            continue;
        }
        // Walk what their side changed since the base; for each such key look at ours.
        diffTrees(tree, baseRoot, theirs.dataRoot, [&](const RawChange& c) {
            std::optional<std::string> baseRow, theirsRow;
            if (c.kind != ChangeKind::Added) baseRow = std::string(c.before);
            if (c.kind != ChangeKind::Removed) theirsRow = std::string(c.after);
            std::optional<std::string> oursRow = tree.get(ours->dataRoot, c.key);

            const RowMergeOutcome decision = mergeRow(baseRow, oursRow, theirsRow);
            switch (decision.action) {
                case RowMergeOutcome::Action::KeepOurs:
                    break;
                case RowMergeOutcome::Action::TakeTheirs:
                    if (theirsRow) {
                        PutResult r;
                        result.dataRoot = tree.put(result.dataRoot, c.key, *theirsRow, PutMode::Upsert, &r);
                        if (r == PutResult::Inserted) ++result.rowCount;
                    } else {
                        bool existed;
                        result.dataRoot = tree.erase(result.dataRoot, c.key, &existed);
                        if (existed) --result.rowCount;
                    }
                    ++out.rowsTakenFromTheirs;
                    break;
                case RowMergeOutcome::Action::Conflict: {
                    Conflict conflict;
                    conflict.table = name;
                    conflict.key = std::string(c.key);
                    conflict.kind = decision.conflict;
                    if (baseRow) conflict.base = decodeRow(result.schema, *baseRow);
                    if (oursRow) conflict.ours = decodeRow(result.schema, *oursRow);
                    if (theirsRow) conflict.theirs = decodeRow(result.schema, *theirsRow);
                    out.conflicts.push_back(std::move(conflict));
                    break;
                }
            }
            return true;
        });
        if (result.dataRoot != ours->dataRoot) out.catalogRoot = catalog.put(out.catalogRoot, result);
    }
    return out;
}

} // namespace branchdb
