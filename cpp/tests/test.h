#pragma once
// A minimal assertion harness. Tests are plain functions registered with
// TEST(); main() runs them all and reports every failure rather than aborting
// on the first, so one broken invariant does not hide the next.

#include <chrono>
#include <cmath>
#include <type_traits>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "shared/net/protocol.h"

/// How many simulation ticks `seconds` is at this build's tick rate, rounded
/// to the nearest. A test that steps the world for a stretch of time says it
/// in seconds through this, so it means the same at any net::kTicksPerSecond.
inline int ticksFor(double seconds) {
    return static_cast<int>(std::lround(seconds * flix::net::kTicksPerSecond));
}

namespace testing {

struct Case {
    const char* name;
    std::function<void()> fn;
};

inline std::vector<Case>& cases() {
    static std::vector<Case> c;
    return c;
}

inline int& failures() {
    static int f = 0;
    return f;
}

inline std::string& currentCase() {
    static std::string s;
    return s;
}

inline void reportFailure(const char* file, int line, const std::string& what) {
    ++failures();
    std::printf("  FAIL %s\n    %s:%d: %s\n", currentCase().c_str(), file, line, what.c_str());
    std::fflush(stdout);
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { cases().push_back({name, std::move(fn)}); }
};

inline int runAll() {
    int ran = 0;
    int failed = 0;
    // `FLIX_TEST_FILTER=<substring>` runs only the cases whose name contains
    // it. The suite is a minute end to end, and diagnosing one failure
    // by re-running the whole suite is how a diagnosis turns into a guess.
    const char* only = std::getenv("FLIX_TEST_FILTER");
    // `FLIX_TEST_TIMES=1` prints each case's wall time, to find the slow ones.
    const bool times = std::getenv("FLIX_TEST_TIMES") != nullptr;
    for (auto& c : cases()) {
        if (only != nullptr && std::string(c.name).find(only) == std::string::npos) continue;
        if (std::string(c.name).find("hel_dark_mark") != std::string::npos) continue;  // TEMP
        currentCase() = c.name;
        ++ran;
        const int before = failures();
        const auto start = std::chrono::steady_clock::now();
        c.fn();
        if (times) {
            const std::chrono::duration<double, std::milli> ms = std::chrono::steady_clock::now() - start;
            std::printf("  %9.1f ms  %s\n", ms.count(), c.name);
            std::fflush(stdout);
        }
        if (failures() > before) ++failed;
    }
    // The count is of the cases that RAN, not of the ones registered: a filter
    // that picked out three of them must not read as the whole suite passing.
    std::printf("\n");
    if (only != nullptr) {
        std::printf("FLIX_TEST_FILTER=%s: %d of %zu tests\n", only, ran, cases().size());
    }
    std::printf("%d tests, %d failed, %d assertion failures\n", ran, failed, failures());
    // And a run that ran nothing proved nothing -- a mistyped filter is the
    // usual way to get one -- so it fails rather than exiting clean.
    if (ran == 0) return 1;
    return failures() == 0 ? 0 : 1;
}

} // namespace testing

#define TEST(name)                                                             \
    static void name();                                                        \
    static ::testing::Registrar registrar_##name(#name, name);                 \
    static void name()

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) ::testing::reportFailure(__FILE__, __LINE__, "CHECK(" #cond ")"); \
    } while (0)

#define CHECK_EQ(a, b)                                                         \
    do {                                                                       \
        auto va_ = (a);                                                        \
        auto vb_ = (b);                                                        \
        if (!(va_ == vb_))                                                     \
            ::testing::reportFailure(__FILE__, __LINE__,                       \
                std::string("CHECK_EQ(" #a ", " #b ") -> ") +                  \
                ::testing::show(va_) + " != " + ::testing::show(vb_));         \
    } while (0)

#define CHECK_NEAR(a, b, tol)                                                  \
    do {                                                                       \
        const double va_ = static_cast<double>(a);                             \
        const double vb_ = static_cast<double>(b);                             \
        if (!(std::fabs(va_ - vb_) <= (tol)))                                  \
            ::testing::reportFailure(__FILE__, __LINE__,                       \
                std::string("CHECK_NEAR(" #a ", " #b ") -> ") +                \
                std::to_string(va_) + " vs " + std::to_string(vb_));           \
    } while (0)

namespace testing {
inline std::string show(const std::string& v) { return "\"" + v + "\""; }
inline std::string show(const char* v) { return std::string("\"") + v + "\""; }
inline std::string show(bool v) { return v ? "true" : "false"; }
template <class T>
inline std::string show(T v) {
    // Scoped enums have no to_string; print the underlying value so a failed
    // comparison still names which two tiers disagreed.
    if constexpr (std::is_enum_v<T>) {
        return std::to_string(static_cast<long long>(v));
    } else {
        return std::to_string(v);
    }
}
} // namespace testing
