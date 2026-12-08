#pragma once

#include "excheck/trace.hpp"
#include <clang-c/Index.h>

#include <compare>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace xc {
struct Diagnostic {
    Location at;
    std::string code, text;
    Trace trace;
    auto operator<=>(const Diagnostic&) const = default;
};

enum class ExternalMode { noexceptOnly, ignore };

struct WarningOptions {
    bool allEnabled = false;
    bool allAsErrors = false;
    // A group-specific choice takes precedence over -Wall or -Werror in any order.
    std::optional<bool> missingContract, missingContractAsError;

    bool missingContractEnabled() const { return missingContract.value_or(allEnabled); }
    bool missingContractIsError() const { return missingContractAsError.value_or(allAsErrors); }
};

struct AnalysisOptions {
    // Canonicalize the root and excluded directories before creating a checker.
    std::filesystem::path root;
    std::vector<std::filesystem::path> externalDirs;
    ExternalMode externalMode = ExternalMode::noexceptOnly;
    bool suppressExternal = false;
    WarningOptions warnings;
};

class Checker {
public:
    explicit Checker(AnalysisOptions options);
    ~Checker();
    Checker(Checker&&) noexcept;
    Checker& operator=(Checker&&) noexcept;

    // Independent checkers share options and interned types. Workers may create
    // units while the project checker merges completed units.
    [[nodiscard]] Checker makeUnit() const;
    // Index a successfully parsed TU. The caller can dispose of it on return.
    void index(CXTranslationUnit);
    // Merge results from makeUnit() in input order.
    void merge(Checker&& unit);
    // Run once, after all input has been indexed and merged. The results belong to this checker.
    [[nodiscard]] const std::set<Diagnostic>& run();

private:
    struct Impl;
    explicit Checker(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
}
