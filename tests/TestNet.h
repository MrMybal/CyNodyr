#pragma once

/// Builds CyTransport backends for the tests: the same scenario runs on CyTransport::Loopback and on
/// CyTransport::Udp (real sockets on 127.0.0.1), each with a NetworkSimConfig.

#include <cynodyr/core/Hash.h>
#include <cynodyr/core/Types.h>

#include <CyTransport/Loopback/LoopbackBackend.hpp>
#include <CyTransport/NetworkSim.hpp>
#include <CyTransport/Udp/UdpBackend.hpp>

#include <cstdio>
#include <memory>
#include <string>

namespace cytest {

enum class Transport { Loopback, Udp };

inline const char *toString(Transport transport) { return transport == Transport::Loopback ? "Loopback" : "Udp"; }

/// A symmetric path is simulated by giving both ends the same one-way conditions.
inline cytransport::NetworkSimConfig makeSim(double oneWayLatencyMs, double jitterMs, double lossRatio) {
    cytransport::NetworkSimConfig sim;
    sim.enabled = true;
    sim.latencyMs = oneWayLatencyMs;
    sim.jitterMs = jitterMs;
    sim.packetLossRatio = lossRatio;
    return sim;
}

struct Endpoint {
    Transport transport{Transport::Loopback};
    std::shared_ptr<cytransport::ITransportBackend> backend;
    std::shared_ptr<cytransport::udp::UdpBackend> udp;
    cynodyr::PeerId id{};

    /// What to pass to listen().
    [[nodiscard]] std::string listenSpec() const { return transport == Transport::Udp ? "127.0.0.1:0" : ""; }
    /// What a peer passes to connect(), once this endpoint listens.
    [[nodiscard]] std::string address() const { return udp ? udp->listeningAddress() : std::string(); }

    void setSim(const cytransport::NetworkSimConfig &sim) const {
        if (udp) {
            udp->setNetworkSim(sim);
        } else {
            (void)cytransport::loopback::setLoopbackNetworkSim(*backend, sim);
        }
    }
    void shutdown() const {
        if (backend) {
            backend->shutdown();
        }
    }
};

class Network {
public:
    explicit Network(Transport transport)
        : transport_(transport), hub_(cytransport::loopback::createLoopbackHub()) {}

    [[nodiscard]] Transport transport() const { return transport_; }

    /// Creates an endpoint whose outgoing traffic is subject to `sim`.
    [[nodiscard]] Endpoint make(const std::string &label, cytransport::NetworkSimConfig sim = {}) {
        sim.seed ^= cynodyr::xxh64(label) + (++counter_) * 0x9E3779B97F4A7C15ULL;
        Endpoint endpoint;
        endpoint.transport = transport_;
        if (transport_ == Transport::Loopback) {
            cytransport::loopback::LoopbackOptions options;
            options.networkSim = sim;
            endpoint.id = cytransport::loopback::makeLoopbackPeerId(label + "#" + std::to_string(counter_));
            endpoint.backend = cytransport::loopback::createLoopbackBackend(hub_, endpoint.id, options);
        } else {
            cytransport::udp::UdpOptions options;
            auto identity = cytransport::udp::generateUdpIdentity();
            if (!identity) {
                std::printf("    generateUdpIdentity failed\n");
                return endpoint;
            }
            options.identity = identity.value();
            options.networkSim = sim;
            auto created = cytransport::udp::createUdpBackend(options);
            if (!created) {
                std::printf("    createUdpBackend failed: %s\n",
                            std::string(cytransport::toString(created.error())).c_str());
                return endpoint;
            }
            endpoint.udp = created.value();
            endpoint.backend = endpoint.udp;
            endpoint.id = endpoint.backend->localPeerId();
        }
        return endpoint;
    }

private:
    Transport transport_;
    std::shared_ptr<cytransport::loopback::LoopbackHub> hub_;
    std::uint64_t counter_{0};
};

} // namespace cytest

/// Registers one test per transport: `CY_NET_TEST(Name) { ... uses `transport` ... }`.
#define CY_NET_TEST(name)                                                                                    \
    static void name(::cytest::Transport transport);                                                         \
    static const ::cytest::Registrar registrar_##name##_loopback(                                            \
        #name "/Loopback", [] { name(::cytest::Transport::Loopback); });                                     \
    static const ::cytest::Registrar registrar_##name##_udp(#name "/Udp",                                    \
                                                            [] { name(::cytest::Transport::Udp); });         \
    static void name([[maybe_unused]] ::cytest::Transport transport)
