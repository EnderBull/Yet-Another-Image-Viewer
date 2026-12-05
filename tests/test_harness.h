// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal zero-dependency unit test harness (CTest runs each executable).
#pragma once

#include <cmath>
#include <cstdio>
#include <exception>
#include <functional>
#include <string>
#include <vector>

namespace yaiv::test {

struct TestCase {
    const char* name;
    std::function<void()> body;
};

inline std::vector<TestCase>& Registry() {
    static std::vector<TestCase> tests;
    return tests;
}

inline int& FailureCount() {
    static int failures = 0;
    return failures;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> body) { Registry().push_back({name, std::move(body)}); }
};

inline void ReportFailure(const char* file, int line, const std::string& message) {
    ++FailureCount();
    std::fprintf(stderr, "  FAILED %s:%d: %s\n", file, line, message.c_str());
}

inline int RunAll() {
    int failedTests = 0;
    for (const TestCase& t : Registry()) {
        const int before = FailureCount();
        std::fprintf(stdout, "[ RUN  ] %s\n", t.name);
        try {
            t.body();
        } catch (const std::exception& e) {
            ReportFailure(__FILE__, __LINE__, std::string("unexpected exception: ") + e.what());
        } catch (...) {
            ReportFailure(__FILE__, __LINE__, "unexpected non-std exception");
        }
        const bool ok = FailureCount() == before;
        if (!ok) {
            ++failedTests;
        }
        std::fprintf(stdout, "[ %s ] %s\n", ok ? " OK " : "FAIL", t.name);
    }
    std::fprintf(stdout, "\n%zu tests, %d failed, %d failed checks\n", Registry().size(), failedTests, FailureCount());
    return failedTests == 0 ? 0 : 1;
}

}  // namespace yaiv::test

#define YAIV_CONCAT_INNER(a, b) a##b
#define YAIV_CONCAT(a, b) YAIV_CONCAT_INNER(a, b)

#define TEST_CASE(name)                                                                       \
    static void YAIV_CONCAT(test_fn_, __LINE__)();                                            \
    static const ::yaiv::test::Registrar YAIV_CONCAT(test_reg_, __LINE__)(name,              \
                                                                          &YAIV_CONCAT(test_fn_, __LINE__)); \
    static void YAIV_CONCAT(test_fn_, __LINE__)()

#define CHECK(expr)                                                         \
    do {                                                                    \
        if (!(expr)) {                                                      \
            ::yaiv::test::ReportFailure(__FILE__, __LINE__, "CHECK(" #expr ")"); \
        }                                                                   \
    } while (0)

#define CHECK_EQ(a, b)                                                                      \
    do {                                                                                    \
        const auto& yaiv_va = (a);                                                          \
        const auto& yaiv_vb = (b);                                                          \
        if (!(yaiv_va == yaiv_vb)) {                                                        \
            ::yaiv::test::ReportFailure(__FILE__, __LINE__, "CHECK_EQ(" #a ", " #b ")");    \
        }                                                                                   \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                                        \
    do {                                                                                             \
        const double yaiv_va = static_cast<double>(a);                                               \
        const double yaiv_vb = static_cast<double>(b);                                               \
        if (!(std::fabs(yaiv_va - yaiv_vb) <= (eps))) {                                              \
            ::yaiv::test::ReportFailure(__FILE__, __LINE__,                                          \
                                        "CHECK_NEAR(" #a ", " #b "): " + std::to_string(yaiv_va) +  \
                                            " vs " + std::to_string(yaiv_vb));                       \
        }                                                                                            \
    } while (0)

#define REQUIRE(expr)                                                         \
    do {                                                                      \
        if (!(expr)) {                                                        \
            ::yaiv::test::ReportFailure(__FILE__, __LINE__, "REQUIRE(" #expr ")"); \
            return;                                                           \
        }                                                                     \
    } while (0)

#define YAIV_TEST_MAIN() \
    int main() { return ::yaiv::test::RunAll(); }
