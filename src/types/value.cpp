#include "types/value.h"

#include "common/error.h"

namespace branchdb {

const char* typeName(Type t) {
    switch (t) {
        case Type::Integer: return "INTEGER";
        case Type::Text: return "TEXT";
        case Type::Boolean: return "BOOLEAN";
    }
    return "?";
}

bool Value::hasType(Type t) const {
    switch (t) {
        case Type::Integer: return isInteger();
        case Type::Text: return isText();
        case Type::Boolean: return isBoolean();
    }
    return false;
}

std::string Value::toString() const {
    if (isNull()) return "NULL";
    if (isInteger()) return std::to_string(asInteger());
    if (isBoolean()) return asBoolean() ? "true" : "false";
    return asText();
}

int Value::compare(const Value& a, const Value& b) {
    if (a.isNull() || b.isNull() || a.v_.index() != b.v_.index())
        throw Error(ErrorCode::InvalidArgument, "cannot compare values of different types");
    if (a.isInteger()) return a.asInteger() < b.asInteger() ? -1 : a.asInteger() > b.asInteger();
    if (a.isBoolean()) return static_cast<int>(a.asBoolean()) - static_cast<int>(b.asBoolean());
    int c = a.asText().compare(b.asText());
    return c < 0 ? -1 : c > 0;
}

} // namespace branchdb
