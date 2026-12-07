#pragma once

#include <algorithm>
#include <filesystem>
#include <vector>

namespace xc {
// Callers canonicalize all three paths before testing. Match complete path
// components so excluding lib/ cannot also exclude lib_internal/.
inline bool inProject(const std::filesystem::path& file, const std::filesystem::path& root,
                      const std::vector<std::filesystem::path>& excluded) {
    auto within = [&](const std::filesystem::path& directory) {
        auto [end, ignored] = std::mismatch(directory.begin(), directory.end(), file.begin(), file.end());
        return end == directory.end();
    };
    return !file.empty() && within(root) && std::none_of(excluded.begin(), excluded.end(), within);
}
}
