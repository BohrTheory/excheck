#pragma once

#include <clang-c/Index.h>

#include <unordered_map>
#include <unordered_set>

namespace xc {
// Owned by one TU worker. Offsets identify specific declarations even when
// several declarations share a source line.
class Suppressions {
public:
    bool externalFor(CXCursor function);
    void clear() { starts_.clear(); }
private:
    bool atDeclaration(CXCursor function);
    std::unordered_map<CXFile, std::unordered_set<unsigned>> starts_;
};
}
