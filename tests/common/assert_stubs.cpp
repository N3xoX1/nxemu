#include <cstdio>
#include <cstdlib>

#include "common/asserts.h"

void assert_fail_impl(const char * file, uint32_t line, const char *, const char * message) {
    std::fprintf(stderr, "assertion failed %s:%u: %s\n", file, line, message);
    std::abort();
}

[[noreturn]] void unreachable_impl(const char * file, uint32_t line, const char *, const char * message) {
    std::fprintf(stderr, "unreachable %s:%u: %s\n", file, line, message);
    std::abort();
}
