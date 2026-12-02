#pragma once

#include "TraceSession.h"

/// Shared by the examples: transport endpoints on CyTransport::Loopback (default) or
/// CyTransport::Udp (`--udp` on the command line, real sockets on 127.0.0.1), and a 60 Hz loop.
/// This is the only place where an example names a concrete backend: CyNodyr itself never does.

#include <cynodyr/CyNodyr.h>

#include <CyTransport/Loopback/LoopbackBackend.hpp>
#include <CyTransport/Udp/UdpBackend.hpp>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

namespace example {

struct Endpoint {
    std::shared_ptr<cytransport::ITransportBackend> backend;
    std::shared_ptr<cytransport::udp::UdpBackend> udp;
    cynodyr::PeerId id{};

    /// What to pass to listen(), and what a peer passes to connect() afterwards.
    [[nodiscard]] std::string listenSpec() const { return udp ? "127.0.0.1:0" : ""; }
    [[nodiscard]] std::string address() const { return udp ? udp->listeningAddress() : std::string(); }
    void shutdown() const {
        if (backend) {
            backend->shutdown();
        }
    }
};

/// A simulated symmetric link: give both ends the same one-way conditions.
inline cytransport::NetworkSimConfig link(double oneWayLatencyMs, double jitterMs, double lossRatio) {
    cytransport::NetworkSimConfig sim;
    sim.enabled = oneWayLatencyMs > 0.0 || jitterMs > 0.0 || lossRatio > 0.0;
    sim.latencyMs = oneWayLatencyMs;
    sim.jitterMs = jitterMs;
    sim.packetLossRatio = lossRatio;
    return sim;
}

class Network {
public:
    Network(int argc, char **argv) : hub_(cytransport::loopback::createLoopbackHub()) {
        for (int i = 1; i < argc; ++i) {
            udp_ = udp_ || std::strcmp(argv[i], "--udp") == 0;
        }
        std::printf("transport: %s\n", udp_ ? "CyTransport::Udp (127.0.0.1)" : "CyTransport::Loopback");
    }

    [[nodiscard]] Endpoint make(const std::string &label, cytransport::NetworkSimConfig sim = {}) {
        sim.seed += ++count_ * 7919;
        Endpoint endpoint;
        if (udp_) {
            cytransport::udp::UdpOptions options;
            options.identity = cytransport::udp::generateUdpIdentity().value();
            options.networkSim = sim;
            endpoint.udp = cytransport::udp::createUdpBackend(options).value();
            endpoint.backend = endpoint.udp;
            endpoint.id = endpoint.backend->localPeerId();
        } else {
            cytransport::loopback::LoopbackOptions options;
            options.networkSim = sim;
            endpoint.id = cytransport::loopback::makeLoopbackPeerId(label);
            endpoint.backend = cytransport::loopback::createLoopbackBackend(hub_, endpoint.id, options);
        }
        return endpoint;
    }

private:
    std::shared_ptr<cytransport::loopback::LoopbackHub> hub_;
    bool udp_{false};
    std::uint64_t count_{0};
};

/// Calls `step(nowUs)` at 60 Hz until `done()` holds or `timeoutMs` elapses. @return done().
template <class Step, class Done>
bool runUntil(int timeoutMs, Step &&step, Done &&done) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    auto next = start;
    unsigned long long frame = 0;
    for (;;) {
        {
            cynodyr::support::TraceFrame traceFrame(frame++);
            step(cynodyr::monotonicNowUs());
        }
        if (done()) {
            return true;
        }
        if (Clock::now() - start > std::chrono::milliseconds(timeoutMs)) {
            return false;
        }
        next += std::chrono::microseconds(16'667);
        while (Clock::now() < next) {
            std::this_thread::yield();
        }
    }
}

template <class Step>
void runFor(int durationMs, Step &&step) {
    (void)runUntil(durationMs, std::forward<Step>(step), [] { return false; });
}

} // namespace example
