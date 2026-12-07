#include <excheck/throws.hpp>

struct IoError {};
struct DiskFull : IoError {};
struct ParseError {};

EXCHECK(IoError, ParseError)
void decode(bool full) {
    if (full) throw DiskFull{};
    throw ParseError{};
}

EXCHECK(IoError)
void load(bool full) {
    decode(full);
}

void reset() noexcept {
    try { load(false); }
    catch (...) {}
}
