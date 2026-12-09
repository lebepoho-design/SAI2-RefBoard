#pragma once
// Minimal check reporting for the Mac native tests: one PASS/FAIL line per check, exit status 1 on any failure.
#include <cstdio>
static int g_checks = 0, g_failures = 0;
#define CHECK(name, cond)                                                   \
    do {                                                                    \
        ++g_checks;                                                         \
        const bool ok_ = (cond);                                            \
        std::printf("%s %s\n", ok_ ? "PASS" : "FAIL", name);                \
        if (!ok_) ++g_failures;                                             \
    } while (0)
#define DONE() (std::printf("checks=%d failures=%d\n", g_checks, g_failures), g_failures ? 1 : 0)
