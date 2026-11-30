#pragma once

/// @file HostSession.h
/// One facade over the topologies. Game code that only needs "tick the network, read the world,
/// write what I simulate" is written once against HostSession and runs as a dedicated server, as a
/// client of one (or of a server mesh, which looks the same to a client), or as a P2P peer whose
/// host may change under it.
///
/// Anything specific to a topology stays reachable through server(), client() and peer().

#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/replication/NetEntity.h>
#include <cynodyr/topology/ClientServer.h>
#include <cynodyr/topology/PeerToPeer.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>

namespace cynodyr {

enum class Topology : std::uint8_t {
    DedicatedServer, ///< Authoritative server (GameServer).
    Client,          ///< Client of a dedicated server or of a ReplicationLayer (GameClient).
    PeerToPeer,      ///< Listen-server peer, host or not (PeerNode).
};

class HostSession {
public:
    /// Starts a dedicated authoritative server listening on `listenAddress`.
    [[nodiscard]] static Result<std::unique_ptr<HostSession>>
    startServer(std::shared_ptr<cytransport::ITransportBackend> backend, const ServerConfig &config = {},
                std::string_view listenAddress = {}, const SessionBridgeOptions &bridgeOptions = {});

    /// Connects a client to `server`.
    [[nodiscard]] static Result<std::unique_ptr<HostSession>>
    connectClient(std::shared_ptr<cytransport::ITransportBackend> backend, const PeerId &server,
                  std::string_view serverAddress = {}, std::span<const std::uint8_t> joinPayload = {},
                  const ClientConfig &config = {}, const SessionBridgeOptions &bridgeOptions = {});

    /// Creates a P2P session hosted here. `advertisedAddress` is how the other peers reach this one.
    [[nodiscard]] static Result<std::unique_ptr<HostSession>>
    hostPeerSession(std::shared_ptr<cytransport::ITransportBackend> backend, const P2pConfig &config = {},
                    std::string_view listenAddress = {}, std::string_view advertisedAddress = {});

    /// Joins the P2P session hosted by `host`. The peer listens too: it may become the host.
    [[nodiscard]] static Result<std::unique_ptr<HostSession>>
    joinPeerSession(std::shared_ptr<cytransport::ITransportBackend> backend, const PeerId &host,
                    std::string_view hostAddress = {}, const P2pConfig &config = {},
                    std::string_view listenAddress = {}, std::string_view advertisedAddress = {});

    ~HostSession();

    /// One network step. On a dedicated server `simulate(tick)` runs between intake and replication;
    /// elsewhere it runs after the step.
    void tick(TimeUs now, const std::function<void(Tick tick)> &simulate = {});

    [[nodiscard]] Topology topology() const noexcept { return topology_; }
    /// True when the endpoint is serving, or has joined its session.
    [[nodiscard]] bool ready() const noexcept;
    /// True when this endpoint currently is the authority of the session: the dedicated server, or
    /// the present host of a P2P session. It can change during a P2P session.
    [[nodiscard]] bool isSessionAuthority() const noexcept;
    [[nodiscard]] NodeId localNode() const noexcept;
    [[nodiscard]] Tick sessionTick() const noexcept;

    [[nodiscard]] std::size_t entityCount() const noexcept;
    void forEachEntity(const std::function<void(NetEntityId id, const EntityData &data)> &fn) const;
    [[nodiscard]] bool getEntity(NetEntityId id, EntityData &out) const;
    /// True when this endpoint simulates `id` and may call setState() on it.
    [[nodiscard]] bool hasAuthority(NetEntityId id) const noexcept;
    Status setState(NetEntityId id, const EntityState &state);

    [[nodiscard]] GameServer *server() noexcept { return server_.get(); }
    [[nodiscard]] GameClient *client() noexcept { return client_.get(); }
    [[nodiscard]] PeerNode *peer() noexcept { return peer_.get(); }

private:
    explicit HostSession(Topology topology) noexcept : topology_(topology) {}
    Topology topology_;
    std::unique_ptr<GameServer> server_;
    std::unique_ptr<GameClient> client_;
    std::unique_ptr<PeerNode> peer_;
};

} // namespace cynodyr
