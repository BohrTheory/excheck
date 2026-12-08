#include "model.hpp"

#include <algorithm>

namespace xc {
// A definition in a shared header can have different effects in two compile
// commands (macro expansion, overload resolution, internal linkage).
static bool sameBody(const Op& a, const Op& b) {
    return a.kind == b.kind && a.dynamic == b.dynamic && a.at == b.at &&
           a.text == b.text && typeKey(a.type) == typeKey(b.type) &&
           a.parts.size() == b.parts.size() &&
           std::equal(a.parts.begin(), a.parts.end(), b.parts.begin(), sameBody);
}

void Checker::Impl::merge(Impl&& unit) {
    types_.merge(std::move(unit.types_));
    diagnostics.merge(unit.diagnostics);
    usedPatterns_.merge(unit.usedPatterns_);
    templateBodies_.merge(unit.templateBodies_);
    // Transfer unique entries directly. For duplicate USRs keep the same
    // input-order declaration checks as the single-TU frontend.
    functions_.merge(unit.functions_);
    for (auto& [id, source] : unit.functions_) {
        auto& fn = declare(id, source.label, source.at, source.contract);
        fn.suppressExternal |= source.suppressExternal;
        fn.bases.merge(source.bases);
        for (auto& body : source.bodies) {
            bool duplicate = std::any_of(fn.bodies.begin(), fn.bodies.end(),
                                         [&](const auto& seen) { return sameBody(seen, body); });
            if (!duplicate) fn.bodies.push_back(std::move(body));
        }
    }
    external_.merge(unit.external_);
    for (auto& [id, declaration] : unit.external_)
        external_.at(id) = std::move(declaration);
}
}
