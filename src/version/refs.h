#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "storage/btree.h"
#include "version/commit.h"

namespace branchdb {

inline constexpr std::string_view kDefaultBranch = "main";

// Branch names are SQL identifiers: [A-Za-z_][A-Za-z0-9_]*, not "HEAD", not c<digits>.
bool isValidBranchName(std::string_view name);

// Refs live in a B+tree rooted in the meta:
//   "<branch>" -> CommitId (u64 LE)
//   "\0HEAD"   -> name of the current branch (the NUL prefix cannot clash with a branch)
class RefStore {
public:
    explicit RefStore(BTree& tree) : tree_(tree) {}

    std::optional<CommitId> findBranch(PageId refsRoot, std::string_view name) const;
    std::vector<std::pair<std::string, CommitId>> listBranches(PageId refsRoot) const;
    [[nodiscard]] PageId setBranch(PageId refsRoot, std::string_view name, CommitId commit);

    std::string headBranch(PageId refsRoot) const;
    [[nodiscard]] PageId setHeadBranch(PageId refsRoot, std::string_view name);

private:
    BTree& tree_;
};

} // namespace branchdb
