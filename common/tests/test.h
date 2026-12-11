// Minimal test harness (no external dependency, builds anywhere the library builds).
#pragma once
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace swagtest {
struct Case {
    const char* name;
    std::function<void()> fn;
};
std::vector<Case>& registry();
extern int failures;
struct Reg {
    Reg(const char* n, std::function<void()> f) { registry().push_back({n, std::move(f)}); }
};
}  // namespace swagtest

#define TEST(name)                                                   \
    static void test_##name();                                       \
    static swagtest::Reg reg_##name(#name, test_##name);             \
    static void test_##name()

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
            ++swagtest::failures;                                                         \
        }                                                                                 \
    } while (0)

#define REQUIRE(cond)                                                                     \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "  FAIL %s:%d: %s (fatal)\n", __FILE__, __LINE__, #cond); \
            ++swagtest::failures;                                                         \
            return;                                                                       \
        }                                                                                 \
    } while (0)
