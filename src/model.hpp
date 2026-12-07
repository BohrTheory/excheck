#pragma once

#include "durable_types.hpp"
#include "trace.hpp"
#include "suppression.hpp"
#include <clang-c/Index.h>

#include <compare>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace xc {
namespace fs = std::filesystem;
using std::string;
using std::vector;

struct Diagnostic {
    Location at;
    string code, text;
    Trace trace;
    auto operator<=>(const Diagnostic&) const = default;
};

inline constexpr CXType invalidType{CXType_Invalid, {nullptr, nullptr}};
string str(CXString);
string spelling(CXCursor);
string name(CXCursor);
string usr(CXCursor);
Location location(CXCursor);
vector<CXCursor> children(CXCursor);
vector<string> tokens(CXCursor, unsigned limit = 0);
bool functionKind(CXCursorKind);
bool nonthrowing(CXType);
CXType bare(CXType);
string typeName(CXType);
string typeKey(CXType);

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
    fs::path root;
    vector<fs::path> externalDirs;
    ExternalMode externalMode = ExternalMode::noexceptOnly;
    bool suppressExternal = false;
    WarningOptions warnings;
};

enum class Kind { group, emit, unknown, call, externalCall, rethrow, attempt };
struct Op {
    Kind kind = Kind::group;
    Location at;
    Type type{};  // A thrown type or a handler parameter.
    string text;
    vector<Op> parts;           // For attempt: protected group, then handlers in order.
    bool dynamic = false;
};
struct Contract {
    bool present = false, nothrow = false;
    vector<Type> allowed;
};
struct Function {
    string label;
    Location at;
    Contract contract;
    vector<Op> bodies;
    std::set<string> bases;
    bool suppressExternal = false;
};
struct Effect {
    Type type{}; // Invalid represents an unknown exception type.
    bool family = false;      // Includes all subtypes covered by this declared handler.
    Trace trace;
    bool witnessed = false;   // The trace ends at a concrete throw expression.
    bool externalUnknown = false;
};
using Effects = std::map<std::tuple<string, bool, bool>, Effect>;

class Checker {
public:
    explicit Checker(const AnalysisOptions& options) : options_(options) {}
    void index(CXCursor);
    void merge(Checker&& unit);
    void shareTypes(const Checker& project) { types_.sharePool(project.types_); }
    void run();
    std::set<Diagnostic> diagnostics;
private:
    bool owned(CXCursor) const;
    void collect(CXCursor);
    void recordFunction(CXCursor);
    Function& declare(const string& id, const string& label, const Location&, const Contract&);
    Contract contractOf(CXCursor);
    Op body(CXCursor);
    Op lower(CXCursor);
    Op call(CXCursor, CXCursor);
    Op cleanup(CXType, CXCursor);
    Op implicitInit(CXType, CXCursor site, const string& context);
    Op initializer(CXCursor expr, CXCursor site, string label);
    Effects eval(const Op&, const Effects& active) const;
    Types types_;
    const AnalysisOptions& options_;
    Suppressions suppressions_;
    std::map<string, Function> functions_;
    std::map<string, Effects> summaries_;
    std::map<string, Function> external_;
    std::map<string, CXCursor> referenced_;
    std::set<string> loweringDefaults_;
    std::map<string, CXCursor> pendingBodies_;
    std::set<string> scheduledBodies_, usedPatterns_, templateBodies_;
};
}
