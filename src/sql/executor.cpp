#include "sql/executor.h"

#include <algorithm>
#include <ctime>
#include <map>
#include <set>

#include "common/error.h"
#include "io/csv.h"
#include "sql/parser.h"
#include "types/codec.h"

namespace branchdb::sql {

// ---------------------------------------------------------------- formatting

std::string formatTable(const ResultSet& result) {
    if (result.columns.empty()) return {};
    std::vector<size_t> width(result.columns.size());
    for (size_t i = 0; i < width.size(); ++i) width[i] = result.columns[i].size();
    for (const auto& row : result.rows)
        for (size_t i = 0; i < row.size() && i < width.size(); ++i)
            width[i] = std::max(width[i], row[i].size());

    auto line = [&](const std::vector<std::string>& cells) {
        std::string s;
        for (size_t i = 0; i < width.size(); ++i) {
            const std::string& cell = i < cells.size() ? cells[i] : std::string();
            s += (i ? " | " : "") + cell + std::string(width[i] - cell.size(), ' ');
        }
        while (!s.empty() && s.back() == ' ') s.pop_back();
        return s + "\n";
    };

    std::string out = line(result.columns);
    for (size_t i = 0; i < width.size(); ++i) out += (i ? "-+-" : "") + std::string(width[i], '-');
    out += "\n";
    for (const auto& row : result.rows) out += line(row);
    return out;
}

namespace {

std::string plural(uint64_t n, const char* noun) {
    return std::to_string(n) + " " + noun + (n == 1 ? "" : "s");
}

// SQL-like rendering: text in quotes.
std::string quoted(const Value& v) {
    if (!v.isText()) return v.toString();
    std::string out = "'";
    for (char c : v.asText()) {
        if (c == '\'') out.push_back('\'');
        out.push_back(c);
    }
    return out + "'";
}

std::string tuple(const std::vector<Value>& values) {
    std::string out = "(";
    for (size_t i = 0; i < values.size(); ++i) out += (i ? ", " : "") + quoted(values[i]);
    return out + ")";
}

std::string keyTuple(const TableSchema& schema, const Row& row) {
    std::vector<Value> key;
    for (uint32_t idx : schema.primaryKey) key.push_back(row[idx]);
    return tuple(key);
}

std::string rowOrAbsent(const std::optional<Row>& row) { return row ? tuple(*row) : "(absent)"; }

std::string formatTime(int64_t timestamp) {
    std::time_t t = static_cast<std::time_t>(timestamp);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

// ---------------------------------------------------------------- WHERE

// A condition bound to a schema: column names resolved, literal types checked.
struct Predicate {
    Expr::Kind kind;
    uint32_t column = 0;
    CompareOp op = CompareOp::Eq;
    Value literal;
    bool negated = false;
    std::unique_ptr<Predicate> lhs, rhs;
};

std::unique_ptr<Predicate> bind(const TableSchema& schema, const Expr* expr) {
    if (!expr) return nullptr;
    auto p = std::make_unique<Predicate>();
    p->kind = expr->kind;
    switch (expr->kind) {
        case Expr::Kind::And:
        case Expr::Kind::Or:
            p->lhs = bind(schema, expr->lhs.get());
            p->rhs = bind(schema, expr->rhs.get());
            break;
        case Expr::Kind::Not:
            p->lhs = bind(schema, expr->lhs.get());
            break;
        case Expr::Kind::Compare:
        case Expr::Kind::IsNull: {
            std::optional<uint32_t> index = schema.findColumn(expr->column);
            if (!index)
                throw Error(ErrorCode::InvalidArgument, "table '" + schema.name + "' has no column '" + expr->column + "'");
            p->column = *index;
            p->op = expr->op;
            p->negated = expr->negated;
            p->literal = expr->literal;
            const Column& column = schema.columns[*index];
            if (expr->kind == Expr::Kind::Compare && !p->literal.isNull() && !p->literal.hasType(column.type))
                throw Error(ErrorCode::InvalidArgument, "cannot compare column '" + column.name + "' (" +
                                                            typeName(column.type) + ") with " + quoted(p->literal));
            break;
        }
    }
    return p;
}

// Two-valued logic: a comparison with NULL is simply false.
bool matches(const Predicate* p, const Row& row) {
    if (!p) return true;
    switch (p->kind) {
        case Expr::Kind::And: return matches(p->lhs.get(), row) && matches(p->rhs.get(), row);
        case Expr::Kind::Or: return matches(p->lhs.get(), row) || matches(p->rhs.get(), row);
        case Expr::Kind::Not: return !matches(p->lhs.get(), row);
        case Expr::Kind::IsNull: return row[p->column].isNull() != p->negated;
        case Expr::Kind::Compare: {
            const Value& v = row[p->column];
            if (v.isNull() || p->literal.isNull()) return false;
            const int c = Value::compare(v, p->literal);
            switch (p->op) {
                case CompareOp::Eq: return c == 0;
                case CompareOp::Ne: return c != 0;
                case CompareOp::Lt: return c < 0;
                case CompareOp::Le: return c <= 0;
                case CompareOp::Gt: return c > 0;
                case CompareOp::Ge: return c >= 0;
            }
        }
    }
    return false;
}

// The smallest string greater than every string that starts with `prefix`;
// nullopt if there is none (the prefix is all 0xFF).
std::optional<std::string> prefixSuccessor(std::string prefix) {
    while (!prefix.empty() && static_cast<unsigned char>(prefix.back()) == 0xFF) prefix.pop_back();
    if (prefix.empty()) return std::nullopt;
    prefix.back() = static_cast<char>(static_cast<unsigned char>(prefix.back()) + 1);
    return prefix;
}

void collectConjuncts(const Predicate* p, std::vector<const Predicate*>& out) {
    if (!p) return;
    if (p->kind == Expr::Kind::And) {
        collectConjuncts(p->lhs.get(), out);
        collectConjuncts(p->rhs.get(), out);
    } else if (p->kind == Expr::Kind::Compare && !p->literal.isNull()) {
        out.push_back(p);
    }
}

// Access path. Conditions joined by AND that fix a prefix of the primary key with "=" and
// optionally bound the next key column with a range turn into a key range of the index.
// The range only narrows the scan: every row is still checked against the full condition.
KeyRange planRange(const TableSchema& schema, const Predicate* where) {
    std::vector<const Predicate*> conjuncts;
    collectConjuncts(where, conjuncts);
    KeyRange range;
    std::vector<Value> prefix;

    for (uint32_t column : schema.primaryKey) {
        const Predicate* equality = nullptr;
        for (const Predicate* c : conjuncts)
            if (c->column == column && c->op == CompareOp::Eq) equality = c;
        if (equality) {
            prefix.push_back(equality->literal);
            continue;
        }
        // No equality on this column: use range conditions on it, then stop.
        const std::string base = encodeKeyValues(schema, prefix);
        if (!prefix.empty()) {
            range.lower = base;
            range.upper = prefixSuccessor(base);
        }
        for (const Predicate* c : conjuncts) {
            if (c->column != column) continue;
            std::vector<Value> bound = prefix;
            bound.push_back(c->literal);
            const std::string key = encodeKeyValues(schema, bound);
            std::optional<std::string> lower, upper;
            bool hasUpper = false;
            switch (c->op) {
                case CompareOp::Ge: lower = key; break;
                case CompareOp::Gt: lower = prefixSuccessor(key); if (!lower) lower = key; break;
                case CompareOp::Lt: upper = key; hasUpper = true; break;
                case CompareOp::Le: upper = prefixSuccessor(key); hasUpper = upper.has_value(); break;
                default: break;
            }
            if (lower && (!range.lower || *lower > *range.lower)) range.lower = lower;
            if (hasUpper && (!range.upper || *upper < *range.upper)) range.upper = upper;
        }
        return range;
    }
    // Every key column is fixed: a point lookup.
    const std::string key = encodeKeyValues(schema, prefix);
    range.lower = key;
    range.upper = key + '\0';
    return range;
}

std::string conflictLabel(const Resolution& r) {
    switch (r.kind) {
        case Resolution::Kind::Ours: return "ours";
        case Resolution::Kind::Theirs: return "theirs";
        case Resolution::Kind::Delete: return "delete";
        case Resolution::Kind::Custom: return "values " + tuple(r.custom);
    }
    return "?";
}

// ---------------------------------------------------------------- statements

class Runner {
public:
    explicit Runner(Database& db) : db_(db) {}

    ResultSet operator()(const CreateTable& s) {
        db_.createTable(s.schema);
        return message("Table '" + s.schema.name + "' created");
    }

    ResultSet operator()(const ListTables&) {
        ResultSet r;
        r.columns = {"table", "rows", "columns"};
        for (const TableInfo& t : db_.listTables(db_.working())) {
            std::string columns;
            for (const Column& c : t.schema.columns) columns += (columns.empty() ? "" : ", ") + c.name;
            r.rows.push_back({t.schema.name, std::to_string(t.rowCount), columns});
        }
        r.message = "(" + plural(r.rows.size(), "table") + ")";
        return r;
    }

    ResultSet operator()(const Describe& s) {
        const TableInfo t = db_.getTable(db_.working(), s.table);
        ResultSet r;
        r.columns = {"column", "type", "null", "key"};
        for (uint32_t i = 0; i < t.schema.columns.size(); ++i) {
            const Column& c = t.schema.columns[i];
            auto pos = std::find(t.schema.primaryKey.begin(), t.schema.primaryKey.end(), i);
            r.rows.push_back({c.name, typeName(c.type), c.notNull ? "NOT NULL" : "",
                              pos == t.schema.primaryKey.end()
                                  ? ""
                                  : "PK" + (t.schema.primaryKey.size() > 1
                                                ? std::to_string(pos - t.schema.primaryKey.begin() + 1)
                                                : std::string())});
        }
        r.message = "(" + plural(t.rowCount, "row") + ")";
        return r;
    }

    // All rows are validated before the first one is written, so a failing INSERT leaves
    // the table untouched without the cost of a savepoint.
    ResultSet operator()(const Insert& s) {
        const Snapshot now = db_.working();
        const TableInfo table = db_.getTable(now, s.table);
        const TableSchema& schema = table.schema;

        std::vector<uint32_t> target;
        if (s.columns.empty()) {
            for (uint32_t i = 0; i < schema.columns.size(); ++i) target.push_back(i);
        } else {
            std::set<uint32_t> used;
            for (const std::string& name : s.columns) {
                std::optional<uint32_t> index = schema.findColumn(name);
                if (!index) throw Error(ErrorCode::InvalidArgument, "table '" + s.table + "' has no column '" + name + "'");
                if (!used.insert(*index).second) throw Error(ErrorCode::InvalidArgument, "column '" + name + "' is listed twice");
                target.push_back(*index);
            }
        }

        std::vector<Row> rows;
        std::set<std::string> keys;
        for (const Row& values : s.rows) {
            if (values.size() != target.size())
                throw Error(ErrorCode::Constraint, "expected " + plural(target.size(), "value") + ", got " +
                                                       std::to_string(values.size()));
            Row row(schema.columns.size());
            for (size_t i = 0; i < values.size(); ++i) row[target[i]] = values[i];
            const EncodedRow rec = encodeRecord(schema, row); // types, NOT NULL, size limits
            if (!keys.insert(rec.key).second || db_.getRow(now, s.table, decodeKey(schema, rec.key)))
                throw Error(ErrorCode::Constraint, "duplicate primary key " + keyTuple(schema, row) +
                                                       " in table '" + s.table + "'");
            rows.push_back(std::move(row));
        }
        for (const Row& row : rows) db_.writeRow(s.table, row, WriteMode::Insert);
        return message(plural(rows.size(), "row") + " inserted");
    }

    ResultSet operator()(const Select& s) {
        const Snapshot snapshot = s.asOf ? db_.snapshotAt(db_.resolve(*s.asOf)) : db_.working();
        const TableInfo table = db_.getTable(snapshot, s.table);
        const TableSchema& schema = table.schema;
        const std::unique_ptr<Predicate> where = bind(schema, s.where.get());

        ResultSet r;
        if (s.count) {
            uint64_t n = 0;
            if (!where) {
                n = table.rowCount; // kept in the catalog
            } else {
                db_.scanRaw(snapshot, table, planRange(schema, where.get()),
                            [&](std::string_view, std::string_view value) {
                                n += matches(where.get(), decodeRow(schema, value));
                                return true;
                            });
            }
            r.columns = {"count"};
            r.rows.push_back({std::to_string(n)});
            return r;
        }

        std::vector<uint32_t> projection;
        if (s.columns.empty()) {
            for (uint32_t i = 0; i < schema.columns.size(); ++i) projection.push_back(i);
        } else {
            for (const std::string& name : s.columns) {
                std::optional<uint32_t> index = schema.findColumn(name);
                if (!index) throw Error(ErrorCode::InvalidArgument, "table '" + s.table + "' has no column '" + name + "'");
                projection.push_back(*index);
            }
        }
        for (uint32_t i : projection) r.columns.push_back(schema.columns[i].name);

        const uint64_t limit = s.limit.value_or(UINT64_MAX);
        if (limit > 0)
            db_.scanRaw(snapshot, table, planRange(schema, where.get()),
                        [&](std::string_view, std::string_view value) {
                            const Row row = decodeRow(schema, value);
                            if (!matches(where.get(), row)) return true;
                            std::vector<std::string> cells;
                            for (uint32_t i : projection) cells.push_back(row[i].toString());
                            r.rows.push_back(std::move(cells));
                            return r.rows.size() < limit;
                        });
        r.message = "(" + plural(r.rows.size(), "row") + ")";
        return r;
    }

    // Matching rows are collected first and changed afterwards: the scan never sees its own
    // writes, and all new rows are validated before the first one is written.
    ResultSet operator()(const Update& s) {
        const Snapshot now = db_.working();
        const TableInfo table = db_.getTable(now, s.table);
        const TableSchema& schema = table.schema;

        std::vector<std::pair<uint32_t, Value>> assignments;
        for (const auto& [name, value] : s.assignments) {
            std::optional<uint32_t> index = schema.findColumn(name);
            if (!index) throw Error(ErrorCode::InvalidArgument, "table '" + s.table + "' has no column '" + name + "'");
            if (schema.isKeyColumn(*index))
                throw Error(ErrorCode::InvalidArgument,
                            "primary key column '" + name + "' cannot be updated (delete and insert the row instead)");
            assignments.emplace_back(*index, value);
        }
        const std::unique_ptr<Predicate> where = bind(schema, s.where.get());

        std::vector<Row> updated;
        db_.scanRaw(now, table, planRange(schema, where.get()), [&](std::string_view, std::string_view value) {
            Row row = decodeRow(schema, value);
            if (!matches(where.get(), row)) return true;
            for (const auto& [index, v] : assignments) row[index] = v;
            encodeRecord(schema, row); // validate now, write later
            updated.push_back(std::move(row));
            return true;
        });
        uint64_t changed = 0;
        for (const Row& row : updated) changed += db_.writeRow(s.table, row, WriteMode::Upsert) == PutResult::Replaced;
        std::string text = plural(updated.size(), "row") + " matched, " + std::to_string(changed) + " changed";
        return message(text);
    }

    ResultSet operator()(const Delete& s) {
        const Snapshot now = db_.working();
        const TableInfo table = db_.getTable(now, s.table);
        const std::unique_ptr<Predicate> where = bind(table.schema, s.where.get());

        std::vector<std::string> keys;
        db_.scanRaw(now, table, planRange(table.schema, where.get()), [&](std::string_view key, std::string_view value) {
            if (!where || matches(where.get(), decodeRow(table.schema, value))) keys.emplace_back(key);
            return true;
        });
        for (const std::string& key : keys) db_.deleteRowByEncodedKey(s.table, key);
        return message(plural(keys.size(), "row") + " deleted");
    }

    ResultSet operator()(const CommitStmt& s) {
        const CommitId id = db_.commit(s.message.empty() ? "(no message)" : s.message);
        return message("Committed " + formatCommitId(id) + " on " + db_.currentBranch());
    }

    ResultSet operator()(const Rollback&) {
        const bool merging = db_.isMerging();
        db_.rollback();
        return message(merging ? "Merge aborted, uncommitted changes discarded" : "Uncommitted changes discarded");
    }

    ResultSet operator()(const StatusStmt&) {
        const Status st = db_.status();
        std::string text = "On branch " + st.branch + " at " + formatCommitId(st.head) + "\n";
        if (st.merging)
            text += "Merging branch '" + st.mergingBranch + "': " + plural(st.conflictsTotal, "conflict") + ", " +
                    std::to_string(st.conflictsUnresolved) + " unresolved\n";
        if (st.changes.empty()) {
            text += "No uncommitted changes";
        } else {
            text += "Uncommitted changes:";
            for (const TableDiff& d : st.changes)
                text += "\n  " + d.table + (d.tableAdded ? " (new table)" : "") + ": +" + std::to_string(d.added) +
                        " -" + std::to_string(d.removed) + " ~" + std::to_string(d.modified);
        }
        return message(text);
    }

    ResultSet operator()(const CreateBranch& s) {
        const std::optional<CommitId> at = s.at ? std::optional<CommitId>(db_.resolve(*s.at)) : std::nullopt;
        db_.createBranch(s.name, at);
        return message("Branch '" + s.name + "' created at " + formatCommitId(at.value_or(db_.headCommit())));
    }

    ResultSet operator()(const ListBranches&) {
        ResultSet r;
        r.columns = {"", "branch", "commit", "message"};
        for (const BranchInfo& b : db_.branches())
            r.rows.push_back({b.current ? "*" : "", b.name, formatCommitId(b.commit), db_.getCommit(b.commit).message});
        return r;
    }

    ResultSet operator()(const Checkout& s) {
        db_.checkout(s.branch);
        return message("Switched to branch '" + s.branch + "' at " + formatCommitId(db_.headCommit()));
    }

    ResultSet operator()(const Log& s) {
        const CommitId from = s.from ? db_.resolve(*s.from) : db_.headCommit();
        std::map<CommitId, std::string> labels;
        for (const BranchInfo& b : db_.branches())
            labels[b.commit] += (labels[b.commit].empty() ? "" : ", ") + b.name;
        ResultSet r;
        r.columns = {"commit", "parents", "time", "branches", "message"};
        for (const Commit& c : db_.log(from, s.limit.value_or(SIZE_MAX))) {
            std::string parents;
            for (CommitId p : c.parents) parents += (parents.empty() ? "" : " ") + formatCommitId(p);
            r.rows.push_back({formatCommitId(c.id), parents, formatTime(c.timestamp), labels[c.id], c.message});
        }
        return r;
    }

    ResultSet operator()(const Diff& s) {
        Snapshot a, b;
        std::string title;
        if (s.refs.empty()) {
            a = db_.head();
            b = db_.working();
            title = "HEAD -> working state";
        } else if (s.refs.size() == 1) {
            a = db_.snapshotAt(db_.resolve(s.refs[0]));
            b = db_.working();
            title = s.refs[0] + " -> working state";
        } else {
            a = db_.snapshotAt(db_.resolve(s.refs[0]));
            b = db_.snapshotAt(db_.resolve(s.refs[1]));
            title = s.refs[0] + " -> " + s.refs[1];
        }
        DiffOptions options;
        options.maxRowsPerTable = s.limit.value_or(50);
        if (s.table) {
            if (!db_.findTable(a, *s.table) && !db_.findTable(b, *s.table))
                throw Error(ErrorCode::NotFound, "no such table '" + *s.table + "'");
            options.onlyTable = *s.table;
        }

        std::string text = "Diff " + title;
        const std::vector<TableDiff> diffs = db_.diff(a, b, options);
        if (diffs.empty()) return message(text + "\n  no differences");
        for (const TableDiff& d : diffs) {
            text += "\n" + d.table + (d.tableAdded ? " (new table)" : d.tableRemoved ? " (removed table)" : "") +
                    ": +" + std::to_string(d.added) + " added, -" + std::to_string(d.removed) + " removed, ~" +
                    std::to_string(d.modified) + " modified";
            for (const RowChange& c : d.changes) {
                switch (c.kind) {
                    case ChangeKind::Added: text += "\n  + " + tuple(c.after); break;
                    case ChangeKind::Removed: text += "\n  - " + tuple(c.before); break;
                    case ChangeKind::Modified: {
                        text += "\n  ~ " + keyTuple(d.schema, c.after) + " ";
                        bool first = true;
                        for (size_t i = 0; i < c.after.size(); ++i) {
                            if (c.before[i] == c.after[i]) continue;
                            text += (first ? "" : ", ") + d.schema.columns[i].name + ": " + quoted(c.before[i]) +
                                    " -> " + quoted(c.after[i]);
                            first = false;
                        }
                        break;
                    }
                }
            }
            if (d.total() > d.changes.size())
                text += "\n  ... and " + std::to_string(d.total() - d.changes.size()) + " more (use LIMIT n)";
        }
        return message(text);
    }

    ResultSet operator()(const Check&) {
        const Database::CheckReport report = db_.check();
        std::string text = plural(report.commits, "commit") + ", " + std::to_string(report.branches) +
                           (report.branches == 1 ? " branch, " : " branches, ") +
                           plural(report.tablesChecked, "table version") + "; " +
                           std::to_string(report.reachablePages) + " of " + std::to_string(report.filePages) +
                           " pages reachable";
        if (report.ok()) return message("OK: " + text);
        std::string problems;
        for (const std::string& p : report.problems) problems += "\n  " + p;
        throw Error(ErrorCode::Corruption, "integrity check FAILED (" + text + ")" + problems);
    }

    ResultSet operator()(const Merge& s) {
        const MergeResult m = db_.merge(s.branch);
        switch (m.status) {
            case MergeStatus::AlreadyUpToDate:
                return message("Already up to date: '" + s.branch + "' has nothing new");
            case MergeStatus::FastForward:
                return message("Fast-forward: " + db_.currentBranch() + " moved to " + formatCommitId(*m.commit));
            case MergeStatus::Merged:
                return message("Merged '" + s.branch + "' into " + db_.currentBranch() + " as " +
                               formatCommitId(*m.commit) + " (base " + formatCommitId(m.base) + ", " +
                               plural(m.rowsTakenFromTheirs, "row") + " taken from '" + s.branch + "')");
            case MergeStatus::Conflicts:
                break;
        }
        ResultSet r = conflicts();
        r.message = "Merge of '" + s.branch + "' stopped: " + plural(m.conflicts, "conflict") + " (base " +
                    formatCommitId(m.base) + ", " + plural(m.rowsTakenFromTheirs, "row") +
                    " merged cleanly).\nResolve with RESOLVE <table> (<key>) USING OURS | THEIRS | DELETE | VALUES (...), "
                    "then MERGE COMMIT; or MERGE ABORT.";
        return r;
    }

    ResultSet operator()(const ListConflicts&) {
        ResultSet r = conflicts();
        const MergeState& state = db_.mergeState();
        r.message = plural(state.conflicts.size(), "conflict") + ", " + std::to_string(state.unresolvedCount()) + " unresolved";
        return r;
    }

    ResultSet operator()(const Resolve& s) {
        if (s.all) {
            const size_t n = db_.resolveAll(s.resolution.kind);
            return message(plural(n, "conflict") + " resolved, " + std::to_string(db_.mergeState().unresolvedCount()) + " left");
        }
        db_.resolveConflict(s.table, s.key, s.resolution);
        return message("Resolved " + s.table + " " + tuple(s.key) + " using " + conflictLabel(s.resolution) + "; " +
                       std::to_string(db_.mergeState().unresolvedCount()) + " left");
    }

    ResultSet operator()(const MergeCommit& s) {
        const std::string branch = db_.mergeState().theirsBranch;
        const CommitId id = db_.commitMerge(s.message.value_or(""));
        return message("Merged '" + branch + "' into " + db_.currentBranch() + " as " + formatCommitId(id));
    }

    ResultSet operator()(const MergeAbort&) {
        db_.abortMerge();
        return message("Merge aborted");
    }

    ResultSet operator()(const Import& s) {
        const ImportStats st = importCsv(db_, s.path, s.table, s.mode);
        std::string text = "Imported " + plural(st.rowsRead, "row") + " into '" + s.table + "': " +
                           std::to_string(st.inserted) + " inserted, " + std::to_string(st.updated) + " updated, " +
                           std::to_string(st.unchanged) + " unchanged";
        if (s.mode == ImportMode::Replace) text += ", " + std::to_string(st.deleted) + " deleted";
        return message(text);
    }

    ResultSet operator()(const Export& s) {
        const Snapshot snapshot = s.asOf ? db_.snapshotAt(db_.resolve(*s.asOf)) : db_.working();
        const uint64_t rows = exportCsv(db_, snapshot, s.table, s.path);
        return message("Exported " + plural(rows, "row") + " to '" + s.path + "'");
    }

private:
    static ResultSet message(std::string text) {
        ResultSet r;
        r.message = std::move(text);
        return r;
    }

    ResultSet conflicts() {
        const MergeState& state = db_.mergeState();
        ResultSet r;
        r.columns = {"table", "key", "kind", "base", "ours", "theirs", "resolution"};
        for (const Conflict& c : state.conflicts) {
            const TableSchema schema = db_.getTable(db_.working(), c.table).schema;
            auto it = state.resolutions.find({c.table, c.key});
            r.rows.push_back({c.table, tuple(decodeKey(schema, c.key)), conflictKindName(c.kind),
                              rowOrAbsent(c.base), rowOrAbsent(c.ours), rowOrAbsent(c.theirs),
                              it == state.resolutions.end() ? "-" : conflictLabel(it->second)});
        }
        return r;
    }

    Database& db_;
};

} // namespace

ResultSet Executor::execute(const Statement& statement) { return std::visit(Runner(db_), statement); }

ResultSet Executor::execute(std::string_view sql) { return execute(parseStatement(sql)); }

} // namespace branchdb::sql
