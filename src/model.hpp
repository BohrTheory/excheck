#pragma once

#include "durable_types.hpp"
#include "suppression.hpp"
#include "excheck/analysis.hpp"
#include "excheck/detail/clang_string.hpp"

#include <map>
#include <tuple>
#include <utility>

namespace xc {
namespace fs = std::filesystem;
using std::string;
using std::vector;

inline constexpr CXType invalidType{CXType_Invalid, {nullptr, nullptr}};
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

struct Checker::Impl {
    explicit Impl(std::shared_ptr<const AnalysisOptions> options) : options_(std::move(options)) {}
    void index(CXCursor);
    void merge(Impl&& unit);
    void run();
    std::set<Diagnostic> diagnostics;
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
    const std::shared_ptr<const AnalysisOptions> options_;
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
