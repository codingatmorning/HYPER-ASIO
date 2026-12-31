#pragma once
#include <cstdio>
#include <cstdlib>

inline int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::printf("%s:%d: FAILED: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

#define CHECK_MSG(cond, ...)                                                 \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::printf("%s:%d: FAILED: %s: ", __FILE__, __LINE__, #cond);   \
            std::printf(__VA_ARGS__);                                        \
            std::printf("\n");                                               \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

inline int testResult(const char* name) {
    std::printf("%s: %s\n", name, g_failures ? "FAILED" : "ok");
    return g_failures ? 1 : 0;
}
