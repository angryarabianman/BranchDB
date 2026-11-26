// SQL front end and CSV: parsing, statement semantics and atomicity, access paths checked
// against brute force, import/export round trips.

#include <cstdio>
#include <fstream>
#include <sstream>

#include <unistd.h>

#include "io/csv.h"
#include "sql/executor.h"
#include "sql/parser.h"
#include "test_framework.h"
#include "test_util.h"

using namespace branchdb;
using sql::ResultSet;

namespace {

struct Session {
    CrashSimFile disk;
    std::unique_ptr<Database> db = Database::createOn(ref(disk));
    sql::Executor executor{*db};

    ResultSet run(const std::string& text) { return executor.execute(text); }
    // Rows of a SELECT as "a|b|c" strings.
    std::vector<std::string> rows(const std::string& text) {
        std::vector<std::string> out;
        for (const auto& row : run(text).rows) {
            std::string line;
            for (size_t i = 0; i < row.size(); ++i) line += (i ? "|" : "") + row[i];
            out.push_back(line);
        }
        return out;
    }
    std::string scalar(const std::string& text) { return run(text).rows.at(0).at(0); }
};

using Rows = std::vector<std::string>;

std::string tempFile(const char* tag) {
    return "/tmp/branchdb_test_" + std::to_string(::getpid()) + "_" + tag + ".csv";
}

void writeFile(const std::string& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary);
    out << content;
}

std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

const char* kProducts = "CREATE TABLE products (id INTEGER PRIMARY KEY, name TEXT NOT NULL, price INTEGER, active BOOLEAN)";

} // namespace

TEST(sql_syntax_errors) {
    Session s;
    for (const char* bad : {
             "",
             "FROB x",
             "SELECT FROM t",
             "SELECT * FROM",
             "SELECT * FROM t WHERE",
             "SELECT * FROM t WHERE a = ",
             "SELECT * FROM t WHERE a == 1",
             "SELECT * FROM t WHERE (a = 1",
             "SELECT * FROM t LIMIT x",
             "SELECT * FROM t extra",
             "INSERT INTO t VALUES",
             "INSERT INTO t VALUES (1,)",
             "INSERT INTO t VALUES (1 2)",
             "INSERT INTO t VALUES ('unterminated)",
             "CREATE TABLE t (a INTEGER)",                           // no primary key
             "CREATE TABLE t (a FLOAT PRIMARY KEY)",                 // unknown type
             "CREATE TABLE t (a INTEGER PRIMARY KEY, a TEXT)",       // duplicate column
             "CREATE TABLE t (a INTEGER, PRIMARY KEY (b))",          // unknown key column
             "CREATE TABLE t (a INTEGER PRIMARY KEY, b TEXT PRIMARY KEY)",
             "UPDATE t SET",
             "UPDATE t SET a 1",
             "DELETE t",
             "BRANCH",
             "MERGE",
             "RESOLVE t (1) USING",
             "RESOLVE ALL USING VALUES (1)",
             "IMPORT file INTO t",
             "IMPORT 'f' INTO t MODE SOMETHING",
             "EXPORT t 'f'",
             "DIFF a b c",
             "SELECT * FROM t WHERE a = 99999999999999999999",
             "SELECT * FROM t WHERE a = 1 #",
         })
        CHECK_THROWS(s.run(bad), ErrorCode::Syntax);

    // Keywords are case-insensitive; comments and a trailing semicolon are fine.
    s.run("create table T (a integer primary key) ; ");
    s.run("-- a comment\nINSERT INTO T VALUES (1) -- trailing\n");
    CHECK(s.scalar("select count(*) from T") == "1");
}

TEST(sql_create_and_describe) {
    Session s;
    s.run(kProducts);
    s.run("CREATE TABLE prices (region TEXT, sku INT, price INT NOT NULL, PRIMARY KEY (region, sku))");
    CHECK_THROWS(s.run(kProducts), ErrorCode::AlreadyExists);
    CHECK_THROWS(s.run("SELECT * FROM missing"), ErrorCode::NotFound);

    CHECK(s.rows("TABLES") == (Rows{"prices|0|region, sku, price", "products|0|id, name, price, active"}));
    CHECK(s.rows("DESCRIBE prices") ==
          (Rows{"region|TEXT|NOT NULL|PK1", "sku|INTEGER|NOT NULL|PK2", "price|INTEGER|NOT NULL|"}));
    CHECK(s.rows("DESCRIBE products").at(0) == "id|INTEGER|NOT NULL|PK");
}

TEST(sql_insert_semantics_and_atomicity) {
    Session s;
    s.run(kProducts);
    s.run("INSERT INTO products VALUES (1, 'bolt', 250, TRUE), (2, 'nut', NULL, FALSE)");
    s.run("INSERT INTO products (name, id) VALUES ('washer', 3)"); // other columns become NULL
    CHECK(s.rows("SELECT * FROM products") == (Rows{"1|bolt|250|true", "2|nut|NULL|false", "3|washer|NULL|NULL"}));
    s.run("INSERT INTO products VALUES (-5, 'neg', -1, TRUE)");
    CHECK(s.rows("SELECT id FROM products LIMIT 1") == Rows{"-5"});

    const Rows before = s.rows("SELECT * FROM products");
    // Each of these fails as a whole: no row of the statement is kept.
    CHECK_THROWS(s.run("INSERT INTO products VALUES (10, 'a', 1, TRUE), (1, 'dup', 1, TRUE)"), ErrorCode::Constraint);
    CHECK_THROWS(s.run("INSERT INTO products VALUES (10, 'a', 1, TRUE), (10, 'same key twice', 1, TRUE)"), ErrorCode::Constraint);
    CHECK_THROWS(s.run("INSERT INTO products VALUES (10, 'a', 1, TRUE), (11, NULL, 1, TRUE)"), ErrorCode::Constraint);
    CHECK_THROWS(s.run("INSERT INTO products VALUES (10, 'a', 1, TRUE), (11, 'b', 'text', TRUE)"), ErrorCode::Constraint);
    CHECK_THROWS(s.run("INSERT INTO products VALUES (10, 'a', 1, TRUE), (11, 'b')"), ErrorCode::Constraint);
    CHECK_THROWS(s.run("INSERT INTO products (name) VALUES ('no key')"), ErrorCode::Constraint);
    CHECK_THROWS(s.run("INSERT INTO products (id, nope) VALUES (10, 1)"), ErrorCode::InvalidArgument);
    CHECK_THROWS(s.run("INSERT INTO products (id, id) VALUES (10, 1)"), ErrorCode::InvalidArgument);
    CHECK_THROWS(s.run("INSERT INTO products VALUES (10, '" + std::string(2000, 'x') + "', 1, TRUE)"), ErrorCode::Constraint);
    CHECK(s.rows("SELECT * FROM products") == before);
}

TEST(sql_select_where) {
    Session s;
    s.run(kProducts);
    s.run("INSERT INTO products VALUES (1,'bolt',250,TRUE),(2,'nut',120,TRUE),(3,'washer',15,FALSE),"
          "(4,'gear',NULL,TRUE),(5,'it''s',300,NULL)");

    CHECK(s.rows("SELECT id FROM products WHERE price > 100") == (Rows{"1", "2", "5"}));
    CHECK(s.rows("SELECT id FROM products WHERE price >= 250") == (Rows{"1", "5"}));
    CHECK(s.rows("SELECT id FROM products WHERE price < 120") == Rows{"3"});
    CHECK(s.rows("SELECT id FROM products WHERE price <= 120") == (Rows{"2", "3"}));
    CHECK(s.rows("SELECT id FROM products WHERE price != 250") == (Rows{"2", "3", "5"})); // NULL never matches
    CHECK(s.rows("SELECT id FROM products WHERE price <> 250") == (Rows{"2", "3", "5"}));
    CHECK(s.rows("SELECT id FROM products WHERE price IS NULL") == Rows{"4"});
    CHECK(s.rows("SELECT id FROM products WHERE price IS NOT NULL AND active = TRUE") == (Rows{"1", "2"}));
    CHECK(s.rows("SELECT id FROM products WHERE name = 'it''s'") == Rows{"5"});
    CHECK(s.rows("SELECT id FROM products WHERE name >= 'gear' AND name < 'o'") == (Rows{"2", "4", "5"}));
    CHECK(s.rows("SELECT id FROM products WHERE active = FALSE OR id = 1") == (Rows{"1", "3"}));
    CHECK(s.rows("SELECT id FROM products WHERE NOT (active = TRUE)") == (Rows{"3", "5"}));
    CHECK(s.rows("SELECT id FROM products WHERE id = 2 OR id = 4 AND price IS NULL") == (Rows{"2", "4"})); // AND binds tighter
    CHECK(s.rows("SELECT id FROM products WHERE (id = 2 OR id = 4) AND price IS NULL") == Rows{"4"});
    CHECK(s.rows("SELECT id FROM products WHERE price = NULL").empty());
    CHECK(s.rows("SELECT id FROM products WHERE id > 1 AND id <= 4 AND id != 3") == (Rows{"2", "4"}));
    CHECK(s.rows("SELECT id FROM products WHERE id = 3") == Rows{"3"});
    CHECK(s.rows("SELECT id FROM products WHERE id = 3 AND id = 4").empty());
    CHECK(s.rows("SELECT id FROM products WHERE id = 77").empty());
    CHECK(s.rows("SELECT price, name FROM products WHERE id = 1") == Rows{"250|bolt"});
    CHECK(s.rows("SELECT id FROM products LIMIT 2") == (Rows{"1", "2"}));
    CHECK(s.rows("SELECT id FROM products WHERE price > 0 LIMIT 0").empty());
    CHECK(s.scalar("SELECT COUNT(*) FROM products") == "5");
    CHECK(s.scalar("SELECT COUNT(*) FROM products WHERE active = TRUE") == "3");

    CHECK_THROWS(s.run("SELECT nope FROM products"), ErrorCode::InvalidArgument);
    CHECK_THROWS(s.run("SELECT * FROM products WHERE nope = 1"), ErrorCode::InvalidArgument);
    CHECK_THROWS(s.run("SELECT * FROM products WHERE price = 'text'"), ErrorCode::InvalidArgument);
    CHECK_THROWS(s.run("SELECT * FROM products WHERE active > 1"), ErrorCode::InvalidArgument);
}

// The index range chosen for a WHERE must never lose rows: compare with brute force on a
// table with a composite key, including NUL bytes and prefixes in text keys.
TEST(sql_access_path_matches_brute_force) {
    Session s;
    s.run("CREATE TABLE t (a INTEGER, b TEXT, v INTEGER, PRIMARY KEY (a, b))");
    const std::vector<std::string> texts = {"", "a", "ab", "abc", "b", "zz"};
    struct R { int64_t a; std::string b; std::optional<int64_t> v; };
    std::vector<R> all;
    Rng rng(11);
    for (int64_t a = -3; a <= 6; ++a)
        for (const std::string& b : texts) {
            if (rng.below(5) == 0) continue;
            R r{a, b, rng.below(4) == 0 ? std::nullopt : std::optional<int64_t>(static_cast<int64_t>(rng.below(5)))};
            s.run("INSERT INTO t VALUES (" + std::to_string(a) + ", '" + b + "', " + (r.v ? std::to_string(*r.v) : "NULL") + ")");
            all.push_back(r);
        }

    const std::vector<std::string> ops = {"=", "!=", "<", "<=", ">", ">="};
    auto cmp = [](int c, const std::string& op) {
        if (op == "=") return c == 0;
        if (op == "!=") return c != 0;
        if (op == "<") return c < 0;
        if (op == "<=") return c <= 0;
        if (op == ">") return c > 0;
        return c >= 0;
    };
    for (int round = 0; round < 600; ++round) {
        // 1..3 conditions joined by AND, sometimes followed by "OR ...".
        struct Cond { int column; std::string op; int64_t number; std::string text; };
        auto makeCond = [&] {
            Cond c{static_cast<int>(rng.below(3)), ops[rng.below(ops.size())],
                   static_cast<int64_t>(rng.below(12)) - 4, texts[rng.below(texts.size())]};
            return c;
        };
        auto render = [](const Cond& c) {
            if (c.column == 0) return "a " + c.op + " " + std::to_string(c.number);
            if (c.column == 1) return "b " + c.op + " '" + c.text + "'";
            return "v " + c.op + " " + std::to_string(c.number);
        };
        auto test = [&](const Cond& c, const R& r) {
            if (c.column == 0) return cmp(r.a < c.number ? -1 : r.a > c.number, c.op);
            if (c.column == 1) return cmp(r.b.compare(c.text) < 0 ? -1 : r.b.compare(c.text) > 0, c.op);
            if (!r.v) return false;
            return cmp(*r.v < c.number ? -1 : *r.v > c.number, c.op);
        };
        std::vector<Cond> conj(1 + rng.below(3));
        for (Cond& c : conj) c = makeCond();
        const bool withOr = rng.below(4) == 0;
        const Cond alt = makeCond();

        std::string where;
        for (size_t i = 0; i < conj.size(); ++i) where += (i ? " AND " : "") + render(conj[i]);
        if (withOr) where += " OR " + render(alt);

        Rows expected;
        for (const R& r : all) {
            bool ok = true;
            for (const Cond& c : conj) ok = ok && test(c, r);
            if (withOr) ok = ok || test(alt, r);
            if (ok) expected.push_back(std::to_string(r.a) + "|" + r.b);
        }
        CHECK(s.rows("SELECT a, b FROM t WHERE " + where) == expected);
        CHECK(s.scalar("SELECT COUNT(*) FROM t WHERE " + where) == std::to_string(expected.size()));
    }
}

TEST(sql_point_lookup_uses_the_index) {
    Session s;
    s.run(kProducts);
    for (int i = 0; i < 20000; ++i) s.db->writeRow("products", {Value::integer(i), Value::text("n"), Value::integer(i), Value::boolean(true)}, WriteMode::Insert);
    s.run("COMMIT 'load'");
    s.db.reset();
    s.db = Database::openOn(ref(s.disk)); // cold cache
    sql::Executor executor(*s.db);
    const uint64_t before = s.db->pagerStats().pagesRead;
    CHECK(executor.execute("SELECT price FROM products WHERE id = 12345").rows.at(0).at(0) == "12345");
    CHECK(executor.execute("SELECT COUNT(*) FROM products WHERE id >= 100 AND id < 110").rows.at(0).at(0) == "10");
    CHECK(s.db->pagerStats().pagesRead - before < 12); // a few tree paths, not the whole table
}

TEST(sql_update_and_delete) {
    Session s;
    s.run(kProducts);
    s.run("INSERT INTO products VALUES (1,'bolt',250,TRUE),(2,'nut',120,TRUE),(3,'washer',15,FALSE),(4,'gear',NULL,TRUE)");

    CHECK(s.run("UPDATE products SET price = 99, active = FALSE WHERE price < 200").message == "2 rows matched, 2 changed");
    CHECK(s.rows("SELECT id, price, active FROM products") == (Rows{"1|250|true", "2|99|false", "3|99|false", "4|NULL|true"}));
    CHECK(s.run("UPDATE products SET price = 99 WHERE id = 2").message == "1 row matched, 0 changed");
    CHECK(s.run("UPDATE products SET price = NULL").message == "4 rows matched, 3 changed");
    CHECK(s.run("UPDATE products SET price = 1 WHERE id = 77").message == "0 rows matched, 0 changed");

    const Rows before = s.rows("SELECT * FROM products");
    CHECK_THROWS(s.run("UPDATE products SET id = 9 WHERE id = 1"), ErrorCode::InvalidArgument);
    CHECK_THROWS(s.run("UPDATE products SET name = NULL"), ErrorCode::Constraint); // nothing changes
    CHECK_THROWS(s.run("UPDATE products SET price = 'x'"), ErrorCode::Constraint);
    CHECK_THROWS(s.run("UPDATE products SET nope = 1"), ErrorCode::InvalidArgument);
    CHECK(s.rows("SELECT * FROM products") == before);

    CHECK(s.run("DELETE FROM products WHERE active = FALSE").message == "2 rows deleted");
    CHECK(s.rows("SELECT id FROM products") == (Rows{"1", "4"}));
    CHECK(s.run("DELETE FROM products WHERE id = 77").message == "0 rows deleted");
    CHECK(s.run("DELETE FROM products").message == "2 rows deleted");
    CHECK(s.scalar("SELECT COUNT(*) FROM products") == "0");
}

TEST(sql_versioning_commands) {
    Session s;
    s.run(kProducts);
    s.run("INSERT INTO products VALUES (1,'bolt',250,TRUE),(2,'nut',120,TRUE)");
    CHECK(s.run("COMMIT 'catalog'").message == "Committed c1 on main");
    CHECK_THROWS(s.run("COMMIT 'again'"), ErrorCode::State);

    s.run("BRANCH supplier");
    s.run("BRANCH old AT c0");
    s.run("CHECKOUT supplier");
    s.run("UPDATE products SET price = 300 WHERE id = 1");
    s.run("INSERT INTO products VALUES (3,'washer',15,TRUE)");
    CHECK(s.run("STATUS").message.find("products: +1 -0 ~1") != std::string::npos);
    const std::string diff = s.run("DIFF").message;
    CHECK(diff.find("~ (1) price: 250 -> 300") != std::string::npos);
    CHECK(diff.find("+ (3, 'washer', 15, true)") != std::string::npos);
    s.run("ROLLBACK");
    CHECK(s.run("DIFF").message.find("no differences") != std::string::npos);

    s.run("UPDATE products SET price = 300 WHERE id = 1");
    s.run("COMMIT 'supplier price'");
    s.run("CHECKOUT main");
    CHECK(s.scalar("SELECT price FROM products WHERE id = 1") == "250");
    CHECK(s.scalar("SELECT price FROM products AS OF supplier WHERE id = 1") == "300");
    CHECK(s.scalar("SELECT COUNT(*) FROM products AS OF supplier~1") == "2");
    CHECK_THROWS(s.run("SELECT * FROM products AS OF old"), ErrorCode::NotFound); // no table at c0
    CHECK_THROWS(s.run("SELECT * FROM products AS OF nowhere"), ErrorCode::NotFound);

    CHECK(s.run("DIFF main supplier").message.find("~ (1) price: 250 -> 300") != std::string::npos);
    CHECK(s.run("DIFF supplier main TABLE products LIMIT 1").message.find("price: 300 -> 250") != std::string::npos);
    CHECK_THROWS(s.run("DIFF main supplier TABLE nope"), ErrorCode::NotFound);

    CHECK(s.rows("BRANCHES") == (Rows{"*|main|c1|catalog", "|old|c0|initial commit", "|supplier|c2|supplier price"}));
    const ResultSet log = s.run("LOG supplier");
    CHECK_EQ(log.rows.size(), 3u);
    CHECK(log.rows[0][0] == "c2" && log.rows[0][1] == "c1" && log.rows[0][3] == "supplier" && log.rows[0][4] == "supplier price");
    CHECK(log.rows[1][3] == "main");
    CHECK_EQ(s.run("LOG LIMIT 1").rows.size(), 1u);

    // Fast-forward through SQL, then a conflict.
    CHECK(s.run("MERGE supplier").message.find("Fast-forward") != std::string::npos);
    CHECK(s.run("MERGE supplier").message.find("Already up to date") != std::string::npos);
    s.run("UPDATE products SET price = 310 WHERE id = 1");
    s.run("COMMIT 'main 310'");
    s.run("CHECKOUT supplier");
    s.run("UPDATE products SET price = 320 WHERE id = 1");
    s.run("DELETE FROM products WHERE id = 2");
    s.run("COMMIT 'supplier 320'");
    s.run("CHECKOUT main");

    const ResultSet merge = s.run("MERGE supplier");
    CHECK(merge.message.find("1 conflict") != std::string::npos);
    CHECK_EQ(merge.rows.size(), 1u);
    CHECK(merge.rows[0][2] == "modify/modify" && merge.rows[0][6] == "-");
    CHECK_THROWS(s.run("INSERT INTO products VALUES (9,'x',1,TRUE)"), ErrorCode::State);
    CHECK_THROWS(s.run("MERGE COMMIT"), ErrorCode::State);
    CHECK(s.scalar("SELECT COUNT(*) FROM products") == "1"); // their delete is already applied
    s.run("RESOLVE products (1) USING THEIRS");
    CHECK(s.rows("CONFLICTS").at(0).find("|theirs") != std::string::npos);
    CHECK(s.scalar("SELECT price FROM products WHERE id = 1") == "320");
    s.run("RESOLVE products (1) USING VALUES (1, 'bolt', 315, TRUE)");
    CHECK_THROWS(s.run("RESOLVE products (2) USING OURS"), ErrorCode::NotFound);
    CHECK(s.run("MERGE COMMIT 'merged by hand'").message == "Merged 'supplier' into main as c5");
    CHECK(s.rows("SELECT * FROM products") == Rows{"1|bolt|315|true"});
    CHECK_THROWS(s.run("CONFLICTS"), ErrorCode::State);
    CHECK_THROWS(s.run("MERGE ABORT"), ErrorCode::State);
    CHECK(s.run("CHECK").message.rfind("OK:", 0) == 0);
}

TEST(csv_reader_and_writer) {
    std::istringstream in("a,b,c\r\n1,,\"\"\n\"x,y\",\"say \"\"hi\"\"\",\"two\nlines\"\n\nlast,1,");
    CsvReader reader(in);
    std::vector<CsvField> rec;
    CHECK(reader.next(rec) && rec.size() == 3 && rec[0].text == "a" && rec[2].text == "c");
    CHECK(reader.next(rec) && reader.line() == 2);
    CHECK(rec[0].text == "1" && !rec[1].quoted && rec[1].text.empty() && rec[2].quoted && rec[2].text.empty());
    CHECK(reader.next(rec) && reader.line() == 3);
    CHECK(rec[0].text == "x,y" && rec[1].text == "say \"hi\"" && rec[2].text == "two\nlines");
    CHECK(reader.next(rec) && rec.size() == 1 && rec[0].text.empty()); // blank line
    CHECK(reader.next(rec) && reader.line() == 6 && rec.size() == 3 && rec[0].text == "last" && rec[2].text.empty());
    CHECK(!reader.next(rec));

    std::istringstream broken("a\n\"unterminated");
    CsvReader r2(broken);
    CHECK(r2.next(rec));
    CHECK_THROWS(r2.next(rec), ErrorCode::InvalidArgument);
    std::istringstream broken2("\"a\"b\n");
    CsvReader r3(broken2);
    CHECK_THROWS(r3.next(rec), ErrorCode::InvalidArgument);

    CHECK(formatCsvRecord({std::string("plain"), std::nullopt, std::string(""), std::string("a,b"),
                           std::string("q\"q"), std::string("n\nl"), std::string(" pad ")}) ==
          "plain,,\"\",\"a,b\",\"q\"\"q\",\"n\nl\",\" pad \"\n");
}

TEST(csv_export_import_roundtrip) {
    const std::string path = tempFile("roundtrip");
    Session s;
    s.run("CREATE TABLE t (k TEXT PRIMARY KEY, n INTEGER, flag BOOLEAN, note TEXT)");
    s.run("INSERT INTO t VALUES ('plain', 1, TRUE, 'x'), ('comma,key', -2, FALSE, 'a,b'), "
          "('quote\"key', NULL, NULL, 'say \"hi\"'), ('', 0, TRUE, ''), ('nulls', NULL, NULL, NULL), "
          "(' spaced ', 9223372036854775807, FALSE, 'two\nlines')");
    s.run("COMMIT 'data'");
    CHECK(s.run("EXPORT t TO '" + path + "'").message == "Exported 6 rows to '" + path + "'");
    const Rows original = s.rows("SELECT * FROM t");

    // Import into a fresh database: identical content, NULL and '' kept apart.
    Session other;
    other.run("CREATE TABLE t (k TEXT PRIMARY KEY, n INTEGER, flag BOOLEAN, note TEXT)");
    CHECK(other.run("IMPORT '" + path + "' INTO t").message ==
          "Imported 6 rows into 't': 6 inserted, 0 updated, 0 unchanged");
    CHECK(other.rows("SELECT * FROM t") == original);
    CHECK(other.scalar("SELECT COUNT(*) FROM t WHERE note IS NULL") == "1");
    CHECK(other.scalar("SELECT COUNT(*) FROM t WHERE note = ''") == "1");

    // Export of an old version.
    s.run("DELETE FROM t WHERE n IS NULL");
    s.run("COMMIT 'fewer'");
    const std::string path2 = tempFile("roundtrip2");
    s.run("EXPORT t AS OF HEAD~1 TO '" + path2 + "'");
    CHECK(readFile(path2) == readFile(path));
    s.run("EXPORT t TO '" + path2 + "'");
    CHECK(readFile(path2) != readFile(path));
    CHECK_THROWS(s.run("EXPORT t TO '/nonexistent-dir/x.csv'"), ErrorCode::IO);
    CHECK_THROWS(s.run("EXPORT nope TO '" + path2 + "'"), ErrorCode::NotFound);
    std::remove(path.c_str());
    std::remove(path2.c_str());
}

TEST(csv_import_modes_and_atomicity) {
    const std::string path = tempFile("modes");
    Session s;
    s.run(kProducts);
    s.run("INSERT INTO products VALUES (1,'bolt',250,TRUE),(2,'nut',120,TRUE),(3,'washer',15,FALSE)");
    s.run("COMMIT 'catalog'");
    const Rows committed = s.rows("SELECT * FROM products");

    // Columns in another order, one column missing, CRLF line ends, a blank line.
    writeFile(path, "price,id,name\r\n260,1,bolt\r\n120,2,nut\r\n\r\n50,4,gear\r\n");

    CHECK_THROWS(s.run("IMPORT '" + path + "' INTO products"), ErrorCode::InvalidArgument); // key 1 exists
    CHECK(s.rows("SELECT * FROM products") == committed);
    CHECK(s.run("DIFF").message.find("no differences") != std::string::npos);

    CHECK(s.run("IMPORT '" + path + "' INTO products MODE UPSERT").message ==
          "Imported 3 rows into 'products': 1 inserted, 2 updated, 0 unchanged");
    // The missing column 'active' became NULL in the imported rows.
    CHECK(s.rows("SELECT * FROM products") ==
          (Rows{"1|bolt|260|NULL", "2|nut|120|NULL", "3|washer|15|false", "4|gear|50|NULL"}));
    s.run("ROLLBACK");

    writeFile(path, "id,name,price,active\n1,bolt,260,true\n2,nut,120,true\n4,gear,50,false\n");
    CHECK(s.run("IMPORT '" + path + "' INTO products MODE REPLACE").message ==
          "Imported 3 rows into 'products': 1 inserted, 1 updated, 1 unchanged, 1 deleted");
    CHECK(s.rows("SELECT * FROM products") == (Rows{"1|bolt|260|true", "2|nut|120|true", "4|gear|50|false"}));
    CHECK(s.run("STATUS").message.find("products: +1 -1 ~1") != std::string::npos);
    s.run("ROLLBACK");

    // Bad files: every error names the line, and nothing of the file is applied — even when
    // the bad row comes after good ones, and even with earlier uncommitted changes around.
    s.run("INSERT INTO products VALUES (9,'pending',1,TRUE)");
    const Rows pending = s.rows("SELECT * FROM products");
    struct Bad { const char* content; const char* expect; };
    for (const Bad& bad : {
             Bad{"id,name,price,active\n10,a,1,true\n11,b,notanumber,true\n", "line 3"},
             Bad{"id,name,price,active\n10,a,1,true\n11,b,1,maybe\n", "line 3"},
             Bad{"id,name,price,active\n10,a,1,true\n11,,1,true\n", "line 3"},      // NOT NULL
             Bad{"id,name,price,active\n10,a,1,true\n,b,1,true\n", "line 3"},       // NULL key
             Bad{"id,name,price,active\n10,a,1,true\n11,b,1\n", "line 3"},          // too few fields
             Bad{"id,name,price,active\n10,a,1,true\n10,b,1,true\n", "line 3"},     // duplicate key (REPLACE)
             Bad{"id,name,nope\n10,a,1\n", "line 1"},
             Bad{"id,name,id\n10,a,1\n", "line 1"},
             Bad{"name,price\na,1\n", "line 1"},                                    // key column missing
             Bad{"", "empty"},
         }) {
        writeFile(path, bad.content);
        bool failed = false;
        try {
            s.run("IMPORT '" + path + "' INTO products MODE REPLACE");
        } catch (const Error& e) {
            failed = true;
            CHECK(std::string(e.what()).find(bad.expect) != std::string::npos);
        }
        CHECK(failed);
        CHECK(s.rows("SELECT * FROM products") == pending);
    }
    CHECK_THROWS(s.run("IMPORT '/no/such/file.csv' INTO products"), ErrorCode::IO);
    writeFile(path, "id,name\n1,x\n");
    CHECK_THROWS(s.run("IMPORT '" + path + "' INTO nope"), ErrorCode::NotFound);

    // The earlier pending change is still there and can be committed.
    s.run("COMMIT 'pending row'");
    CHECK(s.scalar("SELECT COUNT(*) FROM products") == "4");
    CHECK(s.run("CHECK").message.rfind("OK:", 0) == 0);
    std::remove(path.c_str());
}

// Re-importing a big, almost unchanged file must not rewrite the table: only the pages
// with changed rows are added.
TEST(csv_replace_keeps_unchanged_pages_shared) {
    const std::string path = tempFile("big");
    Session s;
    s.run(kProducts);
    const int n = 20000;
    {
        std::ofstream out(path);
        out << "id,name,price,active\n";
        for (int i = 1; i <= n; ++i) out << i << ",item" << i << "," << i * 10 << ",true\n";
    }
    s.run("IMPORT '" + path + "' INTO products");
    s.run("COMMIT 'v1'");
    const uint64_t sizeV1 = s.db->committedFileSizeBytes();

    {
        std::ofstream out(path);
        out << "id,name,price,active\n";
        for (int i = 1; i <= n; ++i) {
            if (i == 777) continue;                                  // one row removed
            out << i << ",item" << i << "," << (i == 5000 ? 1 : i * 10) << ",true\n"; // one price changed
        }
        out << n + 1 << ",brand new,5,false\n";                      // one row added
    }
    CHECK(s.run("IMPORT '" + path + "' INTO products MODE REPLACE").message ==
          "Imported 20000 rows into 'products': 1 inserted, 1 updated, 19998 unchanged, 1 deleted");
    s.run("COMMIT 'v2'");
    const uint64_t added = s.db->committedFileSizeBytes() - sizeV1;
    CHECK(sizeV1 > 100 * kPageSize);
    CHECK(added < 20 * kPageSize);
    CHECK(s.run("DIFF HEAD~1 HEAD").message.find("+1 added, -1 removed, ~1 modified") != std::string::npos);
    std::remove(path.c_str());
}
