// Tests for the parts that are implemented in the skeleton: checksums, codecs, meta pages,
// the file layer with fault injection, the row merge rule, statement splitting.

#include <algorithm>
#include <cstdio>
#include <random>

#include <unistd.h>

#include "common/crc32.h"
#include "sql/parser.h"
#include "storage/file.h"
#include "storage/meta.h"
#include "test_framework.h"
#include "types/codec.h"
#include "version/catalog.h"
#include "version/commit.h"
#include "version/merge.h"
#include "version/refs.h"

using namespace branchdb;

namespace {

TableSchema productsSchema() {
    TableSchema s;
    s.name = "products";
    s.columns = {{"id", Type::Integer, true},
                 {"name", Type::Text, true},
                 {"price", Type::Integer, false},
                 {"active", Type::Boolean, false}};
    s.primaryKey = {0};
    return s;
}

TableSchema compositeSchema() {
    TableSchema s;
    s.name = "t";
    s.columns = {{"a", Type::Text, true}, {"b", Type::Integer, true}, {"c", Type::Boolean, true}};
    s.primaryKey = {0, 1, 2};
    return s;
}

std::string tempPath(const char* tag) {
    return "/tmp/branchdb_test_" + std::to_string(::getpid()) + "_" + tag;
}

} // namespace

TEST(crc32c_known_vector) {
    CHECK_EQ(crc32c("123456789", 9), 0xE3069283u);
    CHECK_EQ(crc32c("", 0), 0u);
}

TEST(schema_roundtrip_and_validation) {
    TableSchema s = productsSchema();
    s.validate();
    CHECK(TableSchema::decode(s.encode()) == s);

    TableSchema noKey = s;
    noKey.primaryKey.clear();
    CHECK_THROWS(noKey.validate(), ErrorCode::InvalidArgument);

    TableSchema nullableKey = s;
    nullableKey.columns[0].notNull = false;
    CHECK_THROWS(nullableKey.validate(), ErrorCode::InvalidArgument);

    CHECK_THROWS(TableSchema::decode("garbage"), ErrorCode::Corruption);
}

TEST(row_validation) {
    TableSchema s = productsSchema();
    s.validateRow({Value::integer(1), Value::text("a"), Value::null(), Value::null()});
    CHECK_THROWS(s.validateRow({Value::integer(1), Value::text("a")}), ErrorCode::Constraint);
    CHECK_THROWS(s.validateRow({Value::integer(1), Value::null(), Value::null(), Value::null()}),
                 ErrorCode::Constraint);
    CHECK_THROWS(s.validateRow({Value::text("1"), Value::text("a"), Value::null(), Value::null()}),
                 ErrorCode::Constraint);
}

TEST(row_codec_roundtrip) {
    TableSchema s = productsSchema();
    std::vector<Row> rows = {
        {Value::integer(1), Value::text("bolt"), Value::integer(250), Value::boolean(true)},
        {Value::integer(-7), Value::text(""), Value::null(), Value::boolean(false)},
        {Value::integer(INT64_MAX), Value::text(std::string("a\0b", 3)), Value::integer(INT64_MIN),
         Value::null()},
    };
    for (const Row& row : rows) {
        EncodedRow rec = encodeRecord(s, row);
        CHECK(decodeRow(s, rec.value) == row);
        CHECK(decodeKey(s, rec.key) == std::vector<Value>{row[0]});
    }
    CHECK_THROWS(decodeRow(s, "x"), ErrorCode::Corruption);

    Row big = rows[0];
    big[1] = Value::text(std::string(2000, 'x'));
    CHECK_THROWS(encodeRecord(s, big), ErrorCode::Constraint);
}

TEST(integer_key_order) {
    TableSchema s = productsSchema();
    std::vector<int64_t> values = {INT64_MIN, -1000000, -256, -1, 0, 1, 255, 256, 65536, INT64_MAX};
    for (size_t i = 0; i + 1 < values.size(); ++i) {
        std::string a = encodeKeyValues(s, {Value::integer(values[i])});
        std::string b = encodeKeyValues(s, {Value::integer(values[i + 1])});
        CHECK(a < b);
    }
}

TEST(composite_key_order_matches_value_order) {
    TableSchema s = compositeSchema();
    std::mt19937 rng(42);
    const std::vector<std::string> texts = {"",  "a",  std::string("a\0", 2), std::string("a\0b", 3),
                                            "ab", "b", "\xff",                "a\xff"};
    auto randomKey = [&] {
        return std::vector<Value>{Value::text(texts[rng() % texts.size()]),
                                  Value::integer(static_cast<int64_t>(rng() % 7) - 3),
                                  Value::boolean(rng() % 2)};
    };
    auto valueLess = [](const std::vector<Value>& x, const std::vector<Value>& y) {
        for (size_t i = 0; i < x.size(); ++i) {
            int c = Value::compare(x[i], y[i]);
            if (c != 0) return c < 0;
        }
        return false;
    };
    for (int i = 0; i < 5000; ++i) {
        std::vector<Value> x = randomKey(), y = randomKey();
        std::string kx = encodeKeyValues(s, x), ky = encodeKeyValues(s, y);
        CHECK_EQ(kx < ky, valueLess(x, y));
        CHECK_EQ(kx == ky, x == y);
        CHECK(decodeKey(s, kx) == x);
    }
}

TEST(key_prefix_bounds_range) {
    // A prefix of the key columns encodes to a byte prefix of every full key under it.
    TableSchema s = compositeSchema();
    std::string prefix = encodeKeyValues(s, {Value::text("ab")});
    std::string full = encodeKeyValues(s, {Value::text("ab"), Value::integer(5), Value::boolean(true)});
    std::string other = encodeKeyValues(s, {Value::text("abc"), Value::integer(5), Value::boolean(true)});
    CHECK(full.compare(0, prefix.size(), prefix) == 0);
    CHECK(other.compare(0, prefix.size(), prefix) != 0);
}

TEST(meta_roundtrip_and_corruption) {
    Meta m;
    m.txnId = 17;
    m.pageCount = 1234;
    m.refsRoot = 99;
    m.commitsRoot = 100;
    m.nextCommitId = 8;

    Page page;
    encodeMeta(m, page);
    CHECK(decodeMeta(page) == std::optional<Meta>(m));

    // Any single flipped bit must invalidate the page.
    for (size_t byte : {size_t{0}, size_t{5}, size_t{20}, size_t{40}, kPageSize - 1}) {
        Page broken = page;
        broken.bytes[byte] ^= 0x10;
        CHECK(!decodeMeta(broken));
    }
    CHECK(!decodeMeta(Page{})); // an all-zero page is not a meta
}

TEST(meta_choice) {
    Meta older, newer;
    older.txnId = 4;
    newer.txnId = 5;
    CHECK(chooseMeta(older, newer)->txnId == 5);
    CHECK(chooseMeta(newer, older)->txnId == 5);
    CHECK(chooseMeta(std::nullopt, older)->txnId == 4);
    CHECK(chooseMeta(newer, std::nullopt)->txnId == 5);
    CHECK(!chooseMeta(std::nullopt, std::nullopt));
}

TEST(posix_file_basics) {
    std::string path = tempPath("file");
    std::remove(path.c_str());
    {
        auto f = PosixFile::open(path, true);
        CHECK_EQ(f->size(), 0u);
        f->writeAt(4096, "hello", 5);
        CHECK_EQ(f->size(), 4101u);
        f->sync();
        char buf[5];
        f->readAt(4096, buf, 5);
        CHECK(std::string(buf, 5) == "hello");
        CHECK_THROWS(f->readAt(4100, buf, 5), ErrorCode::IO);
        f->truncate(4096);
        CHECK_EQ(f->size(), 4096u);
    }
    CHECK_THROWS(PosixFile::open(path, true), ErrorCode::IO); // already exists
    std::remove(path.c_str());
    CHECK_THROWS(PosixFile::open(path, false), ErrorCode::IO);
}

TEST(crash_sim_file_images) {
    CrashSimFile f;
    f.writeAt(0, "aaaaaaaa", 8); // op 0
    f.sync();                    // op 1
    f.writeAt(8, "cccc", 4);     // op 2, never synced
    f.crashAt(3, 3);
    bool crashed = false;
    try {
        f.writeAt(0, "bbbbbbbb", 8); // op 3: only 3 bytes land
    } catch (const CrashInjected&) {
        crashed = true;
    }
    CHECK(crashed);
    CHECK_EQ(f.operationCount(), 4);
    CHECK(f.allWritesImage() == "bbbaaaaacccc");
    CHECK(f.durableImage() == "aaaaaaaa");
    // A subset image is the durable image plus some of the unsynced writes.
    bool sawPartial = false;
    for (uint64_t seed = 0; seed < 32; ++seed) {
        std::string image = f.subsetImage(seed);
        CHECK(image == "aaaaaaaa" || image == "bbbaaaaa" || image == "aaaaaaaacccc" ||
              image == "bbbaaaaacccc");
        sawPartial = sawPartial || image == "bbbaaaaa" || image == "aaaaaaaacccc";
    }
    CHECK(sawPartial);
}

TEST(commit_and_catalog_records_roundtrip) {
    Commit c;
    c.id = 12;
    c.parents = {10, 11};
    c.catalogRoot = 345;
    c.timestamp = 1700000000;
    c.message = "merge supplier";
    Commit d = Commit::decode(c.encode());
    CHECK_EQ(d.id, c.id);
    CHECK(d.parents == c.parents);
    CHECK_EQ(d.catalogRoot, c.catalogRoot);
    CHECK_EQ(d.timestamp, c.timestamp);
    CHECK(d.message == c.message);

    TableInfo info{productsSchema(), 77, 1000};
    TableInfo back = TableInfo::decode(info.encode());
    CHECK(back.schema == info.schema);
    CHECK_EQ(back.dataRoot, 77u);
    CHECK_EQ(back.rowCount, 1000u);
}

TEST(commit_ids_and_branch_names) {
    CHECK(formatCommitId(12) == "c12");
    CHECK(parseCommitId("c12") == std::optional<CommitId>(12));
    CHECK(!parseCommitId("c"));
    CHECK(!parseCommitId("c1x"));
    CHECK(!parseCommitId("main"));

    CHECK(isValidBranchName("main"));
    CHECK(isValidBranchName("supplier_2026_11"));
    CHECK(!isValidBranchName("supplier-2026"));
    CHECK(isValidBranchName("catalog")); // starts with 'c' but is not a commit id
    CHECK(!isValidBranchName(""));
    CHECK(!isValidBranchName("HEAD"));
    CHECK(!isValidBranchName("c12"));
    CHECK(!isValidBranchName("1abc"));
    CHECK(!isValidBranchName("a b"));
    CHECK(!isValidBranchName("a~1"));
}

// Exhaustive check of the merge table (DESIGN.md 5.4) over all combinations of
// {absent, A, B, C} for base/ours/theirs.
TEST(merge_row_decision_table) {
    using Action = RowMergeOutcome::Action;
    const std::vector<std::optional<std::string>> versions = {std::nullopt, "A", "B", "C"};
    for (const auto& base : versions)
        for (const auto& ours : versions)
            for (const auto& theirs : versions) {
                RowMergeOutcome r = mergeRow(base, ours, theirs);
                const bool oursChanged = ours != base, theirsChanged = theirs != base;
                if (!theirsChanged || ours == theirs) {
                    CHECK(r.action == Action::KeepOurs);
                } else if (!oursChanged) {
                    CHECK(r.action == Action::TakeTheirs);
                } else {
                    CHECK(r.action == Action::Conflict);
                    ConflictKind expected = !base    ? ConflictKind::AddAdd
                                            : !ours   ? ConflictKind::DeleteModify
                                            : !theirs ? ConflictKind::ModifyDelete
                                                      : ConflictKind::ModifyModify;
                    CHECK(r.conflict == expected);
                }
            }

    // A few rows of the table spelled out.
    CHECK(mergeRow("A", "A", "B").action == Action::TakeTheirs);
    CHECK(mergeRow("A", "B", "A").action == Action::KeepOurs);
    CHECK(mergeRow("A", "B", "B").action == Action::KeepOurs);
    CHECK(mergeRow("A", "B", "C").action == Action::Conflict);
    CHECK(mergeRow("A", "A", std::nullopt).action == Action::TakeTheirs);
    CHECK(mergeRow("A", std::nullopt, std::nullopt).action == Action::KeepOurs);
    CHECK(mergeRow("A", "B", std::nullopt).conflict == ConflictKind::ModifyDelete);
    CHECK(mergeRow(std::nullopt, std::nullopt, "B").action == Action::TakeTheirs);
    CHECK(mergeRow(std::nullopt, "B", "C").conflict == ConflictKind::AddAdd);
}

TEST(split_statements) {
    std::string rest;
    auto parts = sql::splitStatements(
        "SELECT 1; -- comment; still comment\nINSERT INTO t VALUES ('a;b', 'it''s');  ;\nCOMMIT 'x'",
        &rest);
    CHECK_EQ(parts.size(), 2u);
    CHECK(parts[0] == "SELECT 1");
    CHECK(parts[1].find("'a;b', 'it''s'") != std::string::npos);
    CHECK(rest.find("COMMIT 'x'") != std::string::npos);

    parts = sql::splitStatements("  \n ", &rest);
    CHECK(parts.empty());
    CHECK(rest.empty());
}
