// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The checks of the tests: a failed check prints where and what, and the test exits with 1 at the end.
#pragma once

#include <cstdio>
#include <string>

namespace check {

inline int& failures()
{
    static int count = 0;
    return count;
}

inline void equal(const std::string& actual, const std::string& expected, const char* expr, const char* file, int line)
{
    if (actual == expected)
        return;
    ++failures();
    std::fprintf(stderr, "%s:%d: %s\n  actual:   \"%s\"\n  expected: \"%s\"\n", file, line, expr, actual.c_str(),
                 expected.c_str());
}

inline int finish(const char* name)
{
    if (failures())
        std::fprintf(stderr, "%s: %d failed\n", name, failures());
    else
        std::printf("%s: ok\n", name);
    return failures() ? 1 : 0;
}

}  // namespace check

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            ++check::failures();                                                  \
            std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); \
        }                                                                         \
    } while (0)

#define CHECK_EQ(actual, expected) check::equal(std::string(actual), std::string(expected), #actual, __FILE__, __LINE__)
