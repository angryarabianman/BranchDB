#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "types/value.h"

namespace branchdb {

struct Column {
    std::string name;
    Type type = Type::Integer;
    bool notNull = false; // always true for primary key columns

    bool operator==(const Column&) const = default;
};

struct TableSchema {
    std::string name;
    std::vector<Column> columns;
    std::vector<uint32_t> primaryKey; // column indexes, in key order; never empty

    bool operator==(const TableSchema&) const = default;

    std::optional<uint32_t> findColumn(std::string_view columnName) const;
    bool isKeyColumn(uint32_t index) const;

    // Checks the schema itself: unique column names, PK present and valid, PK columns NOT NULL.
    void validate() const;
    // Checks a row against the schema: arity, types, NOT NULL. Throws Constraint.
    void validateRow(const Row& row) const;

    std::string encode() const;
    static TableSchema decode(std::string_view bytes);
};

} // namespace branchdb
