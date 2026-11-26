#pragma once

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace branchdb {

enum class Type : uint8_t { Integer = 1, Text = 2, Boolean = 3 };

const char* typeName(Type t);

// A single SQL value; default-constructed Value is NULL.
class Value {
public:
    Value() = default;
    static Value null() { return Value(); }
    static Value integer(int64_t v) { return Value(Storage(v)); }
    static Value text(std::string v) { return Value(Storage(std::move(v))); }
    static Value boolean(bool v) { return Value(Storage(v)); }

    bool isNull() const { return std::holds_alternative<std::monostate>(v_); }
    bool isInteger() const { return std::holds_alternative<int64_t>(v_); }
    bool isText() const { return std::holds_alternative<std::string>(v_); }
    bool isBoolean() const { return std::holds_alternative<bool>(v_); }
    bool hasType(Type t) const;

    int64_t asInteger() const { return std::get<int64_t>(v_); }
    const std::string& asText() const { return std::get<std::string>(v_); }
    bool asBoolean() const { return std::get<bool>(v_); }

    // Display form: NULL, 42, text as-is, true/false.
    std::string toString() const;

    // Exact equality; NULL == NULL here (row comparison for diff/merge, not SQL semantics).
    bool operator==(const Value& other) const { return v_ == other.v_; }
    bool operator!=(const Value& other) const { return !(*this == other); }

    // Three-way comparison of two non-NULL values of the same type. Returns <0, 0, >0.
    static int compare(const Value& a, const Value& b);

private:
    using Storage = std::variant<std::monostate, int64_t, std::string, bool>;
    explicit Value(Storage v) : v_(std::move(v)) {}
    Storage v_;
};

using Row = std::vector<Value>;

} // namespace branchdb
