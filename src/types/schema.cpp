#include "types/schema.h"

#include <algorithm>
#include <set>

#include "common/bytes.h"
#include "common/error.h"

namespace branchdb {

std::optional<uint32_t> TableSchema::findColumn(std::string_view columnName) const {
    for (uint32_t i = 0; i < columns.size(); ++i)
        if (columns[i].name == columnName) return i;
    return std::nullopt;
}

bool TableSchema::isKeyColumn(uint32_t index) const {
    return std::find(primaryKey.begin(), primaryKey.end(), index) != primaryKey.end();
}

void TableSchema::validate() const {
    if (name.empty()) throw Error(ErrorCode::InvalidArgument, "table name is empty");
    if (columns.empty()) throw Error(ErrorCode::InvalidArgument, "table has no columns");
    std::set<std::string> names;
    for (const Column& c : columns)
        if (c.name.empty() || !names.insert(c.name).second)
            throw Error(ErrorCode::InvalidArgument, "duplicate or empty column name '" + c.name + "'");
    if (primaryKey.empty())
        throw Error(ErrorCode::InvalidArgument, "table '" + name + "' must have a primary key");
    std::set<uint32_t> keyCols;
    for (uint32_t idx : primaryKey) {
        if (idx >= columns.size() || !keyCols.insert(idx).second)
            throw Error(ErrorCode::InvalidArgument, "invalid primary key definition");
        if (!columns[idx].notNull)
            throw Error(ErrorCode::InvalidArgument, "primary key column must be NOT NULL");
    }
}

void TableSchema::validateRow(const Row& row) const {
    if (row.size() != columns.size())
        throw Error(ErrorCode::Constraint, "table '" + name + "' expects " +
                                               std::to_string(columns.size()) + " values, got " +
                                               std::to_string(row.size()));
    for (size_t i = 0; i < row.size(); ++i) {
        const Column& c = columns[i];
        if (row[i].isNull()) {
            if (c.notNull)
                throw Error(ErrorCode::Constraint, "column '" + c.name + "' cannot be NULL");
        } else if (!row[i].hasType(c.type)) {
            throw Error(ErrorCode::Constraint, "column '" + c.name + "' expects " +
                                                   typeName(c.type) + ", got '" +
                                                   row[i].toString() + "'");
        }
    }
}

std::string TableSchema::encode() const {
    std::string out;
    ByteWriter w(out);
    w.str(name);
    w.u32(static_cast<uint32_t>(columns.size()));
    for (const Column& c : columns) {
        w.str(c.name);
        w.u8(static_cast<uint8_t>(c.type));
        w.u8(c.notNull ? 1 : 0);
    }
    w.u32(static_cast<uint32_t>(primaryKey.size()));
    for (uint32_t idx : primaryKey) w.u32(idx);
    return out;
}

TableSchema TableSchema::decode(std::string_view bytes) {
    ByteReader r(bytes);
    TableSchema s;
    s.name = r.str();
    uint32_t n = r.u32();
    for (uint32_t i = 0; i < n; ++i) {
        Column c;
        c.name = r.str();
        uint8_t t = r.u8();
        if (t < 1 || t > 3) throw Error(ErrorCode::Corruption, "unknown column type in schema");
        c.type = static_cast<Type>(t);
        c.notNull = r.u8() != 0;
        s.columns.push_back(std::move(c));
    }
    uint32_t k = r.u32();
    for (uint32_t i = 0; i < k; ++i) s.primaryKey.push_back(r.u32());
    if (!r.atEnd()) throw Error(ErrorCode::Corruption, "trailing bytes in schema");
    try {
        s.validate();
    } catch (const Error& e) {
        throw Error(ErrorCode::Corruption, std::string("stored schema is invalid: ") + e.what());
    }
    return s;
}

} // namespace branchdb
