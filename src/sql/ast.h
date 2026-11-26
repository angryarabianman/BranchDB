#pragma once

#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "types/schema.h"
#include "types/value.h"
#include "version/merge.h"

// Syntax tree of the command language (DESIGN.md 5). Names are kept as written; they are
// resolved against the schema by the executor.

namespace branchdb::sql {

enum class CompareOp { Eq, Ne, Lt, Le, Gt, Ge };

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

// WHERE condition.
struct Expr {
    enum class Kind { Compare, IsNull, And, Or, Not };
    Kind kind = Kind::Compare;

    // Compare: column <op> literal.   IsNull: column IS [NOT] NULL.
    std::string column;
    CompareOp op = CompareOp::Eq;
    Value literal;
    bool negated = false; // IS NOT NULL

    // And / Or use both; Not uses lhs.
    ExprPtr lhs, rhs;
};

// ---- SQL ----

struct CreateTable {
    TableSchema schema; // validated by the parser
};

struct Insert {
    std::string table;
    std::vector<std::string> columns; // empty = all columns in schema order
    std::vector<Row> rows;
};

struct Select {
    std::string table;
    std::vector<std::string> columns; // empty = *
    bool count = false;               // SELECT COUNT(*)
    std::optional<std::string> asOf;  // ref; nullopt = working state
    ExprPtr where;                    // may be null
    std::optional<uint64_t> limit;
};

struct Update {
    std::string table;
    std::vector<std::pair<std::string, Value>> assignments;
    ExprPtr where;
};

struct Delete {
    std::string table;
    ExprPtr where;
};

// ---- Versioning ----

struct ListTables {};
struct Describe {
    std::string table;
};

struct CommitStmt {
    std::string message;
};
struct Rollback {};
struct StatusStmt {};
struct CreateBranch {
    std::string name;
    std::optional<std::string> at; // ref
};
struct ListBranches {};
struct Checkout {
    std::string branch;
};
struct Log {
    std::optional<std::string> from; // ref; nullopt = HEAD
    std::optional<uint64_t> limit;
};
struct Diff {
    // 0 refs: HEAD vs working; 1 ref: ref vs working; 2 refs: first vs second.
    std::vector<std::string> refs;
    std::optional<std::string> table;
    std::optional<uint64_t> limit; // rows shown per table
};
struct Check {};

// ---- Merge ----

struct Merge {
    std::string branch;
};
struct ListConflicts {};
struct Resolve {
    bool all = false;       // RESOLVE ALL USING OURS|THEIRS
    std::string table;
    std::vector<Value> key; // in primary-key order
    Resolution resolution;
};
struct MergeCommit {
    std::optional<std::string> message;
};
struct MergeAbort {};

// ---- Import / export ----

enum class ImportMode { Insert, Upsert, Replace };

struct Import {
    std::string path;
    std::string table;
    ImportMode mode = ImportMode::Insert;
};
struct Export {
    std::string table;
    std::optional<std::string> asOf;
    std::string path;
};

using Statement =
    std::variant<CreateTable, Insert, Select, Update, Delete, ListTables, Describe, CommitStmt, Rollback, StatusStmt,
                 CreateBranch, ListBranches, Checkout, Log, Diff, Check, Merge, ListConflicts,
                 Resolve, MergeCommit, MergeAbort, Import, Export>;

} // namespace branchdb::sql
