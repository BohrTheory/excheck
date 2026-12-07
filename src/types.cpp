#include "model.hpp"

#include <algorithm>
#include <functional>
#include <mutex>
#include <unordered_map>

namespace xc {
string str(CXString value) {
    const char* data = clang_getCString(value);
    string out = data ? data : "";
    clang_disposeString(value);
    return out;
}
string spelling(CXCursor c) { return str(clang_getCursorSpelling(c)); }
string usr(CXCursor c) {
    c = clang_getCanonicalCursor(c);
    auto key = str(clang_getCursorUSR(c));
    if (key.empty()) return key;
    auto linkage = clang_getCursorLinkage(c);
    if (linkage == CXLinkage_Internal || linkage == CXLinkage_UniqueExternal)
        key += "@tu:" + str(clang_getTranslationUnitSpelling(clang_Cursor_getTranslationUnit(c)));
    else if (linkage == CXLinkage_NoLinkage)
        key += "@file:" + location(c).file;
    return key;
}
string name(CXCursor c) {
    string result = spelling(c);
    for (auto p = clang_getCursorSemanticParent(c);
         !clang_Cursor_isNull(p) && p.kind != CXCursor_TranslationUnit;
         p = clang_getCursorSemanticParent(p)) {
        auto prefix = spelling(p);
        if (!prefix.empty()) result = prefix + "::" + result;
    }
    return result;
}
static thread_local std::unordered_map<CXFile, string> filePaths;
Location location(CXCursor cursor) {
    CXFile f{};
    Location result;
    clang_getExpansionLocation(clang_getCursorLocation(cursor), &f, &result.line, &result.column, nullptr);
    if (f) {
        auto [it, fresh] = filePaths.try_emplace(f);
        if (fresh) {
            auto path = str(clang_File_tryGetRealPathName(f));
            if (path.empty()) path = str(clang_getFileName(f));
            it->second = fs::weakly_canonical(fs::absolute(path)).string();
        }
        result.file = it->second;
    }
    return result;
}
vector<CXCursor> children(CXCursor c) {
    vector<CXCursor> result;
    clang_visitChildren(c, [](CXCursor child, CXCursor, CXClientData data) {
        static_cast<vector<CXCursor>*>(data)->push_back(child);
        return CXChildVisit_Continue;
    }, &result);
    return result;
}
vector<string> tokens(CXCursor c, unsigned limit) {
    auto tu = clang_Cursor_getTranslationUnit(c);
    CXToken* data{};
    unsigned count{};
    auto extent = clang_getCursorExtent(c);
    // Looking at the first token of an expression must not tokenize its body.
    if (limit == 1 && !clang_Range_isNull(extent) &&
        !clang_equalLocations(clang_getRangeStart(extent), clang_getRangeEnd(extent))) {
        data = clang_getToken(tu, clang_getRangeStart(extent));
        if (data) count = 1;
    }
    if (!data) clang_tokenize(tu, extent, &data, &count);
    vector<string> result;
    for (unsigned i = 0; i < (limit ? std::min(limit, count) : count); ++i) {
        if (clang_getTokenKind(data[i]) != CXToken_Comment)
            result.push_back(str(clang_getTokenSpelling(tu, data[i])));
    }
    clang_disposeTokens(tu, data, count);
    return result;
}
bool functionKind(CXCursorKind k) {
    return k == CXCursor_FunctionDecl || k == CXCursor_CXXMethod || k == CXCursor_Constructor ||
           k == CXCursor_Destructor || k == CXCursor_ConversionFunction || k == CXCursor_FunctionTemplate;
}
bool nonthrowing(CXType t) {
    t = clang_getCanonicalType(t);
    if (t.kind == CXType_Pointer || t.kind == CXType_MemberPointer) t = clang_getPointeeType(t);
    auto spec = clang_getExceptionSpecificationType(t);
    return spec == CXCursor_ExceptionSpecificationKind_BasicNoexcept ||
           spec == CXCursor_ExceptionSpecificationKind_DynamicNone ||
           spec == CXCursor_ExceptionSpecificationKind_NoThrow;
}
CXType bare(CXType t) {
    if (t.kind == CXType_Invalid) return invalidType;
    return clang_getUnqualifiedType(clang_getCanonicalType(clang_getNonReferenceType(t)));
}
string typeName(CXType t) { return str(clang_getTypeSpelling(bare(t))); }
static bool pointer(CXType t) { return t.kind == CXType_Pointer || t.kind == CXType_MemberPointer; }
static unsigned cv(CXType t) {
    return clang_isConstQualifiedType(t) | (clang_isVolatileQualifiedType(t) << 1);
}
string typeKey(CXType t) {
    if (t.kind == CXType_Invalid) return "?";
    t = clang_getCanonicalType(t);
    string suffix = "@" + std::to_string(cv(t));
    if (pointer(t)) {
        string owner = t.kind == CXType_MemberPointer ? typeKey(clang_Type_getClassType(t)) : "";
        return owner + "*" + typeKey(clang_getPointeeType(t)) + suffix;
    }
    if (t.kind == CXType_Record || t.kind == CXType_Enum) {
        auto key = usr(clang_getTypeDeclaration(t));
        if (!key.empty()) return key + suffix;
    }
    return str(clang_getTypeSpelling(t)) + suffix;
}
struct TypeFacts {
    string key, spelling;
    CXTypeKind kind{};
    unsigned cv{};
    bool nothrow{}, invalidEntry{};
    Type stripped, pointee, owner;
};

struct TypePool {
    std::mutex mutex;
    std::unordered_map<string, std::shared_ptr<const TypeFacts>> entries;
};

Types::Types() : pool_(std::make_shared<TypePool>()) {}
CXTypeKind Type::kind() const { return facts_ ? facts_->kind : CXType_Invalid; }
const string& Type::spelling() const {
    static const string empty;
    return facts_ ? facts_->spelling : empty;
}
bool Type::invalidContractEntry() const { return facts_ && facts_->invalidEntry; }
Type bare(const Type& t) {
    return t.facts_ && t.facts_->stripped.facts_ ? t.facts_->stripped : t;
}
const string& typeKey(const Type& t) {
    static const string unknown = "?";
    return t.facts_ ? t.facts_->key : unknown;
}
const string& typeName(const Type& t) { return bare(t).spelling(); }

Type Types::freeze(CXType raw) {
    if (raw.kind == CXType_Invalid) return {};
    CXType t = clang_getCanonicalType(raw);
    if (const auto it = frozen_.find(t); it != frozen_.end()) return it->second;

    // Capture inheritance even when another worker interned this record from
    // a forward declaration. A header may define its base classes outside root.
    if (t.kind == CXType_Record) captureBases(definition(t));
    Type pointee, owner, stripped;
    if (pointer(t) || t.kind == CXType_LValueReference || t.kind == CXType_RValueReference)
        pointee = freeze(clang_getPointeeType(t));
    if (t.kind == CXType_MemberPointer) owner = freeze(clang_Type_getClassType(t));
    auto normalized = bare(t);
    if (!clang_equalTypes(t, normalized)) stripped = freeze(normalized);

    string key;
    if (t.kind == CXType_LValueReference || t.kind == CXType_RValueReference)
        key = (t.kind == CXType_LValueReference ? "&" : "&&") + typeKey(pointee);
    else key = typeKey(t);
    // clang's printing policy may vary between compile commands. Keep the
    // spelling at the use site deterministic while matching by semantic key.
    auto display = str(clang_getTypeSpelling(t));
    auto poolKey = key + '\0' + display;
    bool nothrow = t.kind == CXType_FunctionProto && nonthrowing(t);
    bool invalid = t.kind == CXType_Void || t.kind == CXType_RValueReference ||
                   t.kind == CXType_FunctionProto || clang_getArrayElementType(t).kind != CXType_Invalid;
    auto quals = cv(t);
    std::lock_guard lock(pool_->mutex);
    auto [slot, fresh] = pool_->entries.try_emplace(std::move(poolKey));
    if (fresh) {
        auto f = std::make_shared<TypeFacts>();
        f->key = std::move(key);
        f->spelling = std::move(display);
        f->kind = t.kind;
        f->cv = quals;
        f->nothrow = nothrow;
        f->invalidEntry = invalid;
        f->pointee = std::move(pointee);
        f->owner = std::move(owner);
        f->stripped = std::move(stripped);
        slot->second = std::move(f);
    }
    Type result(slot->second);
    frozen_.emplace(t, result);
    return result;
}

void Types::captureBases(CXCursor r) {
    if (clang_Cursor_isNull(r) || !scanned_.insert(r).second) return;
    vector<Base> parents;
    for (auto b : children(r)) {
        if (b.kind != CXCursor_CXXBaseSpecifier) continue;
        auto t = bare(clang_getCursorType(b));
        parents.push_back({typeKey(t), bool(clang_isVirtualBase(b)), clang_getCXXAccessSpecifier(b) == CX_CXXPublic});
        captureBases(definition(t));
    }
    if (!parents.empty()) bases_[typeKey(bare(clang_getCursorType(r)))] = std::move(parents);
}
void Types::remember(CXCursor r) {
    if (!clang_isCursorDefinition(r)) return;
    records_[usr(r)] = r;
    captureBases(r);
}
CXCursor Types::definition(CXType t) const {
    auto decl = clang_getTypeDeclaration(bare(t));
    auto def = clang_getCursorDefinition(decl);
    if (!clang_Cursor_isNull(def)) return def;
    auto it = records_.find(usr(decl));
    return it != records_.end() ? it->second : clang_getNullCursor();
}
void Types::finishTU() {
    records_.clear();
    scanned_.clear();
    frozen_.clear();
    filePaths.clear();
}
void Types::merge(Types&& other) {
    bases_.merge(other.bases_);
    publicBases_.clear();
}
bool Types::publicBase(Type base, Type derived) const {
    if (base.kind() != CXType_Record || derived.kind() != CXType_Record) return false;
    const auto& derivedKey = typeKey(derived);
    if (!bases_.contains(derivedKey)) return false;
    auto [slot, fresh] = publicBases_.try_emplace(derivedKey);
    if (fresh) {
        // Store only actual ancestors, not a negative result for every pair
        // of unrelated exception types considered by the global analysis.
        std::map<string, std::map<string, bool>> subobjects;
        std::unordered_set<string> active;
        std::function<void(const string&, const string&, bool)> walk =
            [&](const string& key, const string& path, bool accessible) {
                auto it = bases_.find(key);
                if (it == bases_.end() || !active.insert(key).second) return;
                for (const auto& b : it->second) {
                    auto subobject = b.shared ? "/" + b.key : path + "/" + b.key;
                    bool pub = accessible && b.accessible;
                    auto [seen, first] = subobjects[b.key].try_emplace(subobject, pub);
                    if (!first && (seen->second || !pub)) continue;
                    seen->second = pub;
                    walk(b.key, subobject, pub);
                }
                active.erase(key);
            };
        walk(derivedKey, "", true);
        for (const auto& [key, paths] : subobjects)
            if (paths.size() == 1 && paths.begin()->second) slot->second.insert(key);
    }
    return slot->second.contains(typeKey(base));
}
static bool pointer(Type t) { return t.kind() == CXType_Pointer || t.kind() == CXType_MemberPointer; }
bool Types::pointerConversion(Type from, Type to, unsigned depth, bool innerMayChange) const {
    if (from.kind() != to.kind() || !pointer(to)) return false;
    if (to.kind() == CXType_MemberPointer && typeKey(to.facts_->owner) != typeKey(from.facts_->owner)) return false;
    auto a = from.facts_->pointee, b = to.facts_->pointee;
    if (!a.facts_ || !b.facts_) return false;
    auto cvA = a.facts_->cv, cvB = b.facts_->cv;
    if ((cvA & ~cvB) || (cvA != cvB && !innerMayChange)) return false;
    if (typeKey(bare(a)) == typeKey(bare(b))) return true;
    if (pointer(a) && pointer(b) && pointerConversion(a, b, depth + 1, innerMayChange && (cvB & 1))) return true;
    if (depth != 0) return false;
    if (a.kind() == CXType_FunctionProto && b.kind() == CXType_FunctionProto) {
        auto throwing = typeName(a);
        if (!a.facts_->nothrow || b.facts_->nothrow || !throwing.ends_with(" noexcept")) return false;
        throwing.resize(throwing.size() - string(" noexcept").size());
        return throwing == typeName(b);
    }
    if (to.kind() == CXType_MemberPointer) return false;
    return (b.kind() == CXType_Void && a.kind() != CXType_FunctionProto && a.kind() != CXType_FunctionNoProto) ||
           publicBase(bare(b), bare(a));
}
bool Types::catches(Type handler, Type thrown) const {
    auto h = bare(handler), e = bare(thrown);
    if (typeKey(h) == typeKey(e) || publicBase(h, e)) return true;
    if (!pointer(h)) return false;
    if (handler.kind() == CXType_LValueReference && handler.facts_->pointee.facts_->cv != 1) return false;
    return e.kind() == CXType_NullPtr || pointerConversion(e, h, 0, true);
}
}
