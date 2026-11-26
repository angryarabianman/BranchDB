#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "sql/ast.h"
#include "version/database.h"

namespace branchdb::sql {

// What a statement returns to the CLI: an optional table plus a one-line message
// ("3 rows inserted", "Committed c5 on main", ...).
struct ResultSet {
    std::vector<std::string> columns;
    std::vector<std::vector<std::string>> rows; // already formatted for display
    std::string message;
};

// Renders the table part of a result as an aligned text grid.
std::string formatTable(const ResultSet& result);

// Binds statements to the Database facade.
//
// Responsibilities:
//   * name and type resolution against the schema of the target snapshot;
//   * access path: a WHERE that pins a primary-key prefix (equality, plus a range on the
//     next key column) becomes a key-range scan; the full condition is re-checked per row;
//   * statement atomicity: INSERT / UPDATE / DELETE first collect and validate everything
//     they are going to write and only then write, so a failing statement changes nothing
//     and a scan never observes its own writes; IMPORT uses a savepoint instead;
//   * presentation of results as text.
class Executor {
public:
    explicit Executor(Database& db) : db_(db) {}

    ResultSet execute(const Statement& statement);
    // Convenience: parse + execute one statement.
    ResultSet execute(std::string_view sql);

private:
    Database& db_;
};

} // namespace branchdb::sql
