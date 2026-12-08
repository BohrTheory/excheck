#include "model.hpp"
#include "excheck/scope.hpp"

#include <algorithm>

namespace xc {
static Op makeOp(Kind kind, Location at, string text = {}) {
    Op op;
    op.kind = kind;
    op.at = std::move(at);
    op.text = std::move(text);
    return op;
}
// Only operations that can contribute to an escaping exception belong in IR.
static void append(Op& parent, Op child) {
    if (child.kind == Kind::group) {
        if (child.parts.empty()) return;
        if (child.text.empty() && child.parts.size() == 1) {
            parent.parts.push_back(std::move(child.parts.front()));
            return;
        }
    }
    parent.parts.push_back(std::move(child));
}
static bool record(CXCursorKind k) {
    return k == CXCursor_StructDecl || k == CXCursor_ClassDecl || k == CXCursor_UnionDecl;
}
static bool insideTemplate(CXCursor c) {
    for (; !clang_Cursor_isNull(c); c = clang_getCursorSemanticParent(c))
        if (c.kind == CXCursor_ClassTemplate || c.kind == CXCursor_FunctionTemplate ||
            c.kind == CXCursor_ClassTemplatePartialSpecialization) return true;
    return false;
}
bool Checker::Impl::owned(CXCursor c) const {
    if (clang_Location_isInSystemHeader(clang_getCursorLocation(c))) return false;
    return inProject(location(c).file, options_->root, options_->externalDirs);
}
void Checker::Impl::index(CXCursor tu) {
    for (auto c : children(tu)) collect(c);
    // Finish all work that needs libclang cursors while this TU is alive.
    while (!pendingBodies_.empty()) {
        auto body = pendingBodies_.extract(pendingBodies_.begin());
        recordFunction(body.mapped());
    }
    // Own call targets are already represented in functions_. Keep the
    // original override declaration for its diagnostic note as well.
    std::set<string> overridden;
    for (const auto& [id, fn] : functions_) overridden.insert(fn.bases.begin(), fn.bases.end());
    for (const auto& [id, cursor] : referenced_) {
        auto own = functions_.find(id);
        if (own != functions_.end() && !overridden.contains(id)) continue;
        auto& target = external_[id];
        target.label = name(cursor);
        target.at = location(cursor);
        if (own != functions_.end()) target.contract = own->second.contract;
        else if (owned(cursor)) target.contract = contractOf(cursor);
        else {
            target.contract.nothrow = nonthrowing(clang_getCursorType(cursor));
            target.contract.present = target.contract.nothrow;
        }
    }
    referenced_.clear();
    scheduledBodies_.clear();
    types_.finishTU();
    suppressions_.clear();
}
void Checker::Impl::collect(CXCursor c) {
    if (!owned(c)) return;
    if (functionKind(c.kind)) {
        if (!clang_CXXMethod_isDeleted(c)) recordFunction(c);
        return;
    }
    if (record(c.kind)) types_.remember(c);
    if (c.kind == CXCursor_LambdaExpr) { lower(c); return; }
    if (record(c.kind) || c.kind == CXCursor_Namespace || c.kind == CXCursor_LinkageSpec ||
        c.kind == CXCursor_UnexposedDecl || c.kind == CXCursor_ClassTemplate ||
        c.kind == CXCursor_ClassTemplatePartialSpecialization || c.kind == CXCursor_FriendDecl ||
        c.kind == CXCursor_VarDecl || clang_isExpression(c.kind))
        for (auto ch : children(c)) collect(ch);
}
// Destructors and defaulted special members can have an implicit nonthrowing
// type. Look only at the declarator, outside parameters and the function body.
static bool spellsNoexcept(CXCursor c) {
    int depth = 0;
    bool afterParams = false;
    for (const auto& tok : tokens(c)) {
        if (depth == 0 && (tok == "{" || tok == "=" || tok == "try")) break;
        if (depth == 0 && afterParams && tok == "noexcept") return true;
        if (tok == "(") ++depth;
        if (tok == ")" && --depth == 0) afterParams = true;
    }
    return false;
}
Contract Checker::Impl::contractOf(CXCursor c) {
    Contract result;
    result.nothrow = nonthrowing(clang_getCursorType(c));
    result.present = result.nothrow;
    if (result.nothrow && (c.kind == CXCursor_Destructor || clang_CXXMethod_isDefaulted(c)))
        result.present = spellsNoexcept(c);
    for (auto attr : children(c)) {
        if (attr.kind != CXCursor_AnnotateAttr || spelling(attr) != "excheck.throws") continue;
        result.present = true;
        for (auto expr : children(attr)) {
            auto pack = clang_getCursorType(expr);
            int count = clang_Type_getNumTemplateArguments(pack);
            for (int i = 0; i < count; ++i) {
                auto t = clang_Type_getTemplateArgumentAsType(pack, i);
                if (t.kind != CXType_Invalid) result.allowed.push_back(types_.freeze(t));
            }
        }
    }
    return result;
}
static bool sameContract(const Contract& a, const Contract& b) {
    if (a.nothrow != b.nothrow) return false;
    if (std::equal(a.allowed.begin(), a.allowed.end(), b.allowed.begin(), b.allowed.end(),
                   [](const auto& x, const auto& y) { return typeKey(x) == typeKey(y); })) return true;
    // Equivalent redeclarations may list types in a different order or repeat one.
    std::set<string> left, right;
    for (const auto& t : a.allowed) left.insert(typeKey(t));
    for (const auto& t : b.allowed) right.insert(typeKey(t));
    return left == right;
}
Function& Checker::Impl::declare(const string& id, const string& label, const Location& at, const Contract& contract) {
    auto [it, fresh] = functions_.try_emplace(id);
    auto& fn = it->second;
    if (fresh) {
        fn.label = label;
        fn.at = at;
        fn.contract = contract;
    } else if (contract.present && fn.contract.present && !sameContract(fn.contract, contract)) {
        diagnostics.insert({at, "EX004", "conflicting contracts for " + label,
                            {{fn.at, "previous contract for " + label}}});
    } else if (!fn.contract.present && contract.present) {
        fn.contract = contract;
        fn.at = at;
    }
    return fn;
}
void Checker::Impl::recordFunction(CXCursor c) {
    if (!owned(c)) return;
    const auto at = location(c);
    const auto id = usr(c), label = name(c);
    auto contract = contractOf(c);
    const bool templatePattern = insideTemplate(c);
    // The canonical type folds noexcept(true/false). A remaining computed
    // specification depends on template arguments and is checked at instantiation.
    if (templatePattern && clang_getExceptionSpecificationType(clang_getCanonicalType(clang_getCursorType(c))) ==
                               CXCursor_ExceptionSpecificationKind_ComputedNoexcept)
        contract.present = true;
    if (contract.nothrow && !contract.allowed.empty())
        diagnostics.insert({at, "EX004", label + " has both a nonthrowing type and a throws list", {}});
    for (const auto& t : contract.allowed) {
        if (t.invalidContractEntry())
            diagnostics.insert({at, "EX004", "invalid contract entry " + t.spelling(), {}});
    }
    auto& fn = declare(id, label, at, contract);
    if (options_->externalMode != ExternalMode::ignore && !options_->suppressExternal)
        fn.suppressExternal |= suppressions_.externalFor(c);
    if (c.kind == CXCursor_CXXMethod || c.kind == CXCursor_Destructor) {
        CXCursor* bases{};
        unsigned count{};
        clang_getOverriddenCursors(c, &bases, &count);
        for (unsigned i = 0; i < count; ++i) {
            auto key = usr(bases[i]);
            fn.bases.insert(key);
            referenced_[key] = bases[i];
        }
        clang_disposeOverriddenCursors(bases);
    }
    if (clang_isCursorDefinition(c)) {
        if (templatePattern) {
            templateBodies_.insert(id);
        } else if (clang_CXXMethod_isDefaulted(c)) {
            if (!contract.nothrow)
                fn.bodies.push_back(makeOp(Kind::unknown, at, "defaulted potentially throwing special member"));
        } else {
            fn.bodies.push_back(body(c));
        }
    }
}
static bool standardTemplateInstance(CXCursor decl) {
    if (!clang_Location_isInSystemHeader(clang_getCursorLocation(decl))) return false;
    auto pattern = clang_getCursorDefinition(clang_getSpecializedCursorTemplate(decl));
    if (pattern.kind != CXCursor_ClassTemplate ||
        !clang_equalLocations(clang_getCursorLocation(decl), clang_getCursorLocation(pattern))) return false;
    for (auto p = clang_getCursorSemanticParent(pattern); !clang_Cursor_isNull(p); p = clang_getCursorSemanticParent(p))
        if (p.kind == CXCursor_Namespace && clang_getCursorSemanticParent(p).kind == CXCursor_TranslationUnit)
            return spelling(p) == "std";
    return false;
}
Op Checker::Impl::call(CXCursor target, CXCursor site) {
    if (!functionKind(target.kind))
        return makeOp(Kind::unknown, location(site), "unresolved call");
    if (!owned(target)) {
        if (options_->externalMode == ExternalMode::ignore || nonthrowing(clang_getCursorType(target))) return {};
        if (target.kind == CXCursor_Destructor && standardTemplateInstance(clang_getCursorSemanticParent(target))) return {};
        return makeOp(Kind::externalCall, location(site), name(target));
    }
    auto key = usr(target);
    if (key.empty()) return makeOp(Kind::unknown, location(site), "unresolved call");
    auto pattern = clang_getSpecializedCursorTemplate(target);
    if (!clang_Cursor_isNull(pattern)) {
        auto def = clang_getCursorDefinition(target);
        if (!clang_Cursor_isNull(def) && owned(def)) {
            usedPatterns_.insert(usr(pattern));
            if (scheduledBodies_.insert(key).second) pendingBodies_[key] = def;
        }
    }
    if (nonthrowing(clang_getCursorType(target))) return {};
    referenced_[key] = target;
    auto op = makeOp(Kind::call, location(site), key);
    op.dynamic = site.kind == CXCursor_CallExpr && clang_Cursor_isDynamicCall(site);
    return op;
}
// An instantiated class template may have no member cursors in libclang.
// The primary declaration still exposes unconditional special-member specs.
static vector<CXCursor> externalMembers(CXCursor decl, vector<CXCursor> members) {
    if (!members.empty()) return members;
    auto pattern = clang_getSpecializedCursorTemplate(decl);
    auto definition = clang_getCursorDefinition(pattern);
    if (!clang_Cursor_isNull(definition)) return children(definition);
    return members;
}
Op Checker::Impl::implicitInit(CXType t, CXCursor site, const string& context) {
    auto decl = types_.definition(t);
    auto named = clang_getTypeDeclaration(t);
    if (clang_Cursor_isNull(named) || owned(named))
        return makeOp(Kind::unknown, location(site), context + typeName(t));
    if (options_->externalMode == ExternalMode::ignore) return {};
    if (clang_Cursor_isNull(decl)) return makeOp(Kind::externalCall, location(site), context + typeName(t));
    auto members = externalMembers(decl, children(decl));
    bool hasConstructor = false, implicitMayThrow = false;
    for (auto m : members) {
        hasConstructor |= m.kind == CXCursor_Constructor;
        if (m.kind == CXCursor_CXXBaseSpecifier || m.kind == CXCursor_FieldDecl) {
            auto field = clang_getCanonicalType(clang_getCursorType(m));
            implicitMayThrow |= !clang_isPODType(field);
            for (auto ch : children(m))
                if (clang_isExpression(ch.kind)) implicitMayThrow = true;
        }
        if (m.kind != CXCursor_Constructor || !clang_CXXConstructor_isDefaultConstructor(m)) continue;
        if (!nonthrowing(clang_getCursorType(m))) break;
        // A constructor callable with no arguments may run default arguments
        // at the call site. libclang omitted the entire construction here.
        if (clang_Cursor_getNumArguments(m) == 0) return {};
        break;
    }
    if (!hasConstructor && !implicitMayThrow && clang_Cursor_isNull(clang_getSpecializedCursorTemplate(decl))) return {};
    return makeOp(Kind::externalCall, location(site), context + typeName(t));
}
Op Checker::Impl::cleanup(CXType t, CXCursor site) {
    t = clang_getCanonicalType(t);
    if (auto element = clang_getArrayElementType(t); element.kind != CXType_Invalid)
        return cleanup(element, site);
    if (t.kind != CXType_Record || clang_isPODType(t)) return {};
    auto decl = types_.definition(t);
    auto named = clang_getTypeDeclaration(t);
    bool foreign = !clang_Cursor_isNull(named) && !owned(named);
    if (foreign && options_->externalMode == ExternalMode::ignore) return {};
    if (clang_Cursor_isNull(decl))
        return makeOp(foreign ? Kind::externalCall : Kind::unknown, location(site), "unknown destructor of " + typeName(t));
    auto members = children(decl);
    if (foreign && members.empty()) {
        // [res.on.exception.handling]/3. libclang can omit all instantiated
        // members, e.g. std::basic_string's implicitly nonthrowing destructor.
        // The source comparison excludes specializations written by consumers.
        if (standardTemplateInstance(decl)) return {};
        for (auto m : externalMembers(decl, {})) {
            if (m.kind != CXCursor_Destructor) continue;
            if (nonthrowing(clang_getCursorType(m))) return {};
            return makeOp(Kind::externalCall, location(site), "destructor of " + typeName(t));
        }
        if (!clang_Cursor_isNull(clang_getSpecializedCursorTemplate(decl)))
            return makeOp(Kind::externalCall, location(site), "implicit destructor of " + typeName(t));
    }
    for (auto m : members) {
        if (m.kind != CXCursor_Destructor) continue;
        auto dtor = call(m, site);
        dtor.dynamic = false;
        return dtor;
    }
    Op result;
    for (auto m : members) {
        if (m.kind != CXCursor_FieldDecl && m.kind != CXCursor_CXXBaseSpecifier) continue;
        auto destruction = cleanup(clang_getCursorType(m), site);
        if (foreign && (destruction.kind != Kind::group || !destruction.parts.empty()))
            return makeOp(Kind::externalCall, location(site), "implicit destructor of " + typeName(t));
        append(result, std::move(destruction));
    }
    return result;
}
// Default expressions are evaluated by the caller, even on a noexcept
// callee. Keep project calls in these expressions in the project graph. An
// operation authored in a foreign header has no project throw contract.
Op Checker::Impl::initializer(CXCursor expr, CXCursor site, string label) {
    auto group = makeOp(Kind::group, location(site), std::move(label));
    auto value = lower(expr);
    if (!owned(expr)) {
        vector<Op*> work{&value};
        while (!work.empty()) {
            auto* op = work.back();
            work.pop_back();
            if (op->kind == Kind::emit || op->kind == Kind::unknown || op->kind == Kind::rethrow) {
                if (options_->externalMode == ExternalMode::ignore) {
                    *op = {};
                    continue;
                }
                op->kind = Kind::externalCall;
                op->text = group.text;
            }
            if (op->kind == Kind::externalCall) op->at = group.at;
            for (auto& ch : op->parts) work.push_back(&ch);
        }
    }
    append(group, std::move(value));
    return group;
}
static bool endsHandler(CXCursor c) {
    if (c.kind == CXCursor_CXXThrowExpr || c.kind == CXCursor_ReturnStmt) return true;
    if (c.kind == CXCursor_CompoundStmt) {
        auto items = children(c);
        return !items.empty() && endsHandler(items.back());
    }
    return false;
}
Op Checker::Impl::body(CXCursor c) {
    Op initial, statements;
    CXCursor functionTry = clang_getNullCursor();
    std::set<string> initialized;
    for (auto ch : children(c)) {
        if (ch.kind == CXCursor_CompoundStmt) statements = lower(ch);
        else if (ch.kind == CXCursor_CXXTryStmt) functionTry = ch;
        else if (ch.kind == CXCursor_ParmDecl)
            append(initial, cleanup(clang_getCursorType(ch), ch));
        else if (c.kind == CXCursor_Constructor) {
            if (ch.kind == CXCursor_MemberRef) initialized.insert(usr(clang_getCursorReferenced(ch)));
            if (clang_isExpression(ch.kind)) append(initial, lower(ch));
        }
    }
    if (c.kind == CXCursor_Constructor || c.kind == CXCursor_Destructor) {
        for (auto m : children(clang_getCursorSemanticParent(c))) {
            if (m.kind != CXCursor_CXXBaseSpecifier && m.kind != CXCursor_FieldDecl) continue;
            if (c.kind == CXCursor_Destructor) {
                append(initial, cleanup(clang_getCursorType(m), c));
            } else if (!initialized.contains(usr(m))) {
                bool hasInit = false;
                for (auto expr : children(m)) {
                    if (m.kind == CXCursor_FieldDecl && clang_isExpression(expr.kind)) {
                        append(initial, lower(expr));
                        hasInit = true;
                    }
                }
                auto t = bare(clang_getCursorType(m));
                if (!hasInit && (t.kind == CXType_Record || m.kind == CXCursor_CXXBaseSpecifier) &&
                    !clang_isPODType(t))
                    append(initial, implicitInit(t, c, "implicit initialization of "));
            }
        }
    }
    if (!clang_Cursor_isNull(functionTry)) {
        auto attempt = lower(functionTry);
        append(attempt.parts.front(), std::move(initial));
        if (c.kind == CXCursor_Constructor || c.kind == CXCursor_Destructor) {
            const auto parts = children(functionTry);
            for (size_t i = 1; i < parts.size(); ++i)
                if (!endsHandler(children(parts[i]).back()))
                    append(attempt.parts[i], makeOp(Kind::rethrow, location(parts[i]), "implicit rethrow"));
        }
        return attempt;
    }
    append(initial, std::move(statements));
    return initial;
}
Op Checker::Impl::lower(CXCursor c) {
    Op result;
    const auto k = c.kind;
    // Declarative children and unevaluated operands cannot throw at this site.
    if (functionKind(k) || k == CXCursor_StaticAssert || k == CXCursor_TypeAliasDecl ||
        k == CXCursor_TypedefDecl || k == CXCursor_UnaryExpr || k == CXCursor_RequiresExpr ||
        k == CXCursor_ConceptSpecializationExpr || clang_isAttribute(k)) return result;
    if (record(k)) { collect(c); return result; }
    auto cs = children(c);
    std::optional<Location> pos;
    auto at = [&]() -> const Location& {
        if (!pos) pos = location(c);
        return *pos;
    };
    if (k == CXCursor_CXXTryStmt) {
        result.kind = Kind::attempt;
        result.parts.push_back(lower(cs.front()));
        for (size_t i = 1; i < cs.size(); ++i) {
            auto h = children(cs[i]);
            auto handler = lower(h.back());
            if (h.front().kind == CXCursor_VarDecl) handler.type = types_.freeze(clang_getCursorType(h.front()));
            result.parts.push_back(std::move(handler));
        }
        return result;
    }
    if (k == CXCursor_LambdaExpr) {
        auto closure = clang_getTypeDeclaration(clang_getCursorType(c));
        for (auto method : children(closure)) {
            if (!functionKind(method.kind) || spelling(method) != "operator()" || !owned(method)) continue;
            auto key = usr(method);
            if (scheduledBodies_.insert(key).second) pendingBodies_[key] = method;
        }
        for (auto ch : cs)
            if (clang_isExpression(ch.kind)) append(result, lower(ch)); // capture initializers
        return result;
    }
    if (k == CXCursor_CXXTypeidExpr) {
        for (auto ch : cs)
            if (clang_isExpression(ch.kind) && bare(clang_getCursorType(ch)).kind == CXType_Record) {
                append(result, lower(ch));
                append(result, makeOp(Kind::unknown, at(), "potentially evaluated typeid"));
            }
        return result;
    }
    if (k == CXCursor_IfStmt && (cs.size() == 2 || cs.size() == 3) && clang_isExpression(cs[0].kind)) {
        auto ev = clang_Cursor_Evaluate(cs[0]);
        if (ev && clang_EvalResult_getKind(ev) == CXEval_Int) {
            bool selected = clang_EvalResult_getAsLongLong(ev) != 0;
            clang_EvalResult_dispose(ev);
            append(result, lower(cs[0]));
            if (selected) append(result, lower(cs[1]));
            else if (cs.size() == 3) append(result, lower(cs[2]));
            return result;
        }
        if (ev) clang_EvalResult_dispose(ev);
    }
    for (auto ch : cs) {
        if (clang_isStatement(ch.kind) || clang_isExpression(ch.kind) || ch.kind == CXCursor_VarDecl || record(ch.kind))
            append(result, lower(ch));
    }
    if (k == CXCursor_CXXThrowExpr) {
        if (cs.empty()) return makeOp(Kind::rethrow, at(), "rethrow");
        auto effect = makeOp(Kind::emit, at());
        effect.type = types_.freeze(bare(clang_getCursorType(cs.back())));
        append(result, std::move(effect));
    } else if (k == CXCursor_CallExpr) {
        auto target = clang_getCursorReferenced(c);
        if (functionKind(target.kind)) {
            append(result, call(target, c));
            for (int i = 0; i < clang_Cursor_getNumArguments(c); ++i) {
                auto arg = clang_Cursor_getArgument(c, i);
                if (!location(arg).file.empty()) continue;
                auto param = clang_Cursor_getArgument(target, i);
                auto key = usr(target) + "/" + std::to_string(i);
                bool found = false;
                if (loweringDefaults_.insert(key).second) {
                    for (auto init : children(param)) {
                        if (!clang_isExpression(init.kind)) continue;
                        append(result, initializer(init, c, "evaluates default argument of " + name(target)));
                        found = true;
                    }
                    loweringDefaults_.erase(key);
                }
                if (!found) {
                    auto kind = owned(target) ? Kind::unknown : Kind::externalCall;
                    if (kind != Kind::externalCall || options_->externalMode != ExternalMode::ignore)
                        append(result, makeOp(kind, at(), "unresolved default argument of " + name(target)));
                }
            }
        } else if (cs.empty() || !nonthrowing(clang_getCursorType(cs.front()))) {
            append(result, makeOp(Kind::unknown, at(), "indirect or unresolved potentially throwing call"));
        }
        if (target.kind == CXCursor_Constructor)
            append(result, cleanup(clang_getCursorType(c), c));
        else if (functionKind(target.kind))
            append(result, cleanup(clang_getCursorResultType(target), c));
    } else if (k == CXCursor_InitListExpr && bare(clang_getCursorType(c)).kind == CXType_Record) {
        // libclang exposes the written elements, but can omit the default
        // member expressions selected for the remaining aggregate elements.
        auto decl = types_.definition(clang_getCursorType(c));
        size_t supplied = 0;
        bool designated = false;
        for (auto ch : cs) {
            if (!clang_isExpression(ch.kind)) continue;
            ++supplied;
            auto first = tokens(ch, 1);
            designated |= !first.empty() && first[0] == ".";
        }
        size_t index = 0;
        for (auto m : children(decl)) {
            if (m.kind != CXCursor_FieldDecl && m.kind != CXCursor_CXXBaseSpecifier) continue;
            if (++index <= supplied && !designated) continue;
            bool hasDefault = false;
            for (auto init : children(m)) {
                if (!clang_isExpression(init.kind)) continue;
                append(result, initializer(init, c, "default member initializer for " + name(m)));
                hasDefault = true;
            }
            auto t = bare(clang_getCursorType(m));
            if (!hasDefault && t.kind == CXType_Record && !clang_isPODType(t))
                append(result, implicitInit(t, c, "implicit aggregate initialization of "));
        }
    } else if (k == CXCursor_CXXForRangeStmt) {
        // libclang exposes the range expression before the loop body but may
        // omit begin/end/increment. Only the hidden iterator operations belong
        // to the range's interface; explicit expressions above retain their effects.
        auto range = cs.size() >= 3 ? bare(clang_getCursorType(cs[cs.size() - 2])) : invalidType;
        if (clang_getArrayElementType(range).kind == CXType_Invalid) {
            auto decl = clang_getTypeDeclaration(range);
            bool externalRange = range.kind == CXType_Record && !clang_Cursor_isNull(decl) && !owned(decl);
            if (!externalRange || options_->externalMode != ExternalMode::ignore)
                append(result, makeOp(externalRange ? Kind::externalCall : Kind::unknown, at(),
                                      "implicit range-for iterator operations"));
        }
    } else if (k == CXCursor_VarDecl) {
        append(result, cleanup(clang_getCursorType(c), c));
    } else if (k == CXCursor_CXXNewExpr || k == CXCursor_CXXDeleteExpr ||
               (k == CXCursor_CXXDynamicCastExpr && bare(clang_getCursorType(c)).kind != CXType_Pointer)) {
        append(result, makeOp(Kind::unknown, at(), "unmodeled " + str(clang_getCursorKindSpelling(k))));
    } else if (k == CXCursor_UnexposedExpr || k == CXCursor_UnexposedStmt) {
        auto first = tokens(c, 1);
        if (!first.empty() && (first[0] == "co_await" || first[0] == "co_yield" || first[0] == "co_return"))
            append(result, makeOp(Kind::unknown, at(), "coroutine suspension or return"));
    }
    return result;
}
}
