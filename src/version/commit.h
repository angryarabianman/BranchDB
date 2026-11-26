#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "storage/btree.h"

namespace branchdb {

// Sequential commit number, shown to the user as "c<id>". Ids grow along every parent
// chain (a commit is always created after its parents), which history walks rely on.
using CommitId = uint64_t;

std::string formatCommitId(CommitId id);                    // 12 -> "c12"
std::optional<CommitId> parseCommitId(std::string_view s);  // "c12" -> 12

struct Commit {
    CommitId id = 0;
    std::vector<CommitId> parents; // 0 for the root commit, 1 normally, 2 for a merge
    PageId catalogRoot = kNullPage;
    int64_t timestamp = 0;         // seconds since the Unix epoch
    std::string message;

    std::string encode() const;
    static Commit decode(std::string_view bytes);
};

// Commits live in a B+tree { CommitId (big-endian u64) -> Commit } rooted in the meta.
class CommitStore {
public:
    explicit CommitStore(BTree& tree) : tree_(tree) {}

    std::optional<Commit> find(PageId commitsRoot, CommitId id) const;
    Commit get(PageId commitsRoot, CommitId id) const; // throws NotFound

    // Stores a commit, returns the new commits root.
    [[nodiscard]] PageId put(PageId commitsRoot, const Commit& commit);

    // History reachable from `from`, newest first (descending id), at most `limit` entries.
    std::vector<Commit> log(PageId commitsRoot, CommitId from, size_t limit) const;

    bool isAncestor(PageId commitsRoot, CommitId ancestor, CommitId descendant) const;

    // Merge base: a common ancestor of `a` and `b` that is not an ancestor of another common
    // ancestor. With several candidates (criss-cross history) the largest id wins.
    // Any two commits share at least the root commit c0.
    CommitId mergeBase(PageId commitsRoot, CommitId a, CommitId b) const;

private:
    BTree& tree_;
};

} // namespace branchdb
