#include "sql/parser.h"

#include <cctype>
#include <charconv>
#include <set>

#include "common/error.h"

namespace branchdb::sql {

namespace {

[[noreturn]] void syntaxError(const std::string& message, size_t offset) {
    throw Error(ErrorCode::Syntax, "syntax error at position " + std::to_string(offset + 1) + ": " + message);
}

bool isIdentStart(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; }
bool isIdentPart(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

std::string upper(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

} // namespace

// ---------------------------------------------------------------- lexer

std::vector<Token> tokenize(std::string_view src) {
    std::vector<Token> out;
    size_t i = 0;
    while (i < src.size()) {
        const char c = src[i];
        if (std::isspace(static_cast<unsigned char>(c))) {
            ++i;
            continue;
        }
        if (c == '-' && i + 1 < src.size() && src[i + 1] == '-') { // comment
            while (i < src.size() && src[i] != '\n') ++i;
            continue;
        }
        const size_t start = i;
        if (isIdentStart(c)) {
            while (i < src.size() && isIdentPart(src[i])) ++i;
            out.push_back({TokenKind::Identifier, std::string(src.substr(start, i - start)), start});
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c))) {
            while (i < src.size() && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
            if (i < src.size() && isIdentPart(src[i])) syntaxError("malformed number", start);
            out.push_back({TokenKind::Integer, std::string(src.substr(start, i - start)), start});
            continue;
        }
        if (c == '\'') {
            std::string text;
            ++i;
            for (;;) {
                if (i >= src.size()) syntaxError("unterminated string", start);
                if (src[i] == '\'') {
                    if (i + 1 < src.size() && src[i + 1] == '\'') { // '' is a quote
                        text.push_back('\'');
                        i += 2;
                        continue;
                    }
                    ++i;
                    break;
                }
                text.push_back(src[i++]);
            }
            out.push_back({TokenKind::String, std::move(text), start});
            continue;
        }
        // Two-character symbols first.
        if (i + 1 < src.size()) {
            const std::string_view two = src.substr(i, 2);
            if (two == "<=" || two == ">=" || two == "!=" || two == "<>") {
                out.push_back({TokenKind::Symbol, std::string(two), start});
                i += 2;
                continue;
            }
        }
        if (std::string_view("(),;*=<>~-.").find(c) != std::string_view::npos) {
            out.push_back({TokenKind::Symbol, std::string(1, c), start});
            ++i;
            continue;
        }
        syntaxError(std::string("unexpected character '") + c + "'", start);
    }
    out.push_back({TokenKind::End, "", src.size()});
    return out;
}

// ---------------------------------------------------------------- parser

namespace {

class Parser {
public:
    explicit Parser(std::string_view source) : tokens_(tokenize(source)) {}

    Statement statement() {
        Statement s = parseStatement();
        acceptSymbol(";");
        if (peek().kind != TokenKind::End) fail("unexpected '" + peek().text + "'");
        return s;
    }

private:
    // ---- token helpers

    const Token& peek(size_t ahead = 0) const {
        return tokens_[std::min(pos_ + ahead, tokens_.size() - 1)];
    }
    [[noreturn]] void fail(const std::string& message) const { syntaxError(message, peek().offset); }

    bool isKeyword(std::string_view kw, size_t ahead = 0) const {
        const Token& t = peek(ahead);
        return t.kind == TokenKind::Identifier && upper(t.text) == kw;
    }
    bool acceptKeyword(std::string_view kw) {
        if (!isKeyword(kw)) return false;
        ++pos_;
        return true;
    }
    void expectKeyword(std::string_view kw) {
        if (!acceptKeyword(kw)) fail("expected " + std::string(kw));
    }
    bool isSymbol(std::string_view sym) const {
        return peek().kind == TokenKind::Symbol && peek().text == sym;
    }
    bool acceptSymbol(std::string_view sym) {
        if (!isSymbol(sym)) return false;
        ++pos_;
        return true;
    }
    void expectSymbol(std::string_view sym) {
        if (!acceptSymbol(sym)) fail("expected '" + std::string(sym) + "'");
    }
    std::string identifier(const char* what) {
        if (peek().kind != TokenKind::Identifier) fail(std::string("expected ") + what);
        return tokens_[pos_++].text;
    }
    std::string stringLiteral(const char* what) {
        if (peek().kind != TokenKind::String) fail(std::string("expected ") + what + " in single quotes");
        return tokens_[pos_++].text;
    }
    uint64_t unsignedInteger(const char* what) {
        if (peek().kind != TokenKind::Integer) fail(std::string("expected ") + what);
        const std::string& text = peek().text;
        uint64_t value = 0;
        auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (ec != std::errc() || end != text.data() + text.size()) fail("number is out of range");
        ++pos_;
        return value;
    }

    Value literal() {
        if (peek().kind == TokenKind::String) return Value::text(tokens_[pos_++].text);
        if (acceptKeyword("NULL")) return Value::null();
        if (acceptKeyword("TRUE")) return Value::boolean(true);
        if (acceptKeyword("FALSE")) return Value::boolean(false);
        const bool negative = acceptSymbol("-");
        if (peek().kind == TokenKind::Integer) {
            const std::string text = (negative ? "-" : "") + peek().text;
            int64_t value = 0;
            auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (ec != std::errc() || end != text.data() + text.size()) fail("integer is out of range");
            ++pos_;
            return Value::integer(value);
        }
        fail("expected a value (number, 'text', TRUE, FALSE or NULL)");
    }

    std::vector<Value> literalList() { // ( v, v, ... )
        expectSymbol("(");
        std::vector<Value> values;
        do values.push_back(literal());
        while (acceptSymbol(","));
        expectSymbol(")");
        return values;
    }

    // <name> [~[N]]...  — branch, HEAD or commit id with optional ancestor steps.
    std::string ref() {
        std::string text = identifier("a branch name, HEAD or a commit id");
        while (acceptSymbol("~")) {
            text += "~";
            if (peek().kind == TokenKind::Integer) text += tokens_[pos_++].text;
        }
        return text;
    }

    bool atStatementEnd() const { return peek().kind == TokenKind::End || isSymbol(";"); }

    // ---- WHERE

    ExprPtr orExpr() {
        ExprPtr lhs = andExpr();
        while (acceptKeyword("OR")) {
            auto node = std::make_unique<Expr>();
            node->kind = Expr::Kind::Or;
            node->lhs = std::move(lhs);
            node->rhs = andExpr();
            lhs = std::move(node);
        }
        return lhs;
    }
    ExprPtr andExpr() {
        ExprPtr lhs = notExpr();
        while (acceptKeyword("AND")) {
            auto node = std::make_unique<Expr>();
            node->kind = Expr::Kind::And;
            node->lhs = std::move(lhs);
            node->rhs = notExpr();
            lhs = std::move(node);
        }
        return lhs;
    }
    ExprPtr notExpr() {
        if (acceptKeyword("NOT")) {
            auto node = std::make_unique<Expr>();
            node->kind = Expr::Kind::Not;
            node->lhs = notExpr();
            return node;
        }
        if (acceptSymbol("(")) {
            ExprPtr inner = orExpr();
            expectSymbol(")");
            return inner;
        }
        auto node = std::make_unique<Expr>();
        node->column = identifier("a column name");
        if (acceptKeyword("IS")) {
            node->kind = Expr::Kind::IsNull;
            node->negated = acceptKeyword("NOT");
            expectKeyword("NULL");
            return node;
        }
        node->kind = Expr::Kind::Compare;
        if (acceptSymbol("=")) node->op = CompareOp::Eq;
        else if (acceptSymbol("!=") || acceptSymbol("<>")) node->op = CompareOp::Ne;
        else if (acceptSymbol("<=")) node->op = CompareOp::Le;
        else if (acceptSymbol(">=")) node->op = CompareOp::Ge;
        else if (acceptSymbol("<")) node->op = CompareOp::Lt;
        else if (acceptSymbol(">")) node->op = CompareOp::Gt;
        else fail("expected a comparison operator");
        node->literal = literal();
        return node;
    }
    ExprPtr optionalWhere() { return acceptKeyword("WHERE") ? orExpr() : nullptr; }

    // ---- statements

    Statement parseStatement() {
        if (acceptKeyword("CREATE")) return createTable();
        if (acceptKeyword("INSERT")) return insert();
        if (acceptKeyword("SELECT")) return select();
        if (acceptKeyword("UPDATE")) return update();
        if (acceptKeyword("DELETE")) return deleteFrom();
        if (acceptKeyword("TABLES")) return ListTables{};
        if (acceptKeyword("DESCRIBE")) return Describe{identifier("a table name")};
        if (acceptKeyword("COMMIT")) {
            CommitStmt s;
            s.message = atStatementEnd() ? "" : stringLiteral("a commit message");
            return s;
        }
        if (acceptKeyword("ROLLBACK")) return Rollback{};
        if (acceptKeyword("STATUS")) return StatusStmt{};
        if (acceptKeyword("BRANCHES")) return ListBranches{};
        if (acceptKeyword("BRANCH")) {
            CreateBranch s;
            s.name = identifier("a branch name");
            if (acceptKeyword("AT")) s.at = ref();
            return s;
        }
        if (acceptKeyword("CHECKOUT")) return Checkout{identifier("a branch name")};
        if (acceptKeyword("LOG")) {
            Log s;
            if (!atStatementEnd() && !isKeyword("LIMIT")) s.from = ref();
            if (acceptKeyword("LIMIT")) s.limit = unsignedInteger("a row limit");
            return s;
        }
        if (acceptKeyword("DIFF")) {
            Diff s;
            while (!atStatementEnd() && !isKeyword("TABLE") && !isKeyword("LIMIT")) {
                if (s.refs.size() == 2) fail("DIFF takes at most two versions");
                s.refs.push_back(ref());
            }
            if (acceptKeyword("TABLE")) s.table = identifier("a table name");
            if (acceptKeyword("LIMIT")) s.limit = unsignedInteger("a row limit");
            return s;
        }
        if (acceptKeyword("CHECK")) return Check{};
        if (acceptKeyword("MERGE")) {
            if (acceptKeyword("ABORT")) return MergeAbort{};
            if (acceptKeyword("COMMIT")) {
                MergeCommit s;
                if (!atStatementEnd()) s.message = stringLiteral("a commit message");
                return s;
            }
            return Merge{identifier("a branch name")};
        }
        if (acceptKeyword("CONFLICTS")) return ListConflicts{};
        if (acceptKeyword("RESOLVE")) return resolve();
        if (acceptKeyword("IMPORT")) {
            Import s;
            s.path = stringLiteral("a file name");
            expectKeyword("INTO");
            s.table = identifier("a table name");
            if (acceptKeyword("MODE")) {
                if (acceptKeyword("INSERT")) s.mode = ImportMode::Insert;
                else if (acceptKeyword("UPSERT")) s.mode = ImportMode::Upsert;
                else if (acceptKeyword("REPLACE")) s.mode = ImportMode::Replace;
                else fail("expected INSERT, UPSERT or REPLACE");
            }
            return s;
        }
        if (acceptKeyword("EXPORT")) {
            Export s;
            s.table = identifier("a table name");
            if (acceptKeyword("AS")) {
                expectKeyword("OF");
                s.asOf = ref();
            }
            expectKeyword("TO");
            s.path = stringLiteral("a file name");
            return s;
        }
        fail(peek().kind == TokenKind::End ? "empty statement" : "unknown command '" + peek().text + "'");
    }

    Statement createTable() {
        expectKeyword("TABLE");
        CreateTable s;
        s.schema.name = identifier("a table name");
        expectSymbol("(");
        do {
            if (isKeyword("PRIMARY") && isKeyword("KEY", 1)) { // table-level PRIMARY KEY (a, b)
                pos_ += 2;
                if (!s.schema.primaryKey.empty()) fail("primary key is defined twice");
                expectSymbol("(");
                do {
                    const std::string name = identifier("a column name");
                    std::optional<uint32_t> index = s.schema.findColumn(name);
                    if (!index) fail("unknown column '" + name + "' in PRIMARY KEY");
                    s.schema.primaryKey.push_back(*index);
                    s.schema.columns[*index].notNull = true;
                } while (acceptSymbol(","));
                expectSymbol(")");
                continue;
            }
            Column column;
            column.name = identifier("a column name");
            const std::string type = upper(identifier("a column type"));
            if (type == "INTEGER" || type == "INT") column.type = Type::Integer;
            else if (type == "TEXT") column.type = Type::Text;
            else if (type == "BOOLEAN" || type == "BOOL") column.type = Type::Boolean;
            else {
                --pos_;
                fail("unknown type '" + type + "' (use INTEGER, TEXT or BOOLEAN)");
            }
            for (;;) {
                if (isKeyword("PRIMARY") && isKeyword("KEY", 1)) {
                    pos_ += 2;
                    if (!s.schema.primaryKey.empty()) fail("primary key is defined twice");
                    s.schema.primaryKey.push_back(static_cast<uint32_t>(s.schema.columns.size()));
                    column.notNull = true;
                } else if (isKeyword("NOT") && isKeyword("NULL", 1)) {
                    pos_ += 2;
                    column.notNull = true;
                } else {
                    break;
                }
            }
            s.schema.columns.push_back(std::move(column));
        } while (acceptSymbol(","));
        expectSymbol(")");
        try {
            s.schema.validate();
        } catch (const Error& e) {
            throw Error(ErrorCode::Syntax, std::string("invalid table definition: ") + e.what());
        }
        return s;
    }

    Statement insert() {
        expectKeyword("INTO");
        Insert s;
        s.table = identifier("a table name");
        if (acceptSymbol("(")) {
            do s.columns.push_back(identifier("a column name"));
            while (acceptSymbol(","));
            expectSymbol(")");
        }
        expectKeyword("VALUES");
        do s.rows.push_back(literalList());
        while (acceptSymbol(","));
        return s;
    }

    Statement select() {
        Select s;
        if (acceptSymbol("*")) {
        } else if (isKeyword("COUNT") && peek(1).kind == TokenKind::Symbol && peek(1).text == "(") {
            pos_ += 2;
            expectSymbol("*");
            expectSymbol(")");
            s.count = true;
        } else {
            do s.columns.push_back(identifier("a column name"));
            while (acceptSymbol(","));
        }
        expectKeyword("FROM");
        s.table = identifier("a table name");
        if (acceptKeyword("AS")) {
            expectKeyword("OF");
            s.asOf = ref();
        }
        s.where = optionalWhere();
        if (acceptKeyword("LIMIT")) s.limit = unsignedInteger("a row limit");
        return s;
    }

    Statement update() {
        Update s;
        s.table = identifier("a table name");
        expectKeyword("SET");
        do {
            std::string column = identifier("a column name");
            expectSymbol("=");
            s.assignments.emplace_back(std::move(column), literal());
        } while (acceptSymbol(","));
        s.where = optionalWhere();
        return s;
    }

    Statement deleteFrom() {
        expectKeyword("FROM");
        Delete s;
        s.table = identifier("a table name");
        s.where = optionalWhere();
        return s;
    }

    Statement resolve() {
        Resolve s;
        if (acceptKeyword("ALL")) {
            s.all = true;
        } else {
            s.table = identifier("a table name or ALL");
            s.key = literalList();
        }
        expectKeyword("USING");
        if (acceptKeyword("OURS")) s.resolution.kind = Resolution::Kind::Ours;
        else if (acceptKeyword("THEIRS")) s.resolution.kind = Resolution::Kind::Theirs;
        else if (acceptKeyword("DELETE")) s.resolution.kind = Resolution::Kind::Delete;
        else if (!s.all && acceptKeyword("VALUES")) {
            s.resolution.kind = Resolution::Kind::Custom;
            s.resolution.custom = literalList();
        } else {
            fail(s.all ? "expected OURS, THEIRS or DELETE" : "expected OURS, THEIRS, DELETE or VALUES (...)");
        }
        return s;
    }

    std::vector<Token> tokens_;
    size_t pos_ = 0;
};

} // namespace

Statement parseStatement(std::string_view source) { return Parser(source).statement(); }

std::vector<std::string> splitStatements(std::string_view script, std::string* rest) {
    std::vector<std::string> out;
    std::string current;
    bool inString = false, inComment = false;
    for (size_t i = 0; i < script.size(); ++i) {
        char c = script[i];
        if (inComment) {
            if (c == '\n') {
                inComment = false;
                current.push_back(c);
            }
            continue;
        }
        if (inString) {
            current.push_back(c);
            if (c == '\'') inString = false; // '' re-enters the string on the next quote
            continue;
        }
        if (c == '-' && i + 1 < script.size() && script[i + 1] == '-') {
            inComment = true;
            continue;
        }
        if (c == ';') {
            if (current.find_first_not_of(" \t\r\n") != std::string::npos) out.push_back(current);
            current.clear();
            continue;
        }
        if (c == '\'') inString = true;
        current.push_back(c);
    }
    if (current.find_first_not_of(" \t\r\n") == std::string::npos) current.clear();
    if (rest) *rest = current;
    return out;
}

} // namespace branchdb::sql
