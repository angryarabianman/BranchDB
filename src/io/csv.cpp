#include "io/csv.h"

#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fstream>
#include <istream>
#include <unordered_set>

#include "common/error.h"
#include "types/codec.h"

namespace branchdb {

namespace {

constexpr int kEof = std::char_traits<char>::eof();

[[noreturn]] void importError(uint64_t line, const std::string& what) {
    throw Error(ErrorCode::InvalidArgument, "line " + std::to_string(line) + ": " + what);
}

bool equalsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != b[i]) return false;
    return true;
}

Value convert(const CsvField& field, const Column& column, uint64_t line) {
    if (!field.quoted && field.text.empty()) return Value::null();
    switch (column.type) {
        case Type::Text:
            return Value::text(field.text);
        case Type::Integer: {
            int64_t value = 0;
            const char* begin = field.text.data();
            const char* end = begin + field.text.size();
            auto [parsed, ec] = std::from_chars(begin, end, value);
            if (ec != std::errc() || parsed != end)
                importError(line, "column '" + column.name + "': '" + field.text + "' is not an INTEGER");
            return Value::integer(value);
        }
        case Type::Boolean:
            if (equalsIgnoreCase(field.text, "true") || field.text == "1") return Value::boolean(true);
            if (equalsIgnoreCase(field.text, "false") || field.text == "0") return Value::boolean(false);
            importError(line, "column '" + column.name + "': '" + field.text + "' is not a BOOLEAN (true/false)");
    }
    return Value::null();
}

} // namespace

bool CsvReader::next(std::vector<CsvField>& record) {
    record.clear();
    std::streambuf* buf = in_.rdbuf();
    int c = buf->sbumpc();
    if (c == kEof) return false;
    line_ = nextLine_;

    CsvField field;
    for (;;) {
        if (c == '"' && field.text.empty() && !field.quoted) {
            field.quoted = true;
            for (;;) {
                c = buf->sbumpc();
                if (c == kEof) importError(line_, "unterminated quoted field");
                if (c == '"') {
                    if (buf->sgetc() == '"') { // "" is a quote
                        buf->sbumpc();
                        field.text.push_back('"');
                        continue;
                    }
                    break;
                }
                if (c == '\n') ++nextLine_;
                field.text.push_back(static_cast<char>(c));
            }
            c = buf->sbumpc();
            if (c != ',' && c != '\n' && c != '\r' && c != kEof)
                importError(line_, "unexpected character after a closing quote");
            continue;
        }
        if (c == ',') {
            record.push_back(std::move(field));
            field = CsvField();
            c = buf->sbumpc();
            if (c == kEof) { // the line ended with a comma: one more empty field
                record.push_back(CsvField());
                return true;
            }
            continue;
        }
        if (c == '\r') { // CRLF line ends
            c = buf->sbumpc();
            if (c != '\n' && c != kEof) importError(line_, "stray carriage return");
            continue;
        }
        if (c == '\n' || c == kEof) {
            if (c == '\n') ++nextLine_;
            record.push_back(std::move(field));
            return true;
        }
        if (field.quoted) importError(line_, "unexpected character after a closing quote");
        field.text.push_back(static_cast<char>(c));
        c = buf->sbumpc();
    }
}

std::string formatCsvRecord(const std::vector<std::optional<std::string>>& fields) {
    std::string out;
    for (size_t i = 0; i < fields.size(); ++i) {
        if (i) out.push_back(',');
        if (!fields[i]) continue; // NULL: empty, unquoted
        const std::string& text = *fields[i];
        const bool quote = text.empty() || text.find_first_of(",\"\r\n") != std::string::npos ||
                           text.front() == ' ' || text.back() == ' ';
        if (!quote) {
            out += text;
            continue;
        }
        out.push_back('"');
        for (char c : text) {
            if (c == '"') out.push_back('"');
            out.push_back(c);
        }
        out.push_back('"');
    }
    out.push_back('\n');
    return out;
}

ImportStats importCsv(Database& db, const std::string& path, const std::string& table,
                      sql::ImportMode mode) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw Error(ErrorCode::IO, "cannot open '" + path + "': " + std::strerror(errno));
    const TableSchema schema = db.getTable(db.working(), table).schema;

    CsvReader reader(in);
    std::vector<CsvField> record;
    if (!reader.next(record)) throw Error(ErrorCode::InvalidArgument, "'" + path + "' is empty: a header line is required");

    // Header: which table column each CSV field feeds.
    std::vector<uint32_t> target;
    std::vector<bool> present(schema.columns.size(), false);
    for (const CsvField& name : record) {
        std::optional<uint32_t> index = schema.findColumn(name.text);
        if (!index) importError(reader.line(), "table '" + table + "' has no column '" + name.text + "'");
        if (present[*index]) importError(reader.line(), "column '" + name.text + "' is listed twice");
        present[*index] = true;
        target.push_back(*index);
    }
    for (uint32_t pk : schema.primaryKey)
        if (!present[pk])
            importError(reader.line(), "primary key column '" + schema.columns[pk].name + "' is missing");

    ImportStats stats;
    std::unordered_set<std::string> seen; // REPLACE: keys present in the file

    db.beginStatement();
    try {
        Row row;
        while (reader.next(record)) {
            if (record.size() == 1 && !record[0].quoted && record[0].text.empty()) continue; // blank line
            if (record.size() != target.size())
                importError(reader.line(), "expected " + std::to_string(target.size()) + " fields, got " +
                                               std::to_string(record.size()));
            row.assign(schema.columns.size(), Value::null());
            for (size_t i = 0; i < record.size(); ++i)
                row[target[i]] = convert(record[i], schema.columns[target[i]], reader.line());
            ++stats.rowsRead;

            PutResult result;
            try {
                if (mode == sql::ImportMode::Replace && !seen.insert(encodeKey(schema, row)).second)
                    throw Error(ErrorCode::Constraint, "the primary key occurs more than once in the file");
                result = db.writeRow(table, row,
                                     mode == sql::ImportMode::Insert ? WriteMode::Insert : WriteMode::Upsert);
            } catch (const Error& e) {
                if (e.code() == ErrorCode::Constraint) importError(reader.line(), e.what());
                throw;
            }
            switch (result) {
                case PutResult::Inserted: ++stats.inserted; break;
                case PutResult::Replaced: ++stats.updated; break;
                default: ++stats.unchanged; break;
            }
        }

        if (mode == sql::ImportMode::Replace) {
            // Whatever the file did not mention goes away.
            std::vector<std::string> obsolete;
            Snapshot now = db.working();
            db.scanRaw(now, db.getTable(now, table), {}, [&](std::string_view key, std::string_view) {
                if (!seen.count(std::string(key))) obsolete.emplace_back(key);
                return true;
            });
            for (const std::string& key : obsolete) db.deleteRowByEncodedKey(table, key);
            stats.deleted = obsolete.size();
        }
        db.endStatement();
    } catch (...) {
        db.abortStatement();
        throw;
    }
    return stats;
}

uint64_t exportCsv(Database& db, Snapshot snapshot, const std::string& table, const std::string& path) {
    const TableSchema schema = db.getTable(snapshot, table).schema;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw Error(ErrorCode::IO, "cannot write '" + path + "': " + std::strerror(errno));

    std::vector<std::optional<std::string>> fields;
    for (const Column& c : schema.columns) fields.emplace_back(c.name);
    out << formatCsvRecord(fields);

    uint64_t rows = 0;
    db.scan(snapshot, table, {}, [&](const Row& row) {
        for (size_t i = 0; i < row.size(); ++i) {
            if (row[i].isNull()) fields[i].reset();
            else fields[i] = row[i].toString();
        }
        out << formatCsvRecord(fields);
        ++rows;
        return true;
    });
    out.flush();
    if (!out) throw Error(ErrorCode::IO, "write to '" + path + "' failed");
    return rows;
}

} // namespace branchdb
