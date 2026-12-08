#include "model.hpp"

#include <algorithm>
#include <deque>
#include <string_view>
#include <unordered_map>

namespace xc {
static bool better(const Effect& a, const Effect& b) {
    if (a.witnessed != b.witnessed) return a.witnessed;
    if (a.trace.size() != b.trace.size()) return a.trace.size() < b.trace.size();
    return a.trace < b.trace;
}
static void insert(Effects& result, Effect e) {
    auto key = std::tuple{typeKey(bare(e.type)), e.family, e.externalUnknown};
    auto [it, fresh] = result.try_emplace(std::move(key), std::move(e));
    if (!fresh && better(e, it->second)) it->second = std::move(e);
}
static void mergeEffects(Effects& result, Effects other) {
    if (result.empty()) {
        result = std::move(other);
        return;
    }
    while (!other.empty()) {
        auto entry = result.insert(other.extract(other.begin()));
        if (!entry.inserted && better(entry.node.mapped(), entry.position->second))
            entry.position->second = std::move(entry.node.mapped());
    }
}
static Effects prepend(Effects result, const Note& note) {
    for (auto& [key, e] : result) e.trace.prepend(note);
    return result;
}
static bool same(const Effects& a, const Effects& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](auto& lhs, auto& rhs) {
        return lhs.first == rhs.first && lhs.second.trace == rhs.second.trace &&
               lhs.second.witnessed == rhs.second.witnessed;
    });
}
static bool hasSubtypes(Type t) {
    t = bare(t);
    return t.kind() == CXType_Record || t.kind() == CXType_Pointer || t.kind() == CXType_MemberPointer;
}
static bool possibleOverlap(Type a, Type b) {
    a = bare(a);
    b = bare(b);
    // Unknown derived classes may have both bases. Pointer handler sets may
    // overlap even if the pointed-to classes are unrelated (e.g. nullptr).
    return (a.kind() == CXType_Record && b.kind() == CXType_Record) ||
           ((a.kind() == CXType_Pointer || a.kind() == CXType_MemberPointer) &&
            (b.kind() == CXType_Pointer || b.kind() == CXType_MemberPointer));
}
Effects Checker::Impl::eval(const Op& op, const Effects& active) const {
    Effects result;
    switch (op.kind) {
    case Kind::group:
        for (auto& ch : op.parts) mergeEffects(result, eval(ch, active));
        if (!op.text.empty()) return prepend(std::move(result), {op.at, op.text});
        break;
    case Kind::emit:
        insert(result, {op.type, false, {{op.at, "throw " + typeName(op.type)}}, true});
        break;
    case Kind::unknown:
        insert(result, {Type{}, false, {{op.at, op.text}}});
        break;
    case Kind::externalCall:
        if (options_->externalMode != ExternalMode::ignore)
            insert(result, {Type{}, false, {{op.at, "potentially throwing external operation: " + op.text}}, false, true});
        break;
    case Kind::rethrow:
        if (!active.empty()) return prepend(active, {op.at, op.text});
        insert(result, {Type{}, false, {{op.at, "rethrow with no locally known active exception"}}});
        break;
    case Kind::call: {
        auto it = functions_.find(op.text);
        const auto& target = it != functions_.end() ? it->second : external_.at(op.text);
        const auto& label = target.label;
        const auto& site = target.at;
        const auto& contract = target.contract;
        if (contract.nothrow) break;
        bool knownBody = !op.dynamic && it != functions_.end() && !it->second.bodies.empty();
        if (knownBody) {
            if (auto summary = summaries_.find(op.text); summary != summaries_.end()) result = summary->second;
        }
        // Callers also depend on the public upper bound, including across TU
        // boundaries and when today's implementation happens to throw less.
        for (auto t : contract.allowed)
            insert(result, {t, hasSubtypes(t), {{site, label + " declares " + typeName(t)}}});
        if (!knownBody && contract.allowed.empty()) {
            insert(result, {Type{}, false, {{site, label + " has no usable exception contract or body"}}});
        }
        return prepend(std::move(result), {op.at, (op.dynamic ? "virtual call to " : "call to ") + label});
    }
    case Kind::attempt: {
        auto pending = eval(op.parts.front(), active);
        for (size_t i = 1; i < op.parts.size(); ++i) {
            auto& handler = op.parts[i];
            Effects caught, remainder;
            for (const auto& [key, e] : pending) {
                if (handler.type.kind() == CXType_Invalid ||
                    (e.type.kind() != CXType_Invalid && types_.catches(handler.type, e.type))) {
                    insert(caught, e);
                } else {
                    insert(remainder, e);
                    if (e.type.kind() == CXType_Invalid ||
                        (e.family && (types_.catches(e.type, handler.type) || possibleOverlap(e.type, handler.type))))
                        insert(caught, {bare(handler.type), hasSubtypes(handler.type), e.trace});
                }
            }
            if (!caught.empty()) mergeEffects(result, eval(handler, caught));
            pending = std::move(remainder);
        }
        mergeEffects(result, std::move(pending));
        break;
    }
    }
    return result;
}
namespace {
constexpr size_t unassigned = static_cast<size_t>(-1);
struct CallNode {
    const string* key;
    const Function* fn;
    vector<size_t> callees, callers;
    size_t component = unassigned;
    size_t remainingCallers = 0;
};

vector<CallNode> buildCallGraph(const std::map<string, Function>& functions) {
    vector<CallNode> graph;
    graph.reserve(functions.size());
    std::unordered_map<std::string_view, size_t> ids;
    for (const auto& [key, fn] : functions) {
        ids.emplace(key, graph.size());
        graph.push_back({&key, &fn, {}, {}});
    }
    vector<size_t> lastCaller(graph.size(), unassigned);
    vector<const Op*> stack;
    for (size_t id = 0; id < graph.size(); ++id) {
        auto& node = graph[id];
        for (const auto& op : node.fn->bodies) stack.push_back(&op);
        while (!stack.empty()) {
            auto op = stack.back();
            stack.pop_back();
            for (const auto& part : op->parts) stack.push_back(&part);
            if (op->kind != Kind::call || op->dynamic) continue;
            auto found = ids.find(op->text);
            if (found == ids.end()) continue;
            auto callee = found->second;
            auto& target = graph[callee];
            if (lastCaller[callee] == id || target.fn->bodies.empty() || target.fn->contract.nothrow) continue;
            lastCaller[callee] = id;
            node.callees.push_back(callee);
            target.callers.push_back(id);
            ++target.remainingCallers;
        }
    }
    return graph;
}

// Iterative Kosaraju passes. Returning components in callee-first order keeps
// recursion local without recursively traversing the C++ program's call stack.
vector<vector<size_t>> dependencyOrder(vector<CallNode>& graph) {
    vector<bool> seen(graph.size());
    vector<size_t> finish;
    vector<std::pair<size_t, size_t>> stack;
    for (size_t root = 0; root < graph.size(); ++root) {
        if (seen[root]) continue;
        seen[root] = true;
        stack.emplace_back(root, 0);
        while (!stack.empty()) {
            auto& [id, next] = stack.back();
            if (next == graph[id].callees.size()) {
                finish.push_back(id);
                stack.pop_back();
            } else {
                auto child = graph[id].callees[next++];
                if (!seen[child]) {
                    seen[child] = true;
                    stack.emplace_back(child, 0);
                }
            }
        }
    }
    vector<vector<size_t>> components;
    for (auto it = finish.rbegin(); it != finish.rend(); ++it) {
        if (graph[*it].component != unassigned) continue;
        size_t group = components.size();
        auto& members = components.emplace_back();
        members.push_back(*it);
        graph[*it].component = group;
        for (size_t i = 0; i < members.size(); ++i) {
            for (auto predecessor : graph[members[i]].callers) {
                if (graph[predecessor].component != unassigned) continue;
                graph[predecessor].component = group;
                members.push_back(predecessor);
            }
        }
    }
    std::reverse(components.begin(), components.end());
    return components;
}
}

void Checker::Impl::run() {
    for (auto& pattern : templateBodies_) {
        if (usedPatterns_.contains(pattern)) continue;
        const auto& fn = functions_.at(pattern);
        if (fn.contract.present)
            diagnostics.insert({fn.at, "EX006", fn.label + ": no concrete template instantiation analyzed", {}});
    }
    auto covers = [&](const Contract& c, Type t) {
        return !c.nothrow && std::any_of(c.allowed.begin(), c.allowed.end(),
                                         [&](Type h) { return types_.catches(h, t); });
    };
    auto diagnose = [&](const string& key, const Function& fn) {
        // Redeclarations and bodies from all translation units have been merged.
        // Unannotated functions contribute effects to checked callers.
        if (!fn.contract.present) {
            if (options_->warnings.missingContractEnabled())
                diagnostics.insert({fn.at, "EX001", fn.label + " needs explicit noexcept or EXCHECK(...)", {}});
            return;
        }
        std::map<string, Effect> missing;
        for (auto& [kind, e] : summaries_[key]) {
            if (e.externalUnknown) {
                if (!fn.suppressExternal && !options_->suppressExternal)
                    diagnostics.insert({fn.at, "EX007", fn.label +
                        ": an external exception of unknown type can escape. Handle it with catch (...)", e.trace});
            } else if (e.type.kind() == CXType_Invalid)
                diagnostics.insert({fn.at, "EX003", fn.label + ": escaping exception type is unknown", e.trace});
            else if (!covers(fn.contract, e.type)) {
                auto id = typeKey(bare(e.type));
                if (!missing.contains(id) || better(e, missing.at(id))) missing[id] = e;
            }
        }
        for (auto& [id, e] : missing) {
            auto msg = fn.contract.nothrow ? " can reach its noexcept boundary with " : " does not cover ";
            diagnostics.insert({fn.at, "EX002", fn.label + msg + typeName(e.type), e.trace});
        }
        for (auto& base : fn.bases) {
            const auto& target = external_.at(base);
            const auto& contract = functions_.contains(base) ? functions_.at(base).contract : target.contract;
            if (!contract.present) continue;
            for (auto t : fn.contract.allowed)
                if (!covers(contract, t))
                    diagnostics.insert({fn.at, "EX005", fn.label + " widens its base contract with " + typeName(t),
                                        {{target.at, "overridden declaration " + target.label}}});
        }
    };

    // Dependents outside a recursive component only need to run once, after
    // all callees have converged. Dense node IDs avoid copying USRs per edge.
    auto graph = buildCallGraph(functions_);
    auto components = dependencyOrder(graph);
    vector<bool> queued(graph.size());
    std::deque<size_t> work;
    for (const auto& component : components) {
        work.insert(work.end(), component.begin(), component.end());
        for (auto id : component) queued[id] = true;
        while (!work.empty()) {
            auto id = work.front();
            work.pop_front();
            queued[id] = false;
            const auto& node = graph[id];
            Effects effects;
            for (const auto& op : node.fn->bodies) mergeEffects(effects, eval(op, {}));
            auto& current = summaries_[*node.key];
            if (same(effects, current)) continue;
            current = std::move(effects);
            for (auto caller : node.callers) {
                if (graph[caller].component == node.component && !queued[caller]) {
                    queued[caller] = true;
                    work.push_back(caller);
                }
            }
        }
        for (auto id : component) diagnose(*graph[id].key, *graph[id].fn);
        for (auto id : component) {
            if (graph[id].callers.empty()) summaries_.erase(*graph[id].key);
            for (auto callee : graph[id].callees) {
                auto& node = graph[callee];
                if (--node.remainingCallers == 0) summaries_.erase(*node.key);
            }
        }
    }
}
}
