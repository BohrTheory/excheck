#pragma once

namespace excheck::detail {
template<class First, class... Others> struct exception_types {};
}

#if defined(__clang__)
#define EXC_THROWS(...) \
    __attribute__((annotate("excheck.throws", ::excheck::detail::exception_types<__VA_ARGS__>{})))
#else
#define EXC_THROWS(...)
#endif
