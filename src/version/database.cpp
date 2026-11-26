#include "version/database.h"

#include <cctype>
#include <charconv>
#include <ctime>
#include <filesystem>
#include <stdexcept>

#include "common/error.h"
#include "types/codec.h"

// Every durable operation ends in exactly one Pager::commit(), i.e. one meta switch
// (DESIGN.md 4.2):
//   commit / commitMerge : new Commit in the commits tree + branch pointer moved
//   createBranch         : new entry in the refs tree
//   checkout             : HEAD entry in the refs tree
//   merge (fast-forward) : branch pointer moved

namespace branchdb {

namespace {

std::string dataFilePath(const std::string& directory) {
    return (std::filesystem::path(directory) / Database::kDataFileName).string();
}

bool equalsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::toupper(static_cast<unsigned char>(a[i])) != std::toupper(static_cast<unsigned char>(b[i])))
            return false;
    return true;
}

} // namespace

// ---------------------------------------------------------------- open / create

Database::Database(std::unique_ptr<Pager> pager)
    : pager_(std::move(pager)), tree_(*pager_), catalog_(tree_), commits_(tree_), refs_(tree_) {}

Database::~Database() = default;

bool Database::exists(const std::string& directory) {
    return std::filesystem::exists(dataFilePath(directory));
}

std::unique_ptr<Database> Database::create(const std::string& directory, Options options) {
    if (exists(directory))
        throw Error(ErrorCode::AlreadyExists, "a database already exists in '" + directory + "'");
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) throw Error(ErrorCode::IO, "cannot create directory '" + directory + "': " + ec.message());
    std::unique_ptr<File> file = PosixFile::open(dataFilePath(directory), true);
    PosixFile::syncDirectory(directory);
    return createOn(std::move(file), options);
}

std::unique_ptr<Database> Database::open(const std::string& directory, Options options) {
    if (!exists(directory))
        throw Error(ErrorCode::NotFound, "no database in '" + directory + "'");
    return openOn(PosixFile::open(dataFilePath(directory), false), options);
}

std::unique_ptr<Database> Database::createOn(std::unique_ptr<File> file, Options options) {
    std::unique_ptr<Database> db(new Database(Pager::create(std::move(file), options.pager)));
    db->initialize();
    db->loadSession();
    return db;
}

std::unique_ptr<Database> Database::openOn(std::unique_ptr<File> file, Options options) {
    std::unique_ptr<Database> db(new Database(Pager::open(std::move(file), options.pager)));
    // A crash between creating the file and the first transaction leaves a valid but
    // empty file; finish the initialization then.
    if (db->pager_->meta().refsRoot == kNullPage) db->initialize();
    db->loadSession();
    return db;
}

void Database::initialize() {
    Meta m = pager_->meta();
    Commit root;
    root.id = 0;
    root.catalogRoot = kNullPage;
    root.timestamp = static_cast<int64_t>(std::time(nullptr));
    root.message = "initial commit";
    m.commitsRoot = commits_.put(kNullPage, root);
    m.refsRoot = refs_.setBranch(kNullPage, kDefaultBranch, root.id);
    m.refsRoot = refs_.setHeadBranch(m.refsRoot, kDefaultBranch);
    m.nextCommitId = 1;
    pager_->commit(m);
}

void Database::loadSession() {
    const Meta& m = pager_->meta();
    branch_ = refs_.headBranch(m.refsRoot);
    std::optional<CommitId> head = refs_.findBranch(m.refsRoot, branch_);
    if (!head) throw Error(ErrorCode::Corruption, "current branch '" + branch_ + "' does not exist");
    head_ = *head;
    headCatalog_ = commits_.get(m.commitsRoot, head_).catalogRoot;
    resetWorking(headCatalog_);
    statement_.reset();
    merge_.reset();
}

// ---------------------------------------------------------------- working state

void Database::resetWorking(PageId catalogRoot) {
    workingCatalog_ = catalogRoot;
    tables_.clear();
}

Database::WorkingTable& Database::workingTable(std::string_view name) {
    auto it = tables_.find(std::string(name));
    if (it != tables_.end()) return it->second;
    return tables_.emplace(std::string(name), WorkingTable{catalog_.get(workingCatalog_, name), false})
        .first->second;
}

void Database::syncCatalog() {
    for (auto& [name, table] : tables_) {
        if (!table.dirty) continue;
        workingCatalog_ = catalog_.put(workingCatalog_, table.info);
        table.dirty = false;
    }
}

Snapshot Database::working() {
    syncCatalog();
    return Snapshot{workingCatalog_};
}

void Database::requireWritable() const {
    if (merge_)
        throw Error(ErrorCode::State,
                    "a merge is in progress: resolve the conflicts, then MERGE COMMIT or MERGE ABORT");
}

void Database::requireNoStatement() const {
    if (statement_) throw std::logic_error("Database: a statement savepoint is open");
}

// ---------------------------------------------------------------- refs

CommitId Database::resolve(std::string_view ref) const {
    const Meta& m = pager_->meta();
    const size_t tilde = ref.find('~');
    const std::string_view name = ref.substr(0, tilde);

    CommitId id;
    if (equalsIgnoreCase(name, "HEAD")) {
        id = head_;
    } else if (std::optional<CommitId> branch = refs_.findBranch(m.refsRoot, name)) {
        id = *branch;
    } else if (std::optional<CommitId> commit = parseCommitId(name)) {
        if (!commits_.find(m.commitsRoot, *commit))
            throw Error(ErrorCode::NotFound, "no such commit " + std::string(name));
        id = *commit;
    } else {
        throw Error(ErrorCode::NotFound, "unknown branch or commit '" + std::string(name) + "'");
    }

    // Suffixes: "~" (one step) or "~N", repeatable.
    std::string_view rest = tilde == std::string_view::npos ? std::string_view() : ref.substr(tilde);
    while (!rest.empty()) {
        if (rest[0] != '~') throw Error(ErrorCode::InvalidArgument, "malformed ref '" + std::string(ref) + "'");
        rest.remove_prefix(1);
        uint64_t steps = 1;
        if (!rest.empty() && rest[0] != '~') {
            auto [end, ec] = std::from_chars(rest.data(), rest.data() + rest.size(), steps);
            if (ec != std::errc())
                throw Error(ErrorCode::InvalidArgument, "malformed ref '" + std::string(ref) + "'");
            rest.remove_prefix(static_cast<size_t>(end - rest.data()));
        }
        for (uint64_t i = 0; i < steps; ++i) {
            Commit c = commits_.get(m.commitsRoot, id);
            if (c.parents.empty())
                throw Error(ErrorCode::NotFound, "'" + std::string(ref) + "' goes beyond the first commit");
            id = c.parents[0];
        }
    }
    return id;
}

Commit Database::getCommit(CommitId id) const { return commits_.get(pager_->meta().commitsRoot, id); }

Snapshot Database::snapshotAt(CommitId commit) const { return Snapshot{getCommit(commit).catalogRoot}; }

// ---------------------------------------------------------------- schema

void Database::createTable(const TableSchema& schema) {
    requireWritable();
    schema.validate();
    syncCatalog();
    if (catalog_.find(workingCatalog_, schema.name))
        throw Error(ErrorCode::AlreadyExists, "table '" + schema.name + "' already exists");
    TableInfo info{schema, kNullPage, 0};
    if (schema.name.size() > kMaxKeySize ||
        schema.name.size() + info.encode().size() > kMaxRecordSize)
        throw Error(ErrorCode::Constraint, "table definition is too large (too many or too long column names)");
    workingCatalog_ = catalog_.put(workingCatalog_, info);
}

std::optional<TableInfo> Database::findTable(Snapshot snapshot, std::string_view table) const {
    return catalog_.find(snapshot.catalogRoot, table);
}

TableInfo Database::getTable(Snapshot snapshot, std::string_view table) const {
    return catalog_.get(snapshot.catalogRoot, table);
}

std::vector<TableInfo> Database::listTables(Snapshot snapshot) const {
    return catalog_.list(snapshot.catalogRoot);
}

// ---------------------------------------------------------------- rows

namespace {

std::string fullKey(const TableSchema& schema, const std::vector<Value>& key) {
    if (key.size() != schema.primaryKey.size())
        throw Error(ErrorCode::InvalidArgument,
                    "table '" + schema.name + "' has a primary key of " +
                        std::to_string(schema.primaryKey.size()) + " column(s), got " +
                        std::to_string(key.size()) + " value(s)");
    return encodeKeyValues(schema, key);
}

std::string describeKey(const TableSchema& schema, std::string_view encodedKey) {
    std::string out = "(";
    bool first = true;
    for (const Value& v : decodeKey(schema, encodedKey)) {
        if (!first) out += ", ";
        first = false;
        out += v.isText() ? "'" + v.asText() + "'" : v.toString();
    }
    return out + ")";
}

} // namespace

std::optional<Row> Database::getRow(Snapshot snapshot, std::string_view table,
                                    const std::vector<Value>& key) const {
    TableInfo info = getTable(snapshot, table);
    std::optional<std::string> bytes = tree_.get(info.dataRoot, fullKey(info.schema, key));
    if (!bytes) return std::nullopt;
    return decodeRow(info.schema, *bytes);
}

void Database::scanRaw(Snapshot, const TableInfo& table, const KeyRange& range,
                       const std::function<bool(std::string_view, std::string_view)>& onRecord) const {
    BTreeCursor c(tree_, table.dataRoot);
    if (range.lower) c.seek(*range.lower);
    else c.seekFirst();
    for (; c.valid(); c.next()) {
        if (range.upper && c.key() >= *range.upper) break;
        if (!onRecord(c.key(), c.value())) break;
    }
}

void Database::scan(Snapshot snapshot, std::string_view table, const KeyRange& range,
                    const std::function<bool(const Row&)>& onRow) const {
    TableInfo info = getTable(snapshot, table);
    scanRaw(snapshot, info, range, [&](std::string_view, std::string_view value) {
        return onRow(decodeRow(info.schema, value));
    });
}

void Database::beginStatement() {
    requireNoStatement();
    syncCatalog();
    statement_ = StatementSavepoint{workingCatalog_, pager_->freeze()};
}

void Database::endStatement() { statement_.reset(); }

void Database::abortStatement() {
    if (!statement_) return;
    pager_->rollbackTo(statement_->pages);
    resetWorking(statement_->workingCatalog);
    statement_.reset();
}

PutResult Database::writeRow(std::string_view table, const Row& row, WriteMode mode) {
    requireWritable();
    WorkingTable& t = workingTable(table);
    EncodedRow rec = encodeRecord(t.info.schema, row);
    PutResult result;
    t.info.dataRoot = tree_.put(t.info.dataRoot, rec.key, rec.value,
                                mode == WriteMode::Insert ? PutMode::InsertOnly : PutMode::Upsert,
                                &result);
    switch (result) {
        case PutResult::Exists:
            throw Error(ErrorCode::Constraint, "duplicate primary key " +
                                                   describeKey(t.info.schema, rec.key) +
                                                   " in table '" + t.info.schema.name + "'");
        case PutResult::Inserted:
            ++t.info.rowCount;
            t.dirty = true;
            break;
        case PutResult::Replaced:
            t.dirty = true;
            break;
        case PutResult::Unchanged:
            break;
    }
    return result;
}

bool Database::deleteRow(std::string_view table, const std::vector<Value>& key) {
    requireWritable();
    return deleteRowByEncodedKey(table, fullKey(workingTable(table).info.schema, key));
}

bool Database::deleteRowByEncodedKey(std::string_view table, std::string_view key) {
    requireWritable();
    WorkingTable& t = workingTable(table);
    bool existed;
    t.info.dataRoot = tree_.erase(t.info.dataRoot, key, &existed);
    if (existed) {
        --t.info.rowCount;
        t.dirty = true;
    }
    return existed;
}

// ---------------------------------------------------------------- commit / rollback

bool Database::hasChanges() {
    syncCatalog();
    if (workingCatalog_ == headCatalog_) return false;
    if (!snapshotsEqual(tree_, headCatalog_, workingCatalog_)) return true;
    // Different pages, same rows (e.g. a row was inserted and deleted again): drop the
    // useless pages so that the state is clean in every sense.
    if (!merge_ && !statement_) {
        pager_->rollback();
        resetWorking(headCatalog_);
    }
    return false;
}

CommitId Database::createCommit(std::vector<CommitId> parents, const std::string& message) {
    if (message.size() > kMaxMessageSize)
        throw Error(ErrorCode::InvalidArgument, "commit message is longer than " +
                                                    std::to_string(kMaxMessageSize) + " bytes");
    syncCatalog();
    Meta m = pager_->meta();
    Commit c;
    c.id = m.nextCommitId;
    c.parents = std::move(parents);
    c.catalogRoot = workingCatalog_;
    c.timestamp = static_cast<int64_t>(std::time(nullptr));
    c.message = message;
    m.commitsRoot = commits_.put(m.commitsRoot, c);
    m.refsRoot = refs_.setBranch(m.refsRoot, branch_, c.id);
    m.nextCommitId = c.id + 1;
    pager_->commit(m); // the one atomic step

    head_ = c.id;
    headCatalog_ = workingCatalog_;
    return c.id;
}

CommitId Database::commit(const std::string& message) {
    requireNoStatement();
    if (merge_)
        throw Error(ErrorCode::State, "a merge is in progress: use MERGE COMMIT or MERGE ABORT");
    if (message.size() > kMaxMessageSize)
        throw Error(ErrorCode::InvalidArgument, "commit message is longer than " +
                                                    std::to_string(kMaxMessageSize) + " bytes");
    if (!hasChanges()) throw Error(ErrorCode::State, "nothing to commit");
    return createCommit({head_}, message);
}

void Database::rollback() {
    pager_->rollback();
    resetWorking(headCatalog_);
    statement_.reset();
    merge_.reset();
}

Status Database::status() {
    Status s;
    s.branch = branch_;
    s.head = head_;
    DiffOptions counters;
    counters.maxRowsPerTable = 0;
    s.changes = diff(head(), working(), counters);
    if (merge_) {
        s.merging = true;
        s.mergingBranch = merge_->theirsBranch;
        s.conflictsTotal = merge_->conflicts.size();
        s.conflictsUnresolved = merge_->unresolvedCount();
    }
    return s;
}

// ---------------------------------------------------------------- branches / history

void Database::createBranch(std::string_view name, std::optional<CommitId> at) {
    requireNoStatement();
    if (!isValidBranchName(name))
        throw Error(ErrorCode::InvalidArgument, "invalid branch name '" + std::string(name) + "'");
    Meta m = pager_->meta();
    if (refs_.findBranch(m.refsRoot, name))
        throw Error(ErrorCode::AlreadyExists, "branch '" + std::string(name) + "' already exists");
    const CommitId target = at.value_or(head_);
    commits_.get(m.commitsRoot, target); // must exist
    // A branch is one small record. Uncommitted working pages, if any, simply become
    // durable a little earlier; they stay unreferenced until a commit.
    m.refsRoot = refs_.setBranch(m.refsRoot, name, target);
    pager_->commit(m);
}

void Database::checkout(std::string_view branch) {
    requireNoStatement();
    if (merge_) throw Error(ErrorCode::State, "a merge is in progress: MERGE COMMIT or MERGE ABORT first");
    Meta m = pager_->meta();
    if (!refs_.findBranch(m.refsRoot, branch))
        throw Error(ErrorCode::NotFound, "no such branch '" + std::string(branch) + "'");
    if (hasChanges())
        throw Error(ErrorCode::State, "there are uncommitted changes: COMMIT or ROLLBACK first");
    if (branch == branch_) return;
    pager_->rollback();
    m.refsRoot = refs_.setHeadBranch(m.refsRoot, branch);
    pager_->commit(m);
    loadSession();
}

std::vector<BranchInfo> Database::branches() const {
    std::vector<BranchInfo> out;
    for (auto& [name, commit] : refs_.listBranches(pager_->meta().refsRoot))
        out.push_back(BranchInfo{name, commit, name == branch_});
    return out;
}

std::vector<Commit> Database::log(CommitId from, size_t limit) const {
    return commits_.log(pager_->meta().commitsRoot, from, limit);
}

std::vector<TableDiff> Database::diff(Snapshot a, Snapshot b, const DiffOptions& options) {
    return diffSnapshots(tree_, a.catalogRoot, b.catalogRoot, options);
}

// ---------------------------------------------------------------- merge

MergeResult Database::merge(std::string_view branch) {
    requireNoStatement();
    if (merge_) throw Error(ErrorCode::State, "a merge is already in progress");
    Meta m = pager_->meta();
    std::optional<CommitId> theirsId = refs_.findBranch(m.refsRoot, branch);
    if (!theirsId) throw Error(ErrorCode::NotFound, "no such branch '" + std::string(branch) + "'");
    if (branch == branch_) throw Error(ErrorCode::InvalidArgument, "cannot merge a branch into itself");
    if (hasChanges())
        throw Error(ErrorCode::State, "there are uncommitted changes: COMMIT or ROLLBACK first");
    pager_->rollback();
    resetWorking(headCatalog_);

    const CommitId ours = head_, theirs = *theirsId;
    MergeResult result;

    if (commits_.isAncestor(m.commitsRoot, theirs, ours)) {
        result.status = MergeStatus::AlreadyUpToDate;
        result.base = theirs;
        return result;
    }
    if (commits_.isAncestor(m.commitsRoot, ours, theirs)) {
        // Nothing happened on our side since the branches diverged: just move the pointer.
        m.refsRoot = refs_.setBranch(m.refsRoot, branch_, theirs);
        pager_->commit(m);
        loadSession();
        result.status = MergeStatus::FastForward;
        result.base = ours;
        result.commit = theirs;
        return result;
    }

    result.base = commits_.mergeBase(m.commitsRoot, ours, theirs);
    const PageId baseCatalog = commits_.get(m.commitsRoot, result.base).catalogRoot;
    const PageId theirsCatalog = commits_.get(m.commitsRoot, theirs).catalogRoot;

    MergeOutcome outcome;
    try {
        outcome = mergeSnapshots(tree_, baseCatalog, headCatalog_, theirsCatalog);
    } catch (...) {
        pager_->rollback();
        resetWorking(headCatalog_);
        throw;
    }
    resetWorking(outcome.catalogRoot);
    result.rowsTakenFromTheirs = outcome.rowsTakenFromTheirs;
    result.conflicts = outcome.conflicts.size();

    if (outcome.conflicts.empty()) {
        result.commit = createCommit({ours, theirs}, "Merge branch '" + std::string(branch) +
                                                         "' into '" + branch_ + "'");
        result.status = MergeStatus::Merged;
        return result;
    }

    MergeState state;
    state.theirsBranch = std::string(branch);
    state.oursCommit = ours;
    state.theirsCommit = theirs;
    state.baseCommit = result.base;
    state.conflicts = std::move(outcome.conflicts);
    merge_ = std::move(state);
    result.status = MergeStatus::Conflicts;
    return result;
}

const MergeState& Database::mergeState() const {
    if (!merge_) throw Error(ErrorCode::State, "no merge in progress");
    return *merge_;
}

void Database::applyResolution(const Conflict& conflict, const Resolution& resolution) {
    WorkingTable& t = workingTable(conflict.table);
    const TableSchema& schema = t.info.schema;

    std::optional<Row> row;
    switch (resolution.kind) {
        case Resolution::Kind::Ours: row = conflict.ours; break;
        case Resolution::Kind::Theirs: row = conflict.theirs; break;
        case Resolution::Kind::Delete: break;
        case Resolution::Kind::Custom:
            schema.validateRow(resolution.custom);
            if (encodeKey(schema, resolution.custom) != conflict.key)
                throw Error(ErrorCode::InvalidArgument,
                            "the new row must keep the primary key " + describeKey(schema, conflict.key));
            row = resolution.custom;
            break;
    }

    if (row) {
        EncodedRow rec = encodeRecord(schema, *row);
        PutResult r;
        t.info.dataRoot = tree_.put(t.info.dataRoot, rec.key, rec.value, PutMode::Upsert, &r);
        if (r == PutResult::Inserted) ++t.info.rowCount;
    } else {
        bool existed;
        t.info.dataRoot = tree_.erase(t.info.dataRoot, conflict.key, &existed);
        if (existed) --t.info.rowCount;
    }
    t.dirty = true;
}

void Database::resolveConflict(std::string_view table, const std::vector<Value>& key,
                               const Resolution& resolution) {
    mergeState();
    const std::string encoded = fullKey(workingTable(table).info.schema, key);
    for (const Conflict& c : merge_->conflicts) {
        if (c.table != table || c.key != encoded) continue;
        applyResolution(c, resolution);
        merge_->resolutions[{c.table, c.key}] = resolution;
        return;
    }
    throw Error(ErrorCode::NotFound, "there is no conflict in table '" + std::string(table) +
                                         "' for key " +
                                         describeKey(workingTable(table).info.schema, encoded));
}

size_t Database::resolveAll(Resolution::Kind kind) {
    mergeState();
    if (kind == Resolution::Kind::Custom)
        throw Error(ErrorCode::InvalidArgument, "RESOLVE ALL needs OURS, THEIRS or DELETE");
    size_t resolved = 0;
    for (const Conflict& c : merge_->conflicts) {
        if (merge_->resolutions.count({c.table, c.key})) continue;
        Resolution r;
        r.kind = kind;
        applyResolution(c, r);
        merge_->resolutions[{c.table, c.key}] = r;
        ++resolved;
    }
    return resolved;
}

CommitId Database::commitMerge(const std::string& message) {
    mergeState();
    if (size_t left = merge_->unresolvedCount())
        throw Error(ErrorCode::State, std::to_string(left) + " conflict(s) are still unresolved");
    const std::string text = message.empty() ? "Merge branch '" + merge_->theirsBranch + "' into '" +
                                                   branch_ + "'"
                                             : message;
    // Everything the merge produced becomes durable in this single step.
    CommitId id = createCommit({merge_->oursCommit, merge_->theirsCommit}, text);
    merge_.reset();
    return id;
}

void Database::abortMerge() {
    mergeState();
    rollback();
}

// ---------------------------------------------------------------- check

Database::CheckReport Database::check() {
    CheckReport report;
    const Meta& m = pager_->meta();
    report.filePages = m.pageCount;
    BTree::VerifyMemo memo;

    auto guarded = [&](const std::string& what, const std::function<void()>& body) {
        try {
            body();
        } catch (const Error& e) {
            report.problems.push_back(what + ": " + e.what());
        }
    };

    guarded("refs tree", [&] { tree_.verify(m.refsRoot, &memo); });
    guarded("commits tree", [&] { tree_.verify(m.commitsRoot, &memo); });

    guarded("commits", [&] {
        BTreeCursor c(tree_, m.commitsRoot);
        for (c.seekFirst(); c.valid(); c.next()) {
            const Commit commit = Commit::decode(c.value());
            const std::string label = "commit " + formatCommitId(commit.id);
            ++report.commits;
            guarded(label, [&] {
                if (commit.id >= m.nextCommitId) throw Error(ErrorCode::Corruption, "id is beyond the counter");
                for (CommitId p : commit.parents) {
                    if (p >= commit.id) throw Error(ErrorCode::Corruption, "parent is not older than the commit");
                    commits_.get(m.commitsRoot, p);
                }
                tree_.verify(commit.catalogRoot, &memo);
                for (const TableInfo& table : catalog_.list(commit.catalogRoot)) {
                    ++report.tablesChecked;
                    guarded(label + ", table '" + table.schema.name + "'", [&] {
                        // Rows are decoded once per leaf: leaves shared by several commits
                        // are remembered in `memo`.
                        BTree::RecordVisitor visitor = [&](std::string_view key, std::string_view value) {
                            Row row = decodeRow(table.schema, value);
                            table.schema.validateRow(row);
                            if (encodeKey(table.schema, row) != key)
                                throw Error(ErrorCode::Corruption, "row is stored under a wrong key");
                        };
                        const uint64_t rows = tree_.verify(table.dataRoot, &memo, &visitor);
                        if (rows != table.rowCount)
                            throw Error(ErrorCode::Corruption,
                                        "row counter says " + std::to_string(table.rowCount) +
                                            ", the tree holds " + std::to_string(rows));
                    });
                }
            });
        }
    });

    guarded("branches", [&] {
        for (auto& [name, commit] : refs_.listBranches(m.refsRoot)) {
            ++report.branches;
            if (!commits_.find(m.commitsRoot, commit))
                report.problems.push_back("branch '" + name + "' points to a missing commit");
        }
        if (!refs_.findBranch(m.refsRoot, refs_.headBranch(m.refsRoot)))
            report.problems.push_back("the current branch does not exist");
    });

    report.reachablePages = memo.size();
    return report;
}

} // namespace branchdb
