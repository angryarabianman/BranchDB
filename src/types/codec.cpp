#include "types/codec.h"

#include "common/bytes.h"
#include "common/error.h"

namespace branchdb {

namespace {

void appendKeyPart(std::string& out, const Column& col, const Value& v) {
    if (v.isNull() || !v.hasType(col.type))
        throw Error(ErrorCode::Constraint,
                    "primary key column '" + col.name + "' expects non-NULL " + typeName(col.type));
    switch (col.type) {
        case Type::Integer: {
            // Flip the sign bit so that negative numbers sort first, then big-endian.
            uint64_t u = static_cast<uint64_t>(v.asInteger()) ^ (1ull << 63);
            for (int shift = 56; shift >= 0; shift -= 8)
                out.push_back(static_cast<char>((u >> shift) & 0xFF));
            break;
        }
        case Type::Boolean:
            out.push_back(v.asBoolean() ? 1 : 0);
            break;
        case Type::Text:
            // 0x00 is escaped as 00 FF; 00 00 terminates. Keeps prefix ordering correct.
            for (char c : v.asText()) {
                out.push_back(c);
                if (c == '\0') out.push_back(static_cast<char>(0xFF));
            }
            out.push_back('\0');
            out.push_back('\0');
            break;
    }
}

[[noreturn]] void badKey() { throw Error(ErrorCode::Corruption, "malformed key"); }

} // namespace

std::string encodeKeyValues(const TableSchema& schema, const std::vector<Value>& keyValues) {
    if (keyValues.size() > schema.primaryKey.size())
        throw Error(ErrorCode::InvalidArgument, "too many primary key values");
    std::string out;
    for (size_t i = 0; i < keyValues.size(); ++i)
        appendKeyPart(out, schema.columns[schema.primaryKey[i]], keyValues[i]);
    return out;
}

std::string encodeKey(const TableSchema& schema, const Row& row) {
    std::string out;
    for (uint32_t idx : schema.primaryKey) appendKeyPart(out, schema.columns[idx], row.at(idx));
    return out;
}

std::vector<Value> decodeKey(const TableSchema& schema, std::string_view key) {
    std::vector<Value> out;
    size_t pos = 0;
    for (uint32_t idx : schema.primaryKey) {
        switch (schema.columns[idx].type) {
            case Type::Integer: {
                if (key.size() - pos < 8) badKey();
                uint64_t u = 0;
                for (int i = 0; i < 8; ++i) u = (u << 8) | static_cast<unsigned char>(key[pos++]);
                out.push_back(Value::integer(static_cast<int64_t>(u ^ (1ull << 63))));
                break;
            }
            case Type::Boolean:
                if (pos >= key.size()) badKey();
                out.push_back(Value::boolean(key[pos++] != 0));
                break;
            case Type::Text: {
                std::string s;
                for (;;) {
                    if (pos >= key.size()) badKey();
                    char c = key[pos++];
                    if (c != '\0') {
                        s.push_back(c);
                        continue;
                    }
                    if (pos >= key.size()) badKey();
                    unsigned char next = static_cast<unsigned char>(key[pos++]);
                    if (next == 0x00) break;
                    if (next != 0xFF) badKey();
                    s.push_back('\0');
                }
                out.push_back(Value::text(std::move(s)));
                break;
            }
        }
    }
    if (pos != key.size()) badKey();
    return out;
}

std::string encodeRow(const TableSchema& schema, const Row& row) {
    const size_t n = schema.columns.size();
    std::string out((n + 7) / 8, '\0'); // NULL bitmap
    for (size_t i = 0; i < n; ++i)
        if (row.at(i).isNull()) out[i / 8] = static_cast<char>(out[i / 8] | (1 << (i % 8)));
    ByteWriter w(out);
    for (size_t i = 0; i < n; ++i) {
        const Value& v = row[i];
        if (v.isNull()) continue;
        switch (schema.columns[i].type) {
            case Type::Integer: w.i64(v.asInteger()); break;
            case Type::Boolean: w.u8(v.asBoolean() ? 1 : 0); break;
            case Type::Text: w.str(v.asText()); break;
        }
    }
    return out;
}

Row decodeRow(const TableSchema& schema, std::string_view bytes) {
    const size_t n = schema.columns.size();
    ByteReader r(bytes);
    std::string_view bitmap = r.take((n + 7) / 8);
    Row row;
    row.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        if (bitmap[i / 8] & (1 << (i % 8))) {
            row.push_back(Value::null());
            continue;
        }
        switch (schema.columns[i].type) {
            case Type::Integer: row.push_back(Value::integer(r.i64())); break;
            case Type::Boolean: row.push_back(Value::boolean(r.u8() != 0)); break;
            case Type::Text: row.push_back(Value::text(r.str())); break;
        }
    }
    if (!r.atEnd()) throw Error(ErrorCode::Corruption, "trailing bytes in row");
    return row;
}

EncodedRow encodeRecord(const TableSchema& schema, const Row& row) {
    schema.validateRow(row);
    EncodedRow rec{encodeKey(schema, row), encodeRow(schema, row)};
    if (rec.key.size() > kMaxKeySize)
        throw Error(ErrorCode::Constraint, "primary key is too long (limit " +
                                               std::to_string(kMaxKeySize) + " bytes)");
    if (rec.key.size() + rec.value.size() > kMaxRecordSize)
        throw Error(ErrorCode::Constraint,
                    "row is too large (limit " + std::to_string(kMaxRecordSize) + " bytes)");
    return rec;
}

} // namespace branchdb
