#pragma once

#include <cstdint>
#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

#include "sql/ast.h"
#include "version/database.h"

namespace branchdb {

// CSV dialect (DESIGN.md 5.5): RFC 4180, comma-separated, first line is a header with
// column names. An unquoted empty field is NULL; "" is an empty string. Booleans are
// true/false. Quoted fields may contain commas, quotes ("" escape) and line breaks.

// One field as read from the file. `quoted` distinguishes NULL from the empty string.
struct CsvField {
    std::string text;
    bool quoted = false;
};

class CsvReader {
public:
    explicit CsvReader(std::istream& in) : in_(in) {}
    // Reads the next record; returns false at end of input. Throws InvalidArgument on
    // malformed quoting, with the line number.
    bool next(std::vector<CsvField>& record);
    uint64_t line() const { return line_; }

private:
    std::istream& in_;
    uint64_t line_ = 0;     // line where the last returned record started
    uint64_t nextLine_ = 1; // line of the next unread character
};

// Formats one record, quoting where needed. nullopt = NULL (empty unquoted field);
// an empty string is written as "".
std::string formatCsvRecord(const std::vector<std::optional<std::string>>& fields);

struct ImportStats {
    uint64_t rowsRead = 0;
    uint64_t inserted = 0;
    uint64_t updated = 0;   // rows whose content actually changed
    uint64_t unchanged = 0;
    uint64_t deleted = 0;   // REPLACE mode only
};

// Imports a CSV file into the working state as one statement: any bad row aborts the whole
// import and leaves the working state exactly as it was. The header may list columns in any
// order; missing columns become NULL.
//   INSERT  — every key must be new;
//   UPSERT  — insert or replace; for a key repeated in the file the last row wins;
//   REPLACE — afterwards the table equals the file: rows absent from the file are deleted;
//             a key repeated in the file is an error.
// Rows equal to what is already stored are not rewritten, so their pages stay shared with
// the previous version.
ImportStats importCsv(Database& db, const std::string& path, const std::string& table,
                      sql::ImportMode mode);

// Exports a table of a snapshot in primary-key order. Returns the number of rows.
uint64_t exportCsv(Database& db, Snapshot snapshot, const std::string& table,
                   const std::string& path);

} // namespace branchdb
