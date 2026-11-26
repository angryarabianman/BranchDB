// Database-level tests: tables and rows, commits, branches, history, diff, merge and
// conflict resolution, integrity check, and crash recovery of whole versioning scenarios.

#include <csignal>
#include <filesystem>
#include <map>
#include <set>

#include <sys/wait.h>
#include <unistd.h>

#include "test_framework.h"
#include "test_util.h"
#include "types/codec.h"
#include "version/database.h"

using namespace branchdb;

namespace {

TableSchema products() {
    TableSchema s;
    s.name = "products";
    s.columns = {{"id", Type::Integer, true},
                 {"name", Type::Text, true},
                 {"price", Type::Integer, false},
                 {"active", Type::Boolean, false}};
    s.primaryKey = {0};
    return s;
}

Row product(int64_t id, const std::string& name, int64_t price, bool active = true) {
    return {Value::integer(id), Value::text(name), Value::integer(price), Value::boolean(active)};
}

std::vector<Value> key(int64_t id) { return {Value::integer(id)}; }

using Table = std::map<int64_t, Row>;

Table dump(Database& db, Snapshot snapshot, const std::string& table = "products") {
    Table out;
    if (!db.findTable(snapshot, table)) return out;
    int64_t previous = INT64_MIN;
    db.scan(snapshot, table, {}, [&](const Row& row) {
        CHECK(row[0].asInteger() > previous || out.empty());
        previous = row[0].asInteger();
        out[row[0].asInteger()] = row;
        return true;
    });
    CHECK_EQ(out.size(), db.getTable(snapshot, table).rowCount);
    return out;
}

Table dumpRef(Database& db, const std::string& ref) { return dump(db, db.snapshotAt(db.resolve(ref))); }

void expectHealthy(Database& db) {
    Database::CheckReport report = db.check();
    if (!report.ok()) testing::fail(__FILE__, __LINE__, "check failed: " + report.problems[0]);
}

// A database with table products, rows 1..n committed on main as c1.
std::unique_ptr<Database> seeded(File& disk, int n = 5) {
    auto db = Database::createOn(ref(disk));
    db->createTable(products());
    for (int i = 1; i <= n; ++i) db->writeRow("products", product(i, "item" + std::to_string(i), i * 100), WriteMode::Insert);
    db->commit("seed");
    return db;
}

} // namespace

TEST(db_rows_commit_rollback) {
    CrashSimFile disk;
    auto db = Database::createOn(ref(disk));
    CHECK(db->currentBranch() == "main");
    CHECK_EQ(db->headCommit(), 0u);
    CHECK(!db->hasChanges());
    CHECK_THROWS(db->commit("empty"), ErrorCode::State);

    db->createTable(products());
    CHECK_THROWS(db->createTable(products()), ErrorCode::AlreadyExists);
    CHECK_THROWS(db->writeRow("nope", product(1, "a", 1), WriteMode::Insert), ErrorCode::NotFound);

    CHECK(db->writeRow("products", product(1, "bolt", 250), WriteMode::Insert) == PutResult::Inserted);
    CHECK(db->writeRow("products", product(2, "nut", 120), WriteMode::Insert) == PutResult::Inserted);
    CHECK_THROWS(db->writeRow("products", product(1, "dup", 1), WriteMode::Insert), ErrorCode::Constraint);
    CHECK_THROWS(db->writeRow("products", {Value::integer(3), Value::null(), Value::null(), Value::null()},
                              WriteMode::Insert),
                 ErrorCode::Constraint);
    CHECK(db->writeRow("products", product(2, "nut", 130), WriteMode::Upsert) == PutResult::Replaced);
    CHECK(db->writeRow("products", product(2, "nut", 130), WriteMode::Upsert) == PutResult::Unchanged);

    CHECK(db->getRow(db->working(), "products", key(1)) == std::optional<Row>(product(1, "bolt", 250)));
    CHECK(!db->getRow(db->working(), "products", key(9)));
    CHECK_THROWS(db->getRow(db->working(), "products", {}), ErrorCode::InvalidArgument);
    CHECK(dump(*db, db->working()) == (Table{{1, product(1, "bolt", 250)}, {2, product(2, "nut", 130)}}));
    CHECK(dump(*db, db->head()).empty()); // HEAD is still the empty root commit

    CHECK(db->hasChanges());
    CommitId c1 = db->commit("first");
    CHECK_EQ(c1, 1u);
    CHECK(!db->hasChanges());
    CHECK(dump(*db, db->head()).size() == 2);

    CHECK(db->deleteRow("products", key(1)));
    CHECK(!db->deleteRow("products", key(1)));
    db->writeRow("products", product(3, "washer", 10), WriteMode::Insert);
    CHECK(dump(*db, db->working()).size() == 2);
    db->rollback();
    CHECK(dump(*db, db->working()) == dumpRef(*db, "c1"));
    CHECK(!db->hasChanges());

    // A change that is undone by hand is not a change.
    db->writeRow("products", product(7, "tmp", 1), WriteMode::Insert);
    db->deleteRow("products", key(7));
    CHECK(!db->hasChanges());
    CHECK_THROWS(db->commit("noop"), ErrorCode::State);

    CHECK_THROWS(db->commit(std::string(Database::kMaxMessageSize + 1, 'x')), ErrorCode::InvalidArgument);
    expectHealthy(*db);
}

TEST(db_persistence_across_reopen) {
    CrashSimFile disk;
    {
        auto db = seeded(disk);
        db->writeRow("products", product(99, "uncommitted", 1), WriteMode::Insert);
    }
    auto db = Database::openOn(ref(disk));
    CHECK(db->currentBranch() == "main");
    CHECK_EQ(db->headCommit(), 1u);
    Table t = dump(*db, db->working());
    CHECK_EQ(t.size(), 5u);
    CHECK(!t.count(99));
    CHECK(db->getCommit(1).message == "seed");
    CHECK(db->getCommit(1).parents == std::vector<CommitId>{0});
    expectHealthy(*db);
}

TEST(db_range_scan) {
    CrashSimFile disk;
    auto db = seeded(disk, 100);
    TableInfo info = db->getTable(db->head(), "products");
    KeyRange range;
    range.lower = encodeKeyValues(info.schema, key(10));
    range.upper = encodeKeyValues(info.schema, key(15));
    std::vector<int64_t> ids;
    db->scan(db->head(), "products", range, [&](const Row& row) {
        ids.push_back(row[0].asInteger());
        return true;
    });
    CHECK(ids == (std::vector<int64_t>{10, 11, 12, 13, 14}));

    ids.clear();
    db->scan(db->head(), "products", {}, [&](const Row& row) {
        ids.push_back(row[0].asInteger());
        return ids.size() < 3; // early stop
    });
    CHECK_EQ(ids.size(), 3u);
}

TEST(db_branches_history_and_old_versions) {
    CrashSimFile disk;
    auto db = seeded(disk);
    const Table v1 = dump(*db, db->head());

    db->createBranch("supplier");
    CHECK_THROWS(db->createBranch("supplier"), ErrorCode::AlreadyExists);
    CHECK_THROWS(db->createBranch("bad name"), ErrorCode::InvalidArgument);
    CHECK_THROWS(db->createBranch("HEAD"), ErrorCode::InvalidArgument);
    CHECK_THROWS(db->checkout("missing"), ErrorCode::NotFound);

    // main moves on.
    db->writeRow("products", product(1, "item1", 111), WriteMode::Upsert);
    CommitId c2 = db->commit("main: price of 1");
    const Table mainV2 = dump(*db, db->head());

    // The branch still sees the old state; work there independently.
    db->checkout("supplier");
    CHECK(db->currentBranch() == "supplier");
    CHECK_EQ(db->headCommit(), 1u);
    CHECK(dump(*db, db->working()) == v1);
    db->writeRow("products", product(6, "item6", 600), WriteMode::Insert);
    db->deleteRow("products", key(2));
    CommitId c3 = db->commit("supplier: add 6, drop 2");
    const Table supplierV = dump(*db, db->head());
    CHECK(supplierV.count(6) && !supplierV.count(2));

    // Uncommitted changes block a switch.
    db->writeRow("products", product(7, "x", 1), WriteMode::Insert);
    CHECK_THROWS(db->checkout("main"), ErrorCode::State);
    db->rollback();
    db->checkout("main");
    CHECK(dump(*db, db->working()) == mainV2);

    // Every version stays readable.
    CHECK(dumpRef(*db, "c1") == v1);
    CHECK(dumpRef(*db, "main") == mainV2);
    CHECK(dumpRef(*db, "supplier") == supplierV);
    CHECK(dumpRef(*db, "HEAD~1") == v1);
    CHECK(dumpRef(*db, "supplier~1") == v1);
    CHECK(dumpRef(*db, "c0").empty());
    CHECK_EQ(db->resolve("HEAD"), c2);
    CHECK_EQ(db->resolve("main~2"), 0u);
    CHECK_EQ(db->resolve("supplier~~"), 0u);
    CHECK_THROWS(db->resolve("main~3"), ErrorCode::NotFound);
    CHECK_THROWS(db->resolve("c77"), ErrorCode::NotFound);
    CHECK_THROWS(db->resolve("nope"), ErrorCode::NotFound);

    std::vector<Commit> log = db->log(c3, 10);
    CHECK_EQ(log.size(), 3u);
    CHECK(log[0].id == c3 && log[1].id == 1 && log[2].id == 0);
    CHECK_EQ(db->log(c2, 1).size(), 1u);

    std::vector<BranchInfo> branches = db->branches();
    CHECK_EQ(branches.size(), 2u);
    CHECK(branches[0].name == "main" && branches[0].current && branches[0].commit == c2);
    CHECK(branches[1].name == "supplier" && !branches[1].current && branches[1].commit == c3);

    // Branch at an explicit commit; branching while dirty keeps the working changes.
    db->writeRow("products", product(8, "pending", 8), WriteMode::Insert);
    db->createBranch("old", db->resolve("c1"));
    CHECK(db->hasChanges());
    CHECK(dump(*db, db->working()).count(8));
    CHECK(dumpRef(*db, "old") == v1);
    db->rollback();
    CHECK(dump(*db, db->working()) == mainV2);

    // The session state survives a reopen: HEAD is persistent.
    db->checkout("supplier");
    db.reset();
    db = Database::openOn(ref(disk));
    CHECK(db->currentBranch() == "supplier");
    CHECK(dump(*db, db->working()) == supplierV);
    expectHealthy(*db);
}

TEST(db_branch_creation_is_cheap) {
    CrashSimFile disk;
    auto db = seeded(disk, 20000);
    const uint64_t before = db->committedFileSizeBytes();
    db->createBranch("b1");
    db->createBranch("b2");
    const uint64_t perBranch = (db->committedFileSizeBytes() - before) / 2;
    CHECK(perBranch <= 2 * kPageSize); // a branch is a record in the refs tree, not a copy
}

TEST(db_diff) {
    CrashSimFile disk;
    auto db = seeded(disk, 2000);
    db->writeRow("products", product(5, "item5", 555), WriteMode::Upsert);
    db->writeRow("products", product(1500, "renamed", 150000), WriteMode::Upsert);
    db->deleteRow("products", key(700));
    db->writeRow("products", product(5000, "new", 1), WriteMode::Insert);
    db->writeRow("products", product(42, "item42", 4200), WriteMode::Upsert); // unchanged

    std::vector<TableDiff> d = db->diff(db->head(), db->working());
    CHECK_EQ(d.size(), 1u);
    CHECK(d[0].table == "products");
    CHECK_EQ(d[0].added, 1u);
    CHECK_EQ(d[0].removed, 1u);
    CHECK_EQ(d[0].modified, 2u);
    CHECK_EQ(d[0].changes.size(), 4u);
    // In key order: ~5, -700, ~1500, +5000.
    CHECK(d[0].changes[0].kind == ChangeKind::Modified);
    CHECK(d[0].changes[0].before == product(5, "item5", 500));
    CHECK(d[0].changes[0].after == product(5, "item5", 555));
    CHECK(d[0].changes[1].kind == ChangeKind::Removed && d[0].changes[1].before == product(700, "item700", 70000));
    CHECK(d[0].changes[2].kind == ChangeKind::Modified);
    CHECK(d[0].changes[3].kind == ChangeKind::Added && d[0].changes[3].after == product(5000, "new", 1));

    // Reversed direction swaps added and removed.
    d = db->diff(db->working(), db->head());
    CHECK(d[0].added == 1 && d[0].removed == 1 && d[0].modified == 2);
    CHECK(d[0].changes[1].kind == ChangeKind::Added);

    DiffOptions limited;
    limited.maxRowsPerTable = 1;
    d = db->diff(db->head(), db->working(), limited);
    CHECK(d[0].changes.size() == 1 && d[0].total() == 4);

    Status s = db->status();
    CHECK(s.branch == "main" && s.head == 1 && !s.merging);
    CHECK(s.changes.size() == 1 && s.changes[0].total() == 4);

    db->commit("changes");
    CHECK(db->diff(db->head(), db->working()).empty());
    CHECK(db->status().changes.empty());

    // A new table shows up as added with all its rows.
    TableSchema other = products();
    other.name = "archive";
    db->createTable(other);
    db->writeRow("archive", product(1, "a", 1), WriteMode::Insert);
    d = db->diff(db->head(), db->working());
    CHECK(d.size() == 1 && d[0].table == "archive" && d[0].tableAdded && d[0].added == 1);
}

// Diff against a naive full comparison, on random changes; and it must not read the
// unchanged part of a big table.
TEST(db_diff_random_and_selective) {
    CrashSimFile disk;
    Rng rng(7);
    const int n = 30000;
    {
        auto db = seeded(disk, n);
        db->createBranch("work");
        db->checkout("work");
        for (int i = 0; i < 40; ++i) {
            int64_t id = 1 + static_cast<int64_t>(rng.below(n + 2000));
            switch (rng.below(3)) {
                case 0: db->deleteRow("products", key(id)); break;
                case 1: db->writeRow("products", product(id, "changed", static_cast<int64_t>(rng.below(1000))), WriteMode::Upsert); break;
                default: db->writeRow("products", product(n + 5000 + i, "appended", i), WriteMode::Upsert); break;
            }
        }
        db->commit("random changes");
    }

    auto db = Database::openOn(ref(disk)); // cold cache
    const Table a = dumpRef(*db, "main"), b = dumpRef(*db, "work");
    Table added, removed;
    std::map<int64_t, std::pair<Row, Row>> modified;
    for (auto& [id, row] : a) {
        auto it = b.find(id);
        if (it == b.end()) removed[id] = row;
        else if (it->second != row) modified[id] = {row, it->second};
    }
    for (auto& [id, row] : b)
        if (!a.count(id)) added[id] = row;

    db.reset();
    db = Database::openOn(ref(disk));
    const uint64_t readsBefore = db->pagerStats().pagesRead;
    std::vector<TableDiff> d = db->diff(db->snapshotAt(db->resolve("main")), db->snapshotAt(db->resolve("work")));
    const uint64_t reads = db->pagerStats().pagesRead - readsBefore;

    CHECK_EQ(d.size(), 1u);
    CHECK_EQ(d[0].added, added.size());
    CHECK_EQ(d[0].removed, removed.size());
    CHECK_EQ(d[0].modified, modified.size());
    for (const RowChange& c : d[0].changes) {
        if (c.kind == ChangeKind::Added) CHECK(added.at(c.after[0].asInteger()) == c.after);
        if (c.kind == ChangeKind::Removed) CHECK(removed.at(c.before[0].asInteger()) == c.before);
        if (c.kind == ChangeKind::Modified) {
            auto& [before, after] = modified.at(c.before[0].asInteger());
            CHECK(before == c.before && after == c.after);
        }
    }
    // 40 changes in a table of several hundred pages: only the changed paths are read.
    const uint64_t tablePages = db->committedFileSizeBytes() / kPageSize;
    CHECK(tablePages > 300);
    CHECK(reads < tablePages / 3);
}

TEST(db_merge_without_conflicts) {
    CrashSimFile disk;
    auto db = seeded(disk, 10);

    db->createBranch("supplier");
    db->checkout("supplier");
    db->writeRow("products", product(3, "item3", 333), WriteMode::Upsert); // change
    db->deleteRow("products", key(4));                                     // delete
    db->writeRow("products", product(11, "item11", 1100), WriteMode::Insert); // add
    db->writeRow("products", product(8, "same", 8), WriteMode::Upsert);    // same change on both sides
    CommitId theirs = db->commit("supplier update");

    db->checkout("main");
    db->writeRow("products", product(7, "item7", 777), WriteMode::Upsert);
    db->writeRow("products", product(12, "item12", 1200), WriteMode::Insert);
    db->deleteRow("products", key(9));
    db->writeRow("products", product(8, "same", 8), WriteMode::Upsert);
    CommitId ours = db->commit("main update");

    // Uncommitted changes block a merge.
    db->writeRow("products", product(50, "x", 1), WriteMode::Insert);
    CHECK_THROWS(db->merge("supplier"), ErrorCode::State);
    db->rollback();
    CHECK_THROWS(db->merge("main"), ErrorCode::InvalidArgument);
    CHECK_THROWS(db->merge("missing"), ErrorCode::NotFound);

    MergeResult r = db->merge("supplier");
    CHECK(r.status == MergeStatus::Merged);
    CHECK_EQ(r.base, 1u);
    CHECK_EQ(r.conflicts, 0u);
    CHECK_EQ(r.rowsTakenFromTheirs, 3u);
    CHECK(!db->isMerging());
    CHECK(!db->hasChanges());

    Table merged = dump(*db, db->head());
    CHECK(merged.at(3) == product(3, "item3", 333));
    CHECK(!merged.count(4));
    CHECK(merged.at(11) == product(11, "item11", 1100));
    CHECK(merged.at(7) == product(7, "item7", 777));
    CHECK(merged.at(12) == product(12, "item12", 1200));
    CHECK(!merged.count(9));
    CHECK(merged.at(8) == product(8, "same", 8));
    CHECK_EQ(merged.size(), 10u);

    Commit mergeCommit = db->getCommit(*r.commit);
    CHECK(mergeCommit.parents == (std::vector<CommitId>{ours, theirs}));
    CHECK_EQ(db->headCommit(), *r.commit);
    CHECK(dumpRef(*db, "supplier").count(9)); // the other branch is untouched

    // Merging again is a no-op; merging main into supplier is a fast-forward.
    CHECK(db->merge("supplier").status == MergeStatus::AlreadyUpToDate);
    db->checkout("supplier");
    r = db->merge("main");
    CHECK(r.status == MergeStatus::FastForward);
    CHECK_EQ(db->headCommit(), mergeCommit.id);
    CHECK(dump(*db, db->working()) == merged);

    // After the merge the common ancestor is the merge commit: new work merges cleanly.
    db->writeRow("products", product(13, "item13", 1300), WriteMode::Insert);
    db->commit("supplier: 13");
    db->checkout("main");
    db->writeRow("products", product(14, "item14", 1400), WriteMode::Insert);
    db->commit("main: 14");
    r = db->merge("supplier");
    CHECK(r.status == MergeStatus::Merged);
    CHECK_EQ(r.base, mergeCommit.id);
    CHECK(dump(*db, db->head()).count(13) && dump(*db, db->head()).count(14));
    expectHealthy(*db);
}

TEST(db_merge_conflicts_and_resolution) {
    CrashSimFile disk;
    auto db = seeded(disk, 10);

    db->createBranch("supplier");
    db->checkout("supplier");
    db->writeRow("products", product(1, "item1", 111), WriteMode::Upsert);  // modify/modify
    db->deleteRow("products", key(2));                                      // modify/delete
    db->writeRow("products", product(3, "item3", 333), WriteMode::Upsert);  // delete/modify
    db->writeRow("products", product(20, "theirs20", 20), WriteMode::Insert); // add/add
    db->writeRow("products", product(5, "item5", 555), WriteMode::Upsert);  // clean
    db->commit("supplier");

    db->checkout("main");
    db->writeRow("products", product(1, "item1", 199), WriteMode::Upsert);
    db->writeRow("products", product(2, "item2", 299), WriteMode::Upsert);
    db->deleteRow("products", key(3));
    db->writeRow("products", product(20, "ours20", 20), WriteMode::Insert);
    db->writeRow("products", product(6, "item6", 666), WriteMode::Upsert);  // clean
    CommitId ours = db->commit("main");
    const Table oursTable = dump(*db, db->head());
    const uint64_t durableBefore = db->committedFileSizeBytes();

    MergeResult r = db->merge("supplier");
    CHECK(r.status == MergeStatus::Conflicts);
    CHECK_EQ(r.conflicts, 4u);
    CHECK(!r.commit);
    CHECK(db->isMerging());
    CHECK_EQ(db->headCommit(), ours); // nothing is committed yet
    CHECK_EQ(db->committedFileSizeBytes(), durableBefore);

    const MergeState& state = db->mergeState();
    CHECK_EQ(state.conflicts.size(), 4u);
    std::map<int64_t, ConflictKind> kinds;
    for (const Conflict& c : state.conflicts) {
        CHECK(c.table == "products");
        kinds[decodeKey(products(), c.key)[0].asInteger()] = c.kind;
    }
    CHECK(kinds.at(1) == ConflictKind::ModifyModify);
    CHECK(kinds.at(2) == ConflictKind::ModifyDelete);
    CHECK(kinds.at(3) == ConflictKind::DeleteModify);
    CHECK(kinds.at(20) == ConflictKind::AddAdd);
    const Conflict& c1 = state.conflicts[0];
    CHECK(c1.base == std::optional<Row>(product(1, "item1", 100)));
    CHECK(c1.ours == std::optional<Row>(product(1, "item1", 199)));
    CHECK(c1.theirs == std::optional<Row>(product(1, "item1", 111)));

    // The working state holds the clean part of the merge; conflicting rows stay "ours".
    Table w = dump(*db, db->working());
    CHECK(w.at(5) == product(5, "item5", 555));
    CHECK(w.at(1) == product(1, "item1", 199));

    // While merging: no ordinary writes, no plain commit, no switching, no second merge.
    CHECK_THROWS(db->writeRow("products", product(30, "x", 1), WriteMode::Insert), ErrorCode::State);
    CHECK_THROWS(db->deleteRow("products", key(5)), ErrorCode::State);
    CHECK_THROWS(db->commit("no"), ErrorCode::State);
    CHECK_THROWS(db->checkout("supplier"), ErrorCode::State);
    CHECK_THROWS(db->merge("supplier"), ErrorCode::State);
    CHECK_THROWS(db->commitMerge(""), ErrorCode::State); // unresolved
    CHECK(db->status().merging && db->status().conflictsUnresolved == 4);

    // Abort: back to exactly the state before the merge.
    db->abortMerge();
    CHECK(!db->isMerging());
    CHECK(dump(*db, db->working()) == oursTable);
    CHECK(!db->hasChanges());
    CHECK_THROWS(db->mergeState(), ErrorCode::State);

    // Merge again and resolve each conflict in a different way.
    r = db->merge("supplier");
    CHECK(r.status == MergeStatus::Conflicts);
    Resolution takeTheirs{Resolution::Kind::Theirs, {}};
    Resolution takeOurs{Resolution::Kind::Ours, {}};
    Resolution drop{Resolution::Kind::Delete, {}};
    Resolution custom{Resolution::Kind::Custom, product(20, "both20", 2020)};

    CHECK_THROWS(db->resolveConflict("products", key(5), takeOurs), ErrorCode::NotFound);
    Resolution wrongKey{Resolution::Kind::Custom, product(21, "x", 1)};
    CHECK_THROWS(db->resolveConflict("products", key(20), wrongKey), ErrorCode::InvalidArgument);
    Resolution badRow{Resolution::Kind::Custom, {Value::integer(20), Value::null(), Value::null(), Value::null()}};
    CHECK_THROWS(db->resolveConflict("products", key(20), badRow), ErrorCode::Constraint);

    db->resolveConflict("products", key(1), takeTheirs);
    db->resolveConflict("products", key(2), takeTheirs); // their side deleted the row
    db->resolveConflict("products", key(3), drop);
    CHECK_EQ(db->mergeState().unresolvedCount(), 1u);
    CHECK_THROWS(db->commitMerge(""), ErrorCode::State);
    db->resolveConflict("products", key(20), custom);
    // A resolution may be changed before the merge is committed.
    db->resolveConflict("products", key(2), takeOurs);
    db->resolveConflict("products", key(3), takeTheirs);
    CHECK_EQ(db->mergeState().unresolvedCount(), 0u);

    CommitId merged = db->commitMerge("merge supplier, resolved");
    CHECK(!db->isMerging());
    CHECK(db->getCommit(merged).parents.size() == 2);
    CHECK(db->getCommit(merged).message == "merge supplier, resolved");
    Table t = dump(*db, db->head());
    CHECK(t.at(1) == product(1, "item1", 111));
    CHECK(t.at(2) == product(2, "item2", 299));
    CHECK(t.at(3) == product(3, "item3", 333));
    CHECK(t.at(20) == product(20, "both20", 2020));
    CHECK(t.at(5) == product(5, "item5", 555));
    CHECK(t.at(6) == product(6, "item6", 666));
    CHECK_EQ(t.size(), 11u);
    expectHealthy(*db);

    // A crash-like exit in the middle of a merge leaves no trace.
    db->checkout("supplier");
    db->writeRow("products", product(1, "item1", 1), WriteMode::Upsert);
    db->commit("supplier again");
    db->checkout("main");
    db->writeRow("products", product(1, "item1", 2), WriteMode::Upsert);
    db->commit("main again");
    const Table beforeMerge = dump(*db, db->head());
    CHECK(db->merge("supplier").status == MergeStatus::Conflicts);
    CHECK_EQ(db->resolveAll(Resolution::Kind::Theirs), 1u);
    db.reset(); // exit without MERGE COMMIT
    db = Database::openOn(ref(disk));
    CHECK(!db->isMerging());
    CHECK(dump(*db, db->working()) == beforeMerge);
    expectHealthy(*db);
}

TEST(db_merge_new_tables) {
    CrashSimFile disk;
    auto db = seeded(disk, 3);
    db->createBranch("feature");
    db->checkout("feature");
    TableSchema extra = products();
    extra.name = "extra";
    db->createTable(extra);
    db->writeRow("extra", product(1, "e", 1), WriteMode::Insert);
    db->commit("feature: table extra");

    db->checkout("main");
    TableSchema local = products();
    local.name = "local";
    db->createTable(local);
    db->commit("main: table local");

    MergeResult r = db->merge("feature");
    CHECK(r.status == MergeStatus::Merged);
    CHECK_EQ(db->listTables(db->head()).size(), 3u);
    CHECK(dump(*db, db->head(), "extra").size() == 1);

    // The same table name created independently with another schema cannot be merged.
    db->createBranch("other");
    TableSchema clashA = products();
    clashA.name = "clash";
    db->createTable(clashA);
    db->commit("main: clash");
    db->checkout("other");
    TableSchema clashB = products();
    clashB.name = "clash";
    clashB.columns.push_back({"note", Type::Text, false});
    db->createTable(clashB);
    db->commit("other: clash");
    CHECK_THROWS(db->merge("main"), ErrorCode::State);
    CHECK(!db->isMerging() && !db->hasChanges());
    expectHealthy(*db);
}

// Random histories on two branches, merged and compared with a model built on std::map
// using the definition of a three-way merge.
TEST(db_merge_random_against_model) {
    for (uint64_t seed = 1; seed <= 6; ++seed) {
        CrashSimFile disk;
        Rng rng(seed);
        const int n = 400;
        auto db = seeded(disk, n);
        using Model = std::map<int64_t, Row>;
        const Model base = dump(*db, db->head());

        auto mutate = [&](Model& model, int ops) {
            for (int i = 0; i < ops; ++i) {
                // A small key space so that both sides often hit the same rows.
                int64_t id = 1 + static_cast<int64_t>(rng.below(n + 60));
                if (rng.below(3) == 0) {
                    db->deleteRow("products", key(id));
                    model.erase(id);
                } else {
                    Row row = product(id, "v" + std::to_string(rng.below(3)), static_cast<int64_t>(rng.below(4)));
                    db->writeRow("products", row, WriteMode::Upsert);
                    model[id] = row;
                }
            }
        };

        db->createBranch("theirs");
        db->checkout("theirs");
        Model theirs = base;
        mutate(theirs, 150);
        if (db->hasChanges()) db->commit("theirs");

        db->checkout("main");
        Model ours = base;
        mutate(ours, 150);
        if (db->hasChanges()) db->commit("ours");

        // Expected result by definition.
        Model expected = ours;
        std::set<int64_t> expectedConflicts;
        std::set<int64_t> ids;
        for (const Model* m : std::initializer_list<const Model*>{&base, &ours, &theirs})
            for (auto& [id, row] : *m) ids.insert(id);
        auto find = [](const Model& m, int64_t id) -> std::optional<Row> {
            auto it = m.find(id);
            return it == m.end() ? std::nullopt : std::optional<Row>(it->second);
        };
        for (int64_t id : ids) {
            auto b = find(base, id), o = find(ours, id), t = find(theirs, id);
            if (t == b || t == o) continue;       // their side did nothing new here
            if (o == b) {                         // only their side changed
                if (t) expected[id] = *t; else expected.erase(id);
            } else {
                expectedConflicts.insert(id);
            }
        }

        MergeResult r = db->merge("theirs");
        if (expectedConflicts.empty()) {
            CHECK(r.status == MergeStatus::Merged || r.status == MergeStatus::FastForward ||
                  r.status == MergeStatus::AlreadyUpToDate);
        } else {
            CHECK(r.status == MergeStatus::Conflicts);
            std::set<int64_t> got;
            for (const Conflict& c : db->mergeState().conflicts) {
                int64_t id = decodeKey(products(), c.key)[0].asInteger();
                got.insert(id);
                CHECK(c.base == find(base, id) && c.ours == find(ours, id) && c.theirs == find(theirs, id));
            }
            CHECK(got == expectedConflicts);
            CHECK(dump(*db, db->working()) == expected); // conflicts are still "ours"

            // Resolve: odd seeds take theirs, even seeds keep ours.
            const bool takeTheirs = seed % 2 == 1;
            CHECK_EQ(db->resolveAll(takeTheirs ? Resolution::Kind::Theirs : Resolution::Kind::Ours),
                     expectedConflicts.size());
            if (takeTheirs)
                for (int64_t id : expectedConflicts) {
                    if (auto t = find(theirs, id)) expected[id] = *t; else expected.erase(id);
                }
            db->commitMerge("");
        }
        CHECK(dump(*db, db->head()) == expected);
        CHECK(dumpRef(*db, "theirs") == theirs);
        expectHealthy(*db);

        db.reset();
        db = Database::openOn(ref(disk));
        CHECK(dump(*db, db->head()) == expected);
    }
}

TEST(db_statement_savepoint) {
    CrashSimFile disk;
    auto db = seeded(disk, 2000);
    db->writeRow("products", product(1, "pending", 1), WriteMode::Upsert); // earlier uncommitted work
    const Table before = dump(*db, db->working());

    db->beginStatement();
    for (int i = 1; i <= 3000; ++i) db->writeRow("products", product(i, "bulk", i), WriteMode::Upsert);
    db->deleteRow("products", key(10));
    CHECK(dump(*db, db->working()).size() == 2999);
    db->abortStatement();
    CHECK(dump(*db, db->working()) == before); // including the earlier pending change
    CHECK(db->hasChanges());

    db->beginStatement();
    db->writeRow("products", product(9000, "kept", 1), WriteMode::Insert);
    db->endStatement();
    db->commit("after savepoints");
    CHECK(dump(*db, db->head()).count(9000));
    CHECK(dump(*db, db->head()).at(1) == product(1, "pending", 1));
    expectHealthy(*db);
}

TEST(db_check_detects_damage) {
    CrashSimFile disk;
    {
        auto db = seeded(disk, 5000);
        db->writeRow("products", product(1, "changed", 1), WriteMode::Upsert);
        db->commit("second");
        Database::CheckReport report = db->check();
        CHECK(report.ok());
        CHECK_EQ(report.commits, 3u);
        CHECK_EQ(report.branches, 1u);
        CHECK_EQ(report.tablesChecked, 2u);
        CHECK(report.reachablePages > 50 && report.reachablePages <= report.filePages);
    }
    // Flip one bit in each data page in turn (a sample of them): either the database
    // refuses to open or CHECK reports it — never silently accepted.
    const std::string image = disk.allWritesImage();
    const size_t pages = image.size() / kPageSize;
    int detected = 0, tried = 0;
    for (size_t page = kFirstDataPage; page < pages; page += 7) {
        std::string damagedImage = image;
        damagedImage[page * kPageSize + 200] ^= 0x04;
        CrashSimFile damaged(damagedImage);
        ++tried;
        try {
            auto db = Database::openOn(ref(damaged));
            if (!db->check().ok()) ++detected;
            else {
                // Only a page that no commit references may go unnoticed.
                CHECK(db->check().reachablePages < db->check().filePages - kFirstDataPage);
            }
        } catch (const Error& e) {
            CHECK(e.code() == ErrorCode::Corruption);
            ++detected;
        }
    }
    CHECK(tried > 5);
    CHECK(detected > tried / 2);
}

// Crash recovery of a whole versioning scenario. The scenario is a list of durable steps;
// it is crashed at every file operation. Whatever image the crash leaves must open as the
// database after the last completed step or after the step that was in flight, and must
// pass the integrity check.
TEST(db_crash_at_every_operation) {
    Database::Options options;
    options.pager.cachePages = 16; // spill early: more distinct crash points

    // Fingerprint of the durable state: branches, current branch and all table contents.
    auto fingerprint = [](Database& db) {
        std::string out = "@" + db.currentBranch() + ";";
        for (const BranchInfo& b : db.branches()) {
            out += b.name + "=" + formatCommitId(b.commit) + "[";
            const Commit c = db.getCommit(b.commit);
            for (CommitId p : c.parents) out += formatCommitId(p) + ",";
            out += c.message + "]{";
            for (auto& [id, row] : dump(db, db.snapshotAt(b.commit))) {
                for (const Value& v : row) out += v.toString() + "|";
                out += ";";
            }
            out += "}";
        }
        return out;
    };

    // `afterStep` is called whenever a durable step has completed.
    auto scenario = [&](File& file, const std::function<void(Database&)>& afterStep) {
        auto db = Database::createOn(ref(file), options);
        afterStep(*db);
        db->createTable(products());
        for (int i = 1; i <= 300; ++i) db->writeRow("products", product(i, "item", i), WriteMode::Insert);
        db->commit("seed");
        afterStep(*db);
        db->createBranch("supplier");
        afterStep(*db);
        db->checkout("supplier");
        afterStep(*db);
        for (int i = 1; i <= 300; i += 3) db->writeRow("products", product(i, "supplier", i + 1), WriteMode::Upsert);
        db->deleteRow("products", key(200));
        db->commit("supplier changes");
        afterStep(*db);
        db->checkout("main");
        afterStep(*db);
        db->writeRow("products", product(2, "main", 22), WriteMode::Upsert);
        db->writeRow("products", product(4, "main", 44), WriteMode::Upsert); // will conflict
        db->writeRow("products", product(301, "main", 301), WriteMode::Insert);
        db->commit("main changes");
        afterStep(*db);
        MergeResult r = db->merge("supplier");
        CHECK(r.status == MergeStatus::Conflicts);
        db->resolveAll(Resolution::Kind::Theirs);
        db->commitMerge("merged");
        afterStep(*db);
        db->checkout("supplier");
        afterStep(*db);
        CHECK(db->merge("main").status == MergeStatus::FastForward);
        afterStep(*db);
    };

    // Reference run: the state after every step.
    std::vector<std::string> states{""}; // state 0: database not created yet
    CrashSimFile reference;
    scenario(reference, [&](Database& db) { states.push_back(fingerprint(db)); });
    const int64_t totalOps = reference.operationCount();
    CHECK(states.size() == 11);
    CHECK(totalOps > 40);

    int recoveredOld = 0, recoveredNew = 0;
    auto checkImage = [&](const std::string& image, size_t completed) {
        CrashSimFile disk(image);
        std::unique_ptr<Database> db;
        try {
            db = Database::openOn(ref(disk), options);
        } catch (const Error&) {
            CHECK(completed == 0); // only an unfinished creation may fail to open
            return;
        }
        const std::string state = fingerprint(*db);
        // Opening an image of a half-created database completes the creation.
        const bool isOld = state == states[completed] || (completed == 0 && state == states[1]);
        const bool isNew = completed + 1 < states.size() && state == states[completed + 1];
        CHECK(isOld || isNew);
        (isOld ? recoveredOld : recoveredNew)++;
        expectHealthy(*db);
        // And it keeps working.
        if (db->findTable(db->working(), "products")) {
            db->writeRow("products", product(100000, "after-crash", 1), WriteMode::Upsert);
            db->commit("after crash");
            expectHealthy(*db);
        }
    };

    for (int64_t op = 0; op < totalOps; ++op) {
        for (size_t torn : {size_t{0}, size_t{1000}}) {
            CrashSimFile disk;
            disk.crashAt(op, torn);
            size_t completed = 0;
            bool crashed = false;
            try {
                scenario(disk, [&](Database&) { ++completed; });
            } catch (const CrashInjected&) {
                crashed = true;
            }
            CHECK(crashed);
            checkImage(disk.allWritesImage(), completed);
            checkImage(disk.durableImage(), completed);
            checkImage(disk.subsetImage(static_cast<uint64_t>(op) * 31 + torn), completed);
        }
    }
    CHECK(recoveredOld > 0 && recoveredNew > 0); // both outcomes really occur
}

// ------------------------------------------------------------------ real files

TEST(db_real_file_create_open_lock) {
    const std::string dir = "/tmp/branchdb_test_" + std::to_string(::getpid()) + "_dir/nested";
    std::filesystem::remove_all(dir);
    CHECK(!Database::exists(dir));
    CHECK_THROWS(Database::open(dir), ErrorCode::NotFound);
    {
        auto db = Database::create(dir);
        CHECK(Database::exists(dir));
        db->createTable(products());
        db->writeRow("products", product(1, "a", 1), WriteMode::Insert);
        db->commit("first");
        CHECK_THROWS(Database::create(dir), ErrorCode::AlreadyExists);
        CHECK_THROWS(Database::open(dir), ErrorCode::IO); // locked by this session
    }
    auto db = Database::open(dir);
    CHECK(dump(*db, db->head()).size() == 1);
    expectHealthy(*db);
    db.reset();
    std::filesystem::remove_all("/tmp/branchdb_test_" + std::to_string(::getpid()) + "_dir");
}

// A child process commits batches in a loop and is killed with SIGKILL at a random moment.
// The parent then opens the file: it must be healthy and contain only whole batches.
TEST(db_real_file_survives_kill) {
    const std::string dir = "/tmp/branchdb_test_" + std::to_string(::getpid()) + "_kill";
    std::filesystem::remove_all(dir);
    const int kBatch = 40;
    { auto db = Database::create(dir); db->createTable(products()); db->commit("schema"); }

    Rng rng(static_cast<uint64_t>(::getpid()));
    uint64_t lastRows = 0;
    for (int round = 0; round < 8; ++round) {
        const pid_t child = ::fork();
        if (child == 0) {
            try {
                auto db = Database::open(dir);
                int64_t next = static_cast<int64_t>(db->getTable(db->head(), "products").rowCount);
                for (;;) {
                    for (int i = 0; i < kBatch; ++i, ++next)
                        db->writeRow("products", product(next, "batch", next / kBatch), WriteMode::Insert);
                    // Every other batch also rewrites older rows: more pages per commit.
                    if ((next / kBatch) % 2 == 0)
                        for (int64_t id = 0; id < next; id += 97)
                            db->writeRow("products", product(id, "touched", next), WriteMode::Upsert);
                    db->commit("batch");
                }
            } catch (...) {
            }
            ::_exit(1);
        }
        ::usleep(static_cast<useconds_t>(20000 + rng.below(120000)));
        ::kill(child, SIGKILL);
        int status = 0;
        ::waitpid(child, &status, 0);
        CHECK(WIFSIGNALED(status)); // it was really killed in the middle of its work

        auto db = Database::open(dir);
        expectHealthy(*db);
        const uint64_t rows = db->getTable(db->head(), "products").rowCount;
        CHECK_EQ(rows % kBatch, 0u);   // no half-written batch
        CHECK(rows >= lastRows);        // nothing committed earlier was lost
        Table t = dump(*db, db->head());
        CHECK_EQ(t.size(), rows);
        for (uint64_t id = 0; id < rows; ++id) CHECK(t.count(static_cast<int64_t>(id)));
        lastRows = rows;
    }
    CHECK(lastRows > 0); // the children did get some commits through
    std::filesystem::remove_all(dir);
}
