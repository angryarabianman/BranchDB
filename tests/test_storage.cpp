// Pager and B+tree tests: persistence, savepoints, cache eviction, crash recovery at every
// write, and the tree checked against std::map.

#include <cstring>
#include <map>

#include "common/bytes.h"
#include "storage/btree.h"
#include "storage/pager.h"
#include "test_framework.h"
#include "test_util.h"

using namespace branchdb;

namespace {

// Page content that depends on the page id and a tag, so that a page read back can be
// recognised.
void fillPage(Page& page, PageId id, uint64_t tag) {
    for (size_t i = 16; i + 16 <= kPageSize; i += 16) {
        storeLE<uint64_t>(page.data() + i, id);
        storeLE<uint64_t>(page.data() + i + 8, tag);
    }
}

bool pageMatches(const Page& page, PageId id, uint64_t tag) {
    for (size_t i = 16; i + 16 <= kPageSize; i += 16)
        if (loadLE<uint64_t>(page.data() + i) != id || loadLE<uint64_t>(page.data() + i + 8) != tag)
            return false;
    return true;
}

std::string keyOf(uint64_t n) {
    char buf[32];
    snprintf(buf, sizeof buf, "key%08llu", static_cast<unsigned long long>(n));
    return buf;
}

std::map<std::string, std::string> contents(const BTree& tree, PageId root) {
    std::map<std::string, std::string> out;
    BTreeCursor c(tree, root);
    std::string previous;
    bool first = true;
    for (c.seekFirst(); c.valid(); c.next()) {
        CHECK(first || previous < c.key()); // strictly ascending
        previous = std::string(c.key());
        first = false;
        out.emplace(c.key(), c.value());
    }
    return out;
}

} // namespace

// ------------------------------------------------------------------ pager

TEST(pager_create_commit_reopen) {
    CrashSimFile disk;
    {
        auto pager = Pager::create(ref(disk));
        CHECK_EQ(pager->meta().txnId, 0u);
        CHECK_EQ(pager->meta().pageCount, 2u);
        PageId a = pager->allocate(), b = pager->allocate();
        CHECK_EQ(a, 2u);
        CHECK_EQ(b, 3u);
        fillPage(*pager->writable(a), a, 1);
        fillPage(*pager->writable(b), b, 1);
        Meta m = pager->meta();
        m.refsRoot = a;
        pager->commit(m);
        CHECK_EQ(pager->meta().txnId, 1u);
        CHECK_EQ(pager->meta().pageCount, 4u);
        CHECK(!pager->isWritable(a));

        // Uncommitted work is not visible after reopening.
        PageId c = pager->allocate();
        fillPage(*pager->writable(c), c, 2);
    }
    auto pager = Pager::open(ref(disk));
    CHECK_EQ(pager->meta().txnId, 1u);
    CHECK_EQ(pager->meta().pageCount, 4u);
    CHECK_EQ(pager->meta().refsRoot, 2u);
    CHECK(pageMatches(*pager->read(2), 2, 1));
    CHECK(pageMatches(*pager->read(3), 3, 1));
    CHECK_THROWS(pager->read(4), ErrorCode::Corruption);
    CHECK_THROWS(pager->read(0), ErrorCode::Corruption);
}

TEST(pager_rejects_garbage_and_detects_corruption) {
    CrashSimFile garbage(std::string(3 * kPageSize, 'x'));
    CHECK_THROWS(Pager::open(ref(garbage)), ErrorCode::Corruption);
    CrashSimFile empty;
    CHECK_THROWS(Pager::open(ref(empty)), ErrorCode::Corruption);

    CrashSimFile disk;
    {
        auto pager = Pager::create(ref(disk));
        PageId a = pager->allocate();
        fillPage(*pager->writable(a), a, 1);
        pager->commit(pager->meta());
    }
    CHECK_THROWS(Pager::create(ref(disk)), ErrorCode::AlreadyExists);

    std::string image = disk.allWritesImage();
    image[2 * kPageSize + 100] ^= 1; // flip one bit in a data page
    CrashSimFile damaged(image);
    auto pager = Pager::open(ref(damaged));
    CHECK_THROWS(pager->read(2), ErrorCode::Corruption);

    // A truncated file is reported, not silently accepted.
    CrashSimFile shortFile(disk.allWritesImage().substr(0, 2 * kPageSize + 10));
    CHECK_THROWS(Pager::open(ref(shortFile)), ErrorCode::Corruption);
}

TEST(pager_savepoints) {
    CrashSimFile disk;
    auto pager = Pager::create(ref(disk));
    PageId a = pager->allocate();
    fillPage(*pager->writable(a), a, 1);
    CHECK(pager->isWritable(a));

    Pager::Savepoint sp = pager->freeze();
    CHECK(!pager->isWritable(a));
    PageId copy = pager->makeWritable(a);
    CHECK(copy != a);
    fillPage(*pager->writable(copy), copy, 2);
    PageId extra = pager->allocate();
    fillPage(*pager->writable(extra), extra, 2);

    pager->rollbackTo(sp);
    CHECK_EQ(pager->pendingPageCount(), 3u);
    CHECK(pageMatches(*pager->read(a), a, 1)); // the frozen page is intact
    CHECK_EQ(pager->allocate(), copy);         // ids are reused

    pager->rollback();
    CHECK(!pager->hasPendingPages());
    CHECK_EQ(pager->makeWritable(pager->allocate()), 2u);
}

TEST(pager_small_cache_spills_and_reloads) {
    CrashSimFile disk;
    Pager::Options options;
    options.cachePages = 16;
    const int kPages = 500;
    {
        auto pager = Pager::create(ref(disk), options);
        for (int i = 0; i < kPages; ++i) {
            PageId id = pager->allocate();
            fillPage(*pager->writable(id), id, 7);
        }
        // Pages spilled to the file tail are still writable and readable.
        for (PageId id = 2; id < 2 + kPages; id += 3) {
            CHECK(pageMatches(*pager->read(id), id, 7));
            fillPage(*pager->writable(id), id, 8);
        }
        CHECK(pager->stats().pagesRead > 0);
        pager->commit(pager->meta());
    }
    auto pager = Pager::open(ref(disk), options);
    for (PageId id = 2; id < 2 + kPages; ++id)
        CHECK(pageMatches(*pager->read(id), id, (id - 2) % 3 == 0 ? 8 : 7));
}

// The central recovery test. A fixed scenario of several transactions is crashed at every
// single file operation, with different torn-write lengths. Every image a crash could leave
// must open as exactly the last completed transaction or the one that was in flight.
TEST(pager_crash_at_every_operation) {
    const int kTxns = 4;
    Pager::Options options;
    options.cachePages = 16; // forces spilling: writes happen before commit()

    // Runs the scenario; returns how many commits returned. `created` tells whether
    // Pager::create() finished.
    auto scenario = [&](File& file, bool& created, int& completed) {
        created = false;
        completed = 0;
        auto pager = Pager::create(ref(file), options);
        created = true;
        for (int t = 1; t <= kTxns; ++t) {
            for (int i = 0; i < 20 + 7 * t; ++i) {
                PageId id = pager->allocate();
                fillPage(*pager->writable(id), id, 100 + t);
            }
            if (t == 2) { // a rolled-back attempt in the middle
                pager->rollback();
                PageId id = pager->allocate();
                fillPage(*pager->writable(id), id, 100 + t);
            }
            Meta m = pager->meta();
            m.nextCommitId = t; // marker: which transaction this state belongs to
            m.refsRoot = pager->pendingPageCount();
            pager->commit(m);
            completed = t;
        }
    };

    // Reference run: learn the number of operations and the page counts per transaction.
    CrashSimFile reference;
    bool created;
    int completed;
    scenario(reference, created, completed);
    const int64_t totalOps = reference.operationCount();
    CHECK(totalOps > 2 * kTxns);

    auto checkImage = [&](const std::string& image, bool wasCreated, int done) {
        CrashSimFile disk(image);
        std::unique_ptr<Pager> pager;
        try {
            pager = Pager::open(ref(disk), options);
        } catch (const Error& e) {
            // Only a crash inside create() may leave something that is not a database.
            CHECK(!wasCreated);
            CHECK(e.code() == ErrorCode::Corruption);
            return;
        }
        const int state = static_cast<int>(pager->meta().nextCommitId);
        CHECK(state == done || state == done + 1);
        CHECK(state <= kTxns);
        if (state > 0) CHECK_EQ(pager->meta().refsRoot, pager->meta().pageCount);
        CHECK_EQ(disk.size(), pager->meta().pageCount * kPageSize); // debris is cut off
        // Every committed page is intact and belongs to a transaction not newer than the
        // recovered state.
        for (PageId id = kFirstDataPage; id < pager->meta().pageCount; ++id) {
            PageRef page = pager->read(id);
            const uint64_t tag = loadLE<uint64_t>(page->data() + 24);
            CHECK(tag > 100 && tag <= static_cast<uint64_t>(100 + state));
            CHECK(pageMatches(*page, id, tag));
        }
        // The database stays usable: one more transaction on top of the recovered state.
        PageId id = pager->allocate();
        fillPage(*pager->writable(id), id, 999);
        pager->commit(pager->meta());
        auto reopened = Pager::open(ref(disk), options);
        CHECK(pageMatches(*reopened->read(id), id, 999));
    };

    for (int64_t op = 0; op < totalOps; ++op) {
        for (size_t torn : {size_t{0}, size_t{1}, size_t{2048}, kPageSize - 1}) {
            CrashSimFile disk;
            disk.crashAt(op, torn);
            bool crashed = false;
            try {
                scenario(disk, created, completed);
            } catch (const CrashInjected&) {
                crashed = true;
            }
            CHECK(crashed);
            checkImage(disk.allWritesImage(), created, completed);
            checkImage(disk.durableImage(), created, completed);
            for (uint64_t seed = 1; seed <= 3; ++seed)
                checkImage(disk.subsetImage(seed * 1000 + op), created, completed);
        }
    }
}

// ------------------------------------------------------------------ b+tree

TEST(btree_basic) {
    CrashSimFile disk;
    auto pager = Pager::create(ref(disk));
    BTree tree(*pager);

    CHECK(!tree.get(kNullPage, "a"));
    CHECK_EQ(tree.verify(kNullPage), 0u);

    PutResult r;
    PageId root = tree.put(kNullPage, "b", "2", PutMode::Upsert, &r);
    CHECK(r == PutResult::Inserted);
    root = tree.put(root, "a", "1", PutMode::Upsert, &r);
    CHECK(r == PutResult::Inserted);
    root = tree.put(root, "a", "one", PutMode::Upsert, &r);
    CHECK(r == PutResult::Replaced);
    PageId same = tree.put(root, "a", "one", PutMode::Upsert, &r);
    CHECK(r == PutResult::Unchanged);
    CHECK_EQ(same, root);
    same = tree.put(root, "a", "zzz", PutMode::InsertOnly, &r);
    CHECK(r == PutResult::Exists);
    CHECK(tree.get(root, "a") == std::optional<std::string>("one"));
    CHECK(tree.get(root, "b") == std::optional<std::string>("2"));
    CHECK(!tree.get(root, "c"));
    CHECK_EQ(tree.verify(root), 2u);

    bool existed;
    root = tree.erase(root, "zzz", &existed);
    CHECK(!existed);
    root = tree.erase(root, "a", &existed);
    CHECK(existed);
    root = tree.erase(root, "b", &existed);
    CHECK(existed);
    CHECK_EQ(root, kNullPage);

    CHECK_THROWS(tree.put(kNullPage, std::string(kMaxKeySize + 1, 'k'), ""), ErrorCode::InvalidArgument);
    CHECK_THROWS(tree.put(kNullPage, "k", std::string(kMaxRecordSize, 'v')), ErrorCode::InvalidArgument);
}

TEST(btree_sequential_load_is_dense) {
    CrashSimFile disk;
    auto pager = Pager::create(ref(disk));
    BTree tree(*pager);
    PageId root = kNullPage;
    const int n = 20000;
    for (int i = 0; i < n; ++i) root = tree.put(root, keyOf(i), "value-value-value");
    BTree::VerifyMemo memo;
    CHECK_EQ(tree.verify(root, &memo), static_cast<uint64_t>(n));
    // 11 + 17 bytes of payload + 6 bytes overhead per record; pages should be almost full.
    const double bytesPerRecord = static_cast<double>(memo.size() * kPageSize) / n;
    CHECK(bytesPerRecord < 34 * 1.1);
    CHECK_EQ(memo.size(), pager->pendingPageCount() - kFirstDataPage); // no wasted pages
}

TEST(btree_cursor_seek) {
    CrashSimFile disk;
    auto pager = Pager::create(ref(disk));
    BTree tree(*pager);
    PageId root = kNullPage;
    for (int i = 0; i < 5000; i += 2) root = tree.put(root, keyOf(i), std::to_string(i));

    BTreeCursor c(tree, root);
    c.seek(keyOf(0));
    CHECK(c.valid() && c.key() == keyOf(0));
    c.seek(keyOf(1001)); // absent: lands on the next key
    CHECK(c.valid() && c.key() == keyOf(1002));
    c.next();
    CHECK(c.key() == keyOf(1004));
    c.seek("a"); // before everything
    CHECK(c.key() == keyOf(0));
    c.seek("z"); // after everything
    CHECK(!c.valid());
    c.seek(keyOf(4998));
    CHECK(c.valid());
    c.next();
    CHECK(!c.valid());

    // Seeking to every possible position agrees with a linear scan.
    for (int i = 0; i < 5000; i += 37) {
        c.seek(keyOf(i));
        CHECK(c.valid() == (i <= 4998));
        if (c.valid()) CHECK(c.key() == keyOf(i % 2 ? i + 1 : i));
    }

    BTreeCursor emptyCursor(tree, kNullPage);
    emptyCursor.seekFirst();
    CHECK(!emptyCursor.valid());
    emptyCursor.seek("x");
    CHECK(!emptyCursor.valid());
}

// Random inserts, updates and deletes with variable-size records, compared with std::map.
// Runs with a tiny cache so that eviction and spilling are exercised as well, and commits
// from time to time so that both in-place and copy-on-write paths are taken.
TEST(btree_random_against_model) {
    for (uint64_t seed = 1; seed <= 3; ++seed) {
        CrashSimFile disk;
        Pager::Options options;
        options.cachePages = seed == 1 ? 16 : 4096;
        auto pager = Pager::create(ref(disk), options);
        BTree tree(*pager);
        Rng rng(seed);

        std::map<std::string, std::string> model;
        PageId root = kNullPage;
        std::vector<std::pair<PageId, std::map<std::string, std::string>>> snapshots;

        const int kOps = 30000;
        const uint64_t keySpace = seed == 3 ? 300 : 6000; // seed 3: heavy churn on few keys
        for (int op = 0; op < kOps; ++op) {
            std::string key = keyOf(rng.below(keySpace));
            if (rng.below(8) == 0) key += std::string(rng.below(400), 'k'); // long keys too
            const uint64_t dice = rng.below(100);
            // Phases: grow, then shrink (to exercise merges), then grow again.
            const uint64_t deleteShare = (op > kOps / 3 && op < 2 * kOps / 3) ? 75 : 25;
            if (dice < deleteShare) {
                bool existed;
                root = tree.erase(root, key, &existed);
                CHECK_EQ(existed, model.erase(key) == 1);
            } else {
                std::string value(rng.below(seed == 2 ? 500 : 60), static_cast<char>('a' + rng.below(26)));
                PutResult r;
                root = tree.put(root, key, value, PutMode::Upsert, &r);
                auto it = model.find(key);
                if (it == model.end()) CHECK(r == PutResult::Inserted);
                else if (it->second == value) CHECK(r == PutResult::Unchanged);
                else CHECK(r == PutResult::Replaced);
                model[key] = value;
            }

            if (op % 500 == 0) {
                CHECK_EQ(tree.verify(root), model.size());
                std::string probe = keyOf(rng.below(keySpace));
                auto it = model.find(probe);
                auto got = tree.get(root, probe);
                CHECK(it == model.end() ? !got : (got && *got == it->second));
            }
            if (op % 5000 == 4999) {
                Meta m = pager->meta();
                m.refsRoot = root;
                pager->commit(m);
                snapshots.emplace_back(root, model);
            }
        }
        CHECK_EQ(tree.verify(root), model.size());
        CHECK(contents(tree, root) == model);

        // Every committed version still reads exactly as it did when it was committed.
        for (auto& [oldRoot, oldModel] : snapshots) {
            CHECK_EQ(tree.verify(oldRoot), oldModel.size());
            CHECK(contents(tree, oldRoot) == oldModel);
        }

        // ...also after reopening the file.
        Meta m = pager->meta();
        m.refsRoot = root;
        pager->commit(m);
        pager.reset();
        auto reopened = Pager::open(ref(disk), options);
        BTree tree2(*reopened);
        CHECK(contents(tree2, reopened->meta().refsRoot) == model);
        for (auto& [oldRoot, oldModel] : snapshots) CHECK(contents(tree2, oldRoot) == oldModel);

        // Deleting everything brings the tree back to empty.
        PageId r2 = reopened->meta().refsRoot;
        for (auto& [k, v] : model) r2 = tree2.erase(r2, k);
        CHECK_EQ(r2, kNullPage);
    }
}

TEST(btree_savepoint_restores_tree) {
    CrashSimFile disk;
    auto pager = Pager::create(ref(disk));
    BTree tree(*pager);
    PageId root = kNullPage;
    std::map<std::string, std::string> model;
    for (int i = 0; i < 3000; ++i) {
        root = tree.put(root, keyOf(i), "v1");
        model[keyOf(i)] = "v1";
    }
    // Without freeze(), later writes would change `root` in place.
    Pager::Savepoint sp = pager->freeze();
    PageId changed = root;
    for (int i = 0; i < 3000; i += 2) changed = tree.put(changed, keyOf(i), "v2-longer-value");
    for (int i = 1; i < 3000; i += 4) changed = tree.erase(changed, keyOf(i));
    CHECK(changed != root);
    CHECK(contents(tree, root) == model); // the frozen version is untouched

    pager->rollbackTo(sp);
    CHECK(contents(tree, root) == model);
    CHECK_EQ(tree.verify(root), model.size());
}

TEST(btree_copy_on_write_touches_only_the_path) {
    CrashSimFile disk;
    auto pager = Pager::create(ref(disk));
    BTree tree(*pager);
    PageId root = kNullPage;
    for (int i = 0; i < 100000; ++i) root = tree.put(root, keyOf(i), "some-value-here");
    pager->commit(pager->meta());

    BTree::VerifyMemo memo;
    tree.verify(root, &memo);
    const uint32_t height = memo.at(root).height;
    CHECK(height >= 3);

    const uint64_t before = pager->pendingPageCount();
    PageId updated = tree.put(root, keyOf(54321), "changed-value!!");
    CHECK_EQ(pager->pendingPageCount() - before, height); // one page per level, no more
    // A second change in the same transaction near the first one copies nothing new.
    updated = tree.put(updated, keyOf(54322), "changed-value!!");
    CHECK_EQ(pager->pendingPageCount() - before, height);

    CHECK(tree.get(root, keyOf(54321)) == std::optional<std::string>("some-value-here"));
    CHECK(tree.get(updated, keyOf(54321)) == std::optional<std::string>("changed-value!!"));
}
