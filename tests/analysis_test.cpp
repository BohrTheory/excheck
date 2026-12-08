#include "excheck/analysis.hpp"
#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace {
namespace fs = std::filesystem;

class AnalysisTest : public testing::Test {
protected:
    void SetUp() override { ASSERT_NE(index_.get(), nullptr); }

    void indexSource(xc::Checker& checker, const fs::path& path, std::string_view source) {
        const auto filename = path.string();
        SCOPED_TRACE(filename);
        CXUnsavedFile file{filename.c_str(), source.data(), static_cast<unsigned long>(source.size())};
        const char* flags[] = {"-std=c++20", "-Wno-exceptions"};
        CXTranslationUnit parsed{};
        const auto error = clang_parseTranslationUnit2(index_.get(), filename.c_str(), flags, 2, &file, 1,
                                                       CXTranslationUnit_None, &parsed);
        std::unique_ptr<std::remove_pointer_t<CXTranslationUnit>, decltype(&clang_disposeTranslationUnit)>
            tu(parsed, clang_disposeTranslationUnit);
        ASSERT_EQ(error, CXError_Success);
        ASSERT_NE(tu.get(), nullptr);
        ASSERT_EQ(clang_getNumDiagnostics(tu.get()), 0u);
        checker.index(tu.get());
    }

    const fs::path root = fs::canonical(fs::current_path());

private:
    std::unique_ptr<std::remove_pointer_t<CXIndex>, decltype(&clang_disposeIndex)>
        index_{clang_createIndex(0, 0), clang_disposeIndex};
};

TEST_F(AnalysisTest, ReportsThrowAtNoexceptBoundary) {
    xc::Checker checker{xc::AnalysisOptions{.root = root}};
    const auto file = root / "boundary.cpp";
    ASSERT_NO_FATAL_FAILURE(indexSource(checker, file, R"(void checked() noexcept {
    throw 1;
}
)"));

    const auto& diagnostics = checker.run();
    ASSERT_EQ(diagnostics.size(), 1u);
    const auto& diagnostic = *diagnostics.begin();
    const xc::Location boundary{file.string(), 1, 6};
    const xc::Trace trace{{{file.string(), 2, 5}, "throw int"}};
    EXPECT_EQ(diagnostic.at, boundary);
    EXPECT_EQ(diagnostic.code, "EX002");
    EXPECT_EQ(diagnostic.text, "checked can reach its noexcept boundary with int");
    EXPECT_EQ(diagnostic.trace, trace);
}

TEST_F(AnalysisTest, CatchesDerivedExceptionThroughPublicBase) {
    xc::Checker checker{xc::AnalysisOptions{.root = root}};
    ASSERT_NO_FATAL_FAILURE(indexSource(checker, root / "caught.cpp", R"(struct Base {};
struct Derived : Base {};

void caught() noexcept {
    try { throw Derived{}; }
    catch (const Base&) {}
}
)"));

    EXPECT_TRUE(checker.run().empty());
}

TEST_F(AnalysisTest, TracesCallsAcrossDisposedTranslationUnits) {
    xc::Checker project{xc::AnalysisOptions{.root = root}};
    auto caller = project.makeUnit();
    auto callee = project.makeUnit();
    const auto callerFile = root / "caller.cpp";
    const auto calleeFile = root / "callee.cpp";
    ASSERT_NO_FATAL_FAILURE(indexSource(caller, callerFile, R"(void source();
void checked() noexcept {
    source();
}
)"));
    ASSERT_NO_FATAL_FAILURE(indexSource(callee, calleeFile, R"(struct Failure {};
void source() {
    throw Failure{};
}
)"));

    project.merge(std::move(caller));
    project.merge(std::move(callee));
    const auto& diagnostics = project.run();
    ASSERT_EQ(diagnostics.size(), 1u);
    const auto& diagnostic = *diagnostics.begin();
    const xc::Location boundary{callerFile.string(), 2, 6};
    const xc::Trace trace{
        {{callerFile.string(), 3, 5}, "call to source"},
        {{calleeFile.string(), 3, 5}, "throw Failure"},
    };
    EXPECT_EQ(diagnostic.at, boundary);
    EXPECT_EQ(diagnostic.code, "EX002");
    EXPECT_EQ(diagnostic.text, "checked can reach its noexcept boundary with Failure");
    EXPECT_EQ(diagnostic.trace, trace);
}
}
