#pragma once

#include <stdexcept>
#include <string>

namespace branchdb {

enum class ErrorCode {
    IO,              // OS-level failure
    Corruption,      // checksum mismatch, malformed page or record
    InvalidArgument, // bad value, unknown table/column/ref
    NotFound,
    AlreadyExists,
    Constraint,      // PK duplicate, NOT NULL, type mismatch, row too large
    Syntax,          // SQL parse error
    State,           // command not allowed now (dirty working set, merge in progress, ...)
    NotImplemented,
};

class Error : public std::runtime_error {
public:
    Error(ErrorCode code, const std::string& message)
        : std::runtime_error(message), code_(code) {}
    ErrorCode code() const noexcept { return code_; }

private:
    ErrorCode code_;
};

[[noreturn]] inline void notImplemented(const char* what) {
    throw Error(ErrorCode::NotImplemented, std::string(what) + ": not implemented yet");
}

} // namespace branchdb
