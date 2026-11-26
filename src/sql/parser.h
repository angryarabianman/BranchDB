#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "sql/ast.h"

namespace branchdb::sql {

// ---- Lexer ----
//
// Keywords are case-insensitive; identifiers keep their case. Strings are single-quoted,
// '' is an escaped quote. `--` starts a comment that runs to the end of the line.

enum class TokenKind {
    Identifier, // also keywords; the parser matches them case-insensitively
    Integer,
    String,
    Symbol, // ( ) , ; * = != <> < <= > >= ~ .
    End,
};

struct Token {
    TokenKind kind = TokenKind::End;
    std::string text; // identifier/symbol text, string contents, integer digits (with sign)
    size_t offset = 0; // position in the source, for error messages
};

std::vector<Token> tokenize(std::string_view source);

// ---- Parser ----
//
// Hand-written recursive descent. Syntax errors throw Error(Syntax) with the position.

// Parses exactly one statement; the trailing ';' is optional.
Statement parseStatement(std::string_view source);

// Splits a script into statement texts on ';' outside string literals and comments.
// Text after the last ';' is returned in `rest` (an incomplete statement for the REPL).
std::vector<std::string> splitStatements(std::string_view script, std::string* rest = nullptr);

} // namespace branchdb::sql
