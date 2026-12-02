#pragma once

#include "TraceSession.h"

/// Minimal, dependency-free test harness shared by every CyNodyr regression executable.

#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace cytest {

struct TestCase {
    std::string name;
    std::function<void()> body;
};

inline std::vector<TestCase> &registry() {
    static std::vector<TestCase> tests;
    return tests;
}
inline int &failureCount() {
    static int failures = 0;
    return failures;
}
inline void fail(const char *file, int line, const char *expression, const std::string &detail = {}) {
    ++failureCount();
    std::printf("    FAILED %s:%d: %s%s%s\n", file, line, expression, detail.empty() ? "" : " -- ", detail.c_str());
    std::fflush(stdout);
}
struct Registrar {
    Registrar(const char *name, std::function<void()> body) { registry().push_back({name, std::move(body)}); }
};

inline std::int64_t nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// Waits until the monotonic clock reaches `deadlineUs`. Sleeps coarsely, then yields: Windows
/// timers are too coarse to pace a 60 Hz loop with sleep alone.
inline void waitUntilUs(std::int64_t deadlineUs) {
    for (;;) {
        const std::int64_t remaining = deadlineUs - nowUs();
        if (remaining <= 0) {
            return;
        }
        if (remaining > 20'000) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } else {
            std::this_thread::yield();
        }
    }
}

/// Calls `step(nowUs)` at `hz` until `done()` holds or `timeoutMs` elapses.
/// @return true when `done()` held.
template <class Step, class Done>
bool pumpUntil(int timeoutMs, Step &&step, Done &&done, int hz = 60) {
    const std::int64_t period = 1'000'000 / hz;
    const std::int64_t start = nowUs();
    std::int64_t next = start;
    for (;;) {
        const std::int64_t now = nowUs();
        step(now);
        if (done()) {
            return true;
        }
        if (now - start > static_cast<std::int64_t>(timeoutMs) * 1000) {
            return false;
        }
        next += period;
        if (next < now) {
            next = now; // do not try to catch up after a stall
        }
        waitUntilUs(next);
    }
}

/// Calls `step(nowUs)` at `hz` for `durationMs`.
template <class Step>
void pumpFor(int durationMs, Step &&step, int hz = 60) {
    (void)pumpUntil(durationMs, std::forward<Step>(step), [] { return false; }, hz);
}

inline int runAll(int argc, char **argv) {
    cynodyr::support::TraceSession trace;
    const char *filter = argc > 1 ? argv[1] : nullptr;
    int ran = 0;
    for (const auto &test : registry()) {
        if (filter != nullptr && test.name.find(filter) == std::string::npos) {
            continue;
        }
        const int before = failureCount();
        const std::int64_t start = nowUs();
        std::printf("[ RUN  ] %s\n", test.name.c_str());
        std::fflush(stdout);
        test.body();
        const double ms = static_cast<double>(nowUs() - start) / 1000.0;
        std::printf("[ %s ] %s (%.0f ms)\n", failureCount() == before ? " OK " : "FAIL", test.name.c_str(), ms);
        std::fflush(stdout);
        ++ran;
    }
    std::printf("%d test(s) run, %d check(s) failed\n", ran, failureCount());
    return failureCount() == 0 ? 0 : 1;
}

} // namespace cytest

#define CY_TEST(name)                                                                                        \
    static void name();                                                                                      \
    static const ::cytest::Registrar registrar_##name(#name, &name);                                         \
    static void name()

#define CHECK(condition)                                                                                     \
    do {                                                                                                     \
        if (!(condition)) {                                                                                  \
            ::cytest::fail(__FILE__, __LINE__, #condition);                                                  \
        }                                                                                                    \
    } while (false)

#define CHECK_MSG(condition, message)                                                                        \
    do {                                                                                                     \
        if (!(condition)) {                                                                                  \
            ::cytest::fail(__FILE__, __LINE__, #condition, (message));                                       \
        }                                                                                                    \
    } while (false)

#define REQUIRE(condition)                                                                                   \
    do {                                                                                                     \
        if (!(condition)) {                                                                                  \
            ::cytest::fail(__FILE__, __LINE__, #condition);                                                  \
            return;                                                                                          \
        }                                                                                                    \
    } while (false)

#define CY_TEST_MAIN()                                                                                       \
    int main(int argc, char **argv) { return ::cytest::runAll(argc, argv); }
