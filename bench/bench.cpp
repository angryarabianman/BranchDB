// Measurements on large tables.
//
//   build/bench [rows] [directory]      default: 1000000 rows, a fresh temp directory
//
// Reports time, pages read from the file and file growth for the operations that the
// storage design is supposed to make cheap: commits of small changes, branch creation,
// diff and merge of versions that share most of their data.

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <unistd.h>

#include "io/csv.h"
#include "version/database.h"

using namespace branchdb;
using Clock = std::chrono::steady_clock;

namespace {

double seconds(Clock::time_point from) { return std::chrono::duration<double>(Clock::now() - from).count(); }

struct Rng {
    uint64_t state = 0x9E3779B97F4A7C15ull;
    uint64_t next() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    }
    uint64_t below(uint64_t n) { return next() % n; }
};

Row makeRow(int64_t id, int64_t price) {
    return {Value::integer(id), Value::text("product-" + std::to_string(id)), Value::integer(price),
            Value::boolean(id % 7 != 0)};
}

std::string mib(uint64_t bytes) {
    char buf[32];
    snprintf(buf, sizeof buf, "%.1f MiB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return buf;
}

std::string kib(uint64_t bytes) {
    char buf[32];
    snprintf(buf, sizeof buf, "%.0f KiB", static_cast<double>(bytes) / 1024.0);
    return buf;
}

void report(const std::string& what, double secs, const std::string& details = "") {
    if (secs >= 1.0) printf("%-46s %9.2f s   %s\n", what.c_str(), secs, details.c_str());
    else if (secs >= 1e-3) printf("%-46s %9.2f ms  %s\n", what.c_str(), secs * 1e3, details.c_str());
    else printf("%-46s %9.1f us  %s\n", what.c_str(), secs * 1e6, details.c_str());
    fflush(stdout);
}

} // namespace

int main(int argc, char** argv) {
    const int64_t n = argc > 1 ? std::stoll(argv[1]) : 1000000;
    const std::string dir = argc > 2 ? argv[2]
                                     : (std::filesystem::temp_directory_path() /
                                        ("branchdb_bench_" + std::to_string(::getpid()))).string();
    std::filesystem::remove_all(dir);
    printf("BranchDB benchmark: %lld rows, database in %s\n\n", static_cast<long long>(n), dir.c_str());

    TableSchema schema;
    schema.name = "products";
    schema.columns = {{"id", Type::Integer, true}, {"name", Type::Text, true}, {"price", Type::Integer, false},
                      {"active", Type::Boolean, false}};
    schema.primaryKey = {0};

    auto db = Database::create(dir);
    Rng rng;
    auto reopen = [&] { // cold cache of the engine (the OS cache stays warm)
        db.reset();
        db = Database::open(dir);
    };
    auto grown = [&](uint64_t before) { return db->committedFileSizeBytes() - before; };

    // ---- load
    printf("-- load\n");
    auto t = Clock::now();
    db->createTable(schema);
    for (int64_t i = 1; i <= n; ++i) db->writeRow("products", makeRow(i, i % 1000), WriteMode::Insert);
    double secs = seconds(t);
    report("insert rows, ascending keys", secs, std::to_string(static_cast<long long>(n / secs)) + " rows/s");
    t = Clock::now();
    db->commit("load");
    report("commit of the load", seconds(t), "file " + mib(db->committedFileSizeBytes()) + ", " +
                                                std::to_string(db->committedFileSizeBytes() / n) + " bytes/row");

    {
        TableSchema other = schema;
        other.name = "shuffled";
        db->createTable(other);
        const int64_t m = n / 4;
        t = Clock::now();
        for (int64_t i = 0; i < m; ++i) {
            // Multiplying by an odd constant permutes the ids: no duplicates, random order.
            const int64_t id = static_cast<int64_t>((static_cast<uint64_t>(i) * 0x9E3779B97F4A7C15ull) >> 1);
            db->writeRow("shuffled", makeRow(id, i % 1000), WriteMode::Insert);
        }
        secs = seconds(t);
        const uint64_t before = db->committedFileSizeBytes();
        db->commit("shuffled");
        report("insert rows, random keys (" + std::to_string(m) + ")", secs,
               std::to_string(static_cast<long long>(m / secs)) + " rows/s, " +
                   std::to_string(grown(before) / m) + " bytes/row");
    }

    // ---- reads
    printf("\n-- reads\n");
    t = Clock::now();
    reopen();
    report("open the database", seconds(t));
    {
        uint64_t reads = db->pagerStats().pagesRead;
        t = Clock::now();
        db->getRow(db->head(), "products", {Value::integer(n / 2)});
        report("first point read (cold)", seconds(t), std::to_string(db->pagerStats().pagesRead - reads) + " pages read");
        const int lookups = 200000;
        t = Clock::now();
        uint64_t found = 0;
        for (int i = 0; i < lookups; ++i)
            found += db->getRow(db->head(), "products", {Value::integer(1 + static_cast<int64_t>(rng.below(n)))}).has_value();
        secs = seconds(t);
        report("point reads, random keys", secs / lookups, "per lookup (" + std::to_string(found) + " found)");
        t = Clock::now();
        uint64_t rows = 0;
        db->scan(db->head(), "products", {}, [&](const Row&) { return ++rows, true; });
        secs = seconds(t);
        report("full scan", secs, std::to_string(static_cast<long long>(rows / secs)) + " rows/s");
    }

    // ---- small commits and branches
    printf("\n-- versions\n");
    {
        uint64_t before = db->committedFileSizeBytes();
        t = Clock::now();
        db->writeRow("products", makeRow(n / 3, 424242), WriteMode::Upsert);
        db->commit("one row");
        report("commit: 1 changed row", seconds(t), "file +" + kib(grown(before)));

        before = db->committedFileSizeBytes();
        t = Clock::now();
        db->createBranch("b_cheap");
        report("create a branch", seconds(t), "file +" + kib(grown(before)));

        before = db->committedFileSizeBytes();
        t = Clock::now();
        db->checkout("b_cheap");
        db->checkout("main");
        report("checkout (two switches)", seconds(t), "file +" + kib(grown(before)));

        t = Clock::now();
        uint64_t rows = 0;
        db->scan(db->snapshotAt(db->resolve("c1")), "products", {}, [&](const Row&) { return ++rows < 1000; });
        report("read 1000 rows of an old commit", seconds(t));
    }

    // ---- diff and merge at different change rates
    printf("\n-- diff and merge (branch changed X%% of the rows, main changed as many other rows)\n");
    int round = 0;
    for (double share : {0.00001, 0.001, 0.1}) {
        const int64_t changes = std::max<int64_t>(1, static_cast<int64_t>(static_cast<double>(n) * share));
        const std::string branch = "work" + std::to_string(++round);
        char label[64];
        snprintf(label, sizeof label, "%.3g%% (%lld rows)", share * 100, static_cast<long long>(changes));

        db->createBranch(branch);
        db->checkout(branch);
        // The branch changes rows with odd ids, main changes rows with even ids.
        uint64_t before = db->committedFileSizeBytes();
        t = Clock::now();
        for (int64_t i = 0; i < changes; ++i) {
            const int64_t id = (1 + static_cast<int64_t>(rng.below(n / 2))) * 2 - 1;
            db->writeRow("products", makeRow(id, 5000000 + i), WriteMode::Upsert);
        }
        db->commit("branch changes");
        report(std::string("change + commit on branch, ") + label, seconds(t), "file +" + mib(grown(before)));

        db->checkout("main");
        for (int64_t i = 0; i < changes; ++i) {
            const int64_t id = (1 + static_cast<int64_t>(rng.below(n / 2))) * 2;
            db->writeRow("products", makeRow(id, 6000000 + i), WriteMode::Upsert);
        }
        db->commit("main changes");

        reopen();
        uint64_t reads = db->pagerStats().pagesRead;
        t = Clock::now();
        DiffOptions counters;
        counters.maxRowsPerTable = 0;
        auto d = db->diff(db->head(), db->snapshotAt(db->resolve(branch)), counters);
        report(std::string("diff main..branch, ") + label, seconds(t),
               std::to_string(d.empty() ? 0 : d[0].total()) + " differing rows, " +
                   std::to_string(db->pagerStats().pagesRead - reads) + " pages read");

        reopen();
        reads = db->pagerStats().pagesRead;
        before = db->committedFileSizeBytes();
        t = Clock::now();
        MergeResult m = db->merge(branch);
        report(std::string("merge branch into main, ") + label, seconds(t),
               std::to_string(m.rowsTakenFromTheirs) + " rows taken, " + std::to_string(m.conflicts) + " conflicts, " +
                   std::to_string(db->pagerStats().pagesRead - reads) + " pages read, file +" + mib(grown(before)));
        if (m.status == MergeStatus::Conflicts) {
            db->resolveAll(Resolution::Kind::Theirs);
            db->commitMerge("");
        }
    }

    // ---- conflicts
    {
        const int64_t changes = std::max<int64_t>(1, n / 1000);
        db->createBranch("clash");
        db->checkout("clash");
        for (int64_t i = 0; i < changes; ++i) db->writeRow("products", makeRow(1 + i * 997 % n, 7000000 + i), WriteMode::Upsert);
        db->commit("clash: theirs");
        db->checkout("main");
        for (int64_t i = 0; i < changes; ++i) db->writeRow("products", makeRow(1 + i * 997 % n, 8000000 + i), WriteMode::Upsert);
        db->commit("clash: ours");
        t = Clock::now();
        MergeResult m = db->merge("clash");
        const size_t resolved = db->resolveAll(Resolution::Kind::Theirs);
        db->commitMerge("");
        report("merge with conflicts + resolve all + commit", seconds(t),
               std::to_string(m.conflicts) + " conflicts, " + std::to_string(resolved) + " resolved");
    }

    // ---- import / export
    printf("\n-- CSV\n");
    {
        const std::string csv = dir + "/export.csv";
        t = Clock::now();
        const uint64_t rows = exportCsv(*db, db->head(), "products", csv);
        secs = seconds(t);
        report("export", secs, std::to_string(static_cast<long long>(rows / secs)) + " rows/s, " +
                                   mib(std::filesystem::file_size(csv)));
        uint64_t before = db->committedFileSizeBytes();
        t = Clock::now();
        ImportStats st = importCsv(*db, csv, "products", sql::ImportMode::Replace);
        secs = seconds(t);
        report("re-import the same file, MODE REPLACE", secs,
               std::to_string(static_cast<long long>(st.rowsRead / secs)) + " rows/s, " +
                   std::to_string(st.unchanged) + " unchanged, has changes: " + (db->hasChanges() ? "yes" : "no") +
                   ", file +" + kib(grown(before)));
        std::filesystem::remove(csv);
    }

    // ---- integrity and totals
    printf("\n-- totals\n");
    t = Clock::now();
    Database::CheckReport check = db->check();
    report("CHECK of the whole history", seconds(t),
           std::string(check.ok() ? "OK" : "FAILED") + ", " + std::to_string(check.commits) + " commits, " +
               std::to_string(check.tablesChecked) + " table versions");
    printf("file size %s; reachable from history %s (%.0f%%); the rest is superseded copy-on-write pages\n",
           mib(db->committedFileSizeBytes()).c_str(), mib(check.reachablePages * kPageSize).c_str(),
           100.0 * static_cast<double>(check.reachablePages) / static_cast<double>(check.filePages));
    for (const std::string& p : check.problems) printf("  PROBLEM: %s\n", p.c_str());

    db.reset();
    std::filesystem::remove_all(dir);
    return check.ok() ? 0 : 1;
}
