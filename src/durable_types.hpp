#pragma once

#include <clang-c/Index.h>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace xc {
struct TypeFacts;
struct TypePool;

// All links in a Type refer to owned semantic facts, never to a libclang TU.
class Type {
public:
    Type() = default;
    CXTypeKind kind() const;
    const std::string& spelling() const;
    bool invalidContractEntry() const;
private:
    explicit Type(std::shared_ptr<const TypeFacts> f) : facts_(std::move(f)) {}
    std::shared_ptr<const TypeFacts> facts_;
    friend class Types;
    friend Type bare(const Type&);
    friend const std::string& typeKey(const Type&);
};

Type bare(const Type&);
const std::string& typeKey(const Type&);
const std::string& typeName(const Type&);

class Types {
public:
    Types();
    void sharePool(const Types& other) { pool_ = other.pool_; }
    Type freeze(CXType);
    void remember(CXCursor record);
    CXCursor definition(CXType) const;
    bool catches(Type handler, Type thrown) const;
    void finishTU();
    void merge(Types&&);
private:
    struct Base { std::string key; bool shared, accessible; };
    struct CursorHash { size_t operator()(CXCursor c) const { return clang_hashCursor(c); } };
    struct CursorEqual {
        bool operator()(CXCursor a, CXCursor b) const { return clang_equalCursors(a, b); }
    };
    void captureBases(CXCursor record);
    bool publicBase(Type base, Type derived) const;
    bool pointerConversion(Type from, Type to, unsigned depth, bool innerMayChange) const;
    std::shared_ptr<TypePool> pool_;
    std::map<std::string, std::vector<Base>> bases_;
    mutable std::unordered_map<std::string, std::unordered_set<std::string>> publicBases_;
    // These three indexing caches are emptied before disposing the TU.
    std::unordered_map<std::string, CXCursor> records_;
    std::unordered_set<CXCursor, CursorHash, CursorEqual> scanned_;
    struct TypeHash {
        size_t operator()(const CXType& t) const {
            return std::hash<void*>{}(t.data[0]) ^ (size_t(t.kind) * 31);
        }
    };
    struct TypeEqual {
        bool operator()(const CXType& a, const CXType& b) const {
            return a.kind == b.kind && a.data[0] == b.data[0] && a.data[1] == b.data[1];
        }
    };
    std::unordered_map<CXType, Type, TypeHash, TypeEqual> frozen_;
};
}
