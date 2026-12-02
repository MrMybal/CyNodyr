#pragma once

// Application-side helper for the development executables, never installed with the library.
#if defined(CYNODYR_TRACE_ENABLED) && CYNODYR_TRACE_ENABLED
#include <CyInsightLib/CyInsight.hpp>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#endif

namespace cynodyr::support {
class TraceSession {
public:
    TraceSession() {
#if defined(CYNODYR_TRACE_ENABLED) && CYNODYR_TRACE_ENABLED
        // A missing path leaves collection to an embedding application's existing session.
        std::string path;
#if defined(_WIN32)
        std::size_t length = 0;
        if (getenv_s(&length, nullptr, 0, "CYNODYR_TRACE_FILE") != 0 || length <= 1) {
            return;
        }
        path.resize(length);
        if (getenv_s(&length, path.data(), path.size(), "CYNODYR_TRACE_FILE") != 0 || length <= 1) {
            return;
        }
        path.resize(length - 1);
#else
        const char *value = std::getenv("CYNODYR_TRACE_FILE");
        if (value == nullptr || *value == '\0') {
            return;
        }
        path = value;
#endif
        session_ = std::make_unique<cyi::Session>();
        cyi::Config config;
        config.file = path;
        config.events_per_thread = 4096;
        std::string error;
        if (!session_->Start(config, error)) {
            std::fprintf(stderr, "CyNodyr trace: %s\n", error.c_str());
            session_.reset();
        } else {
            CYI_THREAD_NAME("CyNodyr/Main");
        }
#endif
    }
    ~TraceSession() {
#if defined(CYNODYR_TRACE_ENABLED) && CYNODYR_TRACE_ENABLED
        if (session_) {
            session_->Stop();
        }
#endif
    }
    TraceSession(const TraceSession &) = delete;
    TraceSession &operator=(const TraceSession &) = delete;

private:
#if defined(CYNODYR_TRACE_ENABLED) && CYNODYR_TRACE_ENABLED
    std::unique_ptr<cyi::Session> session_;
#endif
};

// Only the application loop owns frame boundaries; library ticks may nest or run several endpoints.
class TraceFrame {
public:
    explicit TraceFrame(unsigned long long frame) {
#if defined(CYNODYR_TRACE_ENABLED) && CYNODYR_TRACE_ENABLED
        CYI_FRAME_BEGIN(frame);
#else
        (void)frame;
#endif
    }
    ~TraceFrame() {
#if defined(CYNODYR_TRACE_ENABLED) && CYNODYR_TRACE_ENABLED
        CYI_FRAME_END();
#endif
    }
    TraceFrame(const TraceFrame &) = delete;
    TraceFrame &operator=(const TraceFrame &) = delete;
};
} // namespace cynodyr::support
