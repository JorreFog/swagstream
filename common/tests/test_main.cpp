#include <chrono>
#include <cstring>

#include "test.h"

namespace swagtest {
std::vector<Case>& registry() {
    static std::vector<Case> r;
    return r;
}
int failures = 0;
}  // namespace swagtest

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int run = 0, failed_cases = 0;
    for (auto& c : swagtest::registry()) {
        if (filter && !std::strstr(c.name, filter)) continue;
        int before = swagtest::failures;
        auto t0 = std::chrono::steady_clock::now();
        c.fn();
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        bool ok = swagtest::failures == before;
        std::printf("[%s] %s (%.1f ms)\n", ok ? " OK " : "FAIL", c.name, ms);
        ++run;
        failed_cases += ok ? 0 : 1;
    }
    std::printf("%d tests, %d failed\n", run, failed_cases);
    return failed_cases ? 1 : 0;
}
