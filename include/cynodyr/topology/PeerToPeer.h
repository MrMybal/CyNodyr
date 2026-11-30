#pragma once

/// @file PeerToPeer.h
/// Peer-to-peer sessions: a listen-server whose host can change, with authority distributed per
/// entity.
///
///   Listen-server      one peer hosts: it runs a ServerCore, the others a ClientCore. Every entity
///                      is replicated to every peer (co-op sized sessions).
///   Entity authority   each entity names the node that simulates it. A peer drives the entities it
///                      has authority over and the host relays them; authority moves on request
///                      (a player picks up a physics object) and the host arbitrates.
///   Host migration     the host tells every peer who is in the session and how to reach them, and
///                      the peers keep transport sessions with each other. When the host vanishes
///                      the peers elect the same successor (the earliest joiner still present), the
///                      successor promotes its replicas to an authoritative world, and the others
///                      re-join it with their node id, their entities and the freshest state they
///                      hold. Nothing is reloaded and no entity is lost.
///
/// A PeerNode is the whole thing for one peer. Drive it with tick(); read the world through
/// forEachEntity() whatever the current role is.

#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/replication/NetEntity.h>
#include <cynodyr/topology/ClientServer.h>
#include <cynodyr/transport/SessionBridge.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cynodyr {

struct P2pConfig {
    std::uint16_t tickRate{60};
    std::size_t maxPeers{16};
    std::size_t maxSpawnsPerPeer{256};
    /// How long a peer tries to reach the elected host before electing the next candidate.
    TimeUs migrationTimeoutUs{3'000'000};
    BandwidthConfig bandwidth{};
    SnapshotLimits snapshot{};
    /// Liveness of the sessions: a short timeout is what makes host loss detection fast.
    SessionBridgeOptions bridge{.keepAliveIntervalUs = 50'000, .peerTimeoutUs = 500'000};
};

struct PeerInfo {
    NodeId node{kInvalidNode};
    PeerId peer{};
    std::string address;        ///< Where the peer listens; empty when the transport needs none.
    std::uint32_t joinOrder{0}; ///< 0 for the first host; the election picks the smallest.
};

struct P2pCallbacks {
    /// The local peer is in the session, as its host or as a peer.
    std::function<void(NodeId localNode, bool isHost)> onSessionReady;
    std::function<void(const PeerInfo &peer)> onPeerJoined;
    std::function<void(const PeerInfo &peer)> onPeerLeft;
    /// The host changed. Entities the old host had authority over now belong to the new one.
    std::function<void(NodeId oldHost, NodeId newHost, bool localIsHost)> onHostMigrated;
    /// No host can be reached any more.
    std::function<void(ErrorCode reason)> onSessionLost;
    std::function<void(NetEntityId entity, NodeId oldAuthority, NodeId newAuthority)> onAuthorityChanged;
    /// Outcome of spawn(): the id of the new entity, or an invalid id when the host refused.
    std::function<void(std::uint32_t requestId, NetEntityId entity)> onSpawnResult;

    /// A new ServerCore (this peer hosts, from the start or after a migration) or ClientCore (this
    /// peer joins a host) was created. The previous one, with the RPC handlers bound on it, is gone:
    /// bind them here, on `server.rpc()` / `client.rpc()`.
    std::function<void(ServerCore &server)> onServerCreated;
    std::function<void(ClientCore &client)> onClientCreated;

    // Host-side policies. Absent: spawns are allowed, authority moves only on entities flagged
    // EntityFlags::TransferableAuthority.
    std::function<bool(NodeId requester, const EntityData &data)> allowSpawn;
    std::function<bool(NodeId requester, const NetEntity &entity)> allowAuthorityTransfer;
};

class PeerNode {
public:
    enum class Role : std::uint8_t { None, Host, Joining, Peer, Migrating };

    [[nodiscard]] static Result<std::unique_ptr<PeerNode>>
    create(std::shared_ptr<cytransport::ITransportBackend> backend, const P2pConfig &config = {});
    ~PeerNode();

    P2pCallbacks callbacks;

    /// Starts accepting sessions. Every peer listens: any of them may become the host.
    Status listen(std::string_view address = {});
    /// The address other peers use to reach this one (what the transport reports after listen()).
    void setAdvertisedAddress(std::string address) { advertisedAddress_ = std::move(address); }

    /// Creates a session and hosts it.
    Status host();
    /// Joins the session hosted by `hostPeer`.
    Status join(const PeerId &hostPeer, std::string_view hostAddress = {});
    /// Leaves the session. A host that leaves is replaced like one that crashed.
    void leave();

    /// One step: network intake, role changes, replication (host) or client frame (peer).
    void tick(TimeUs now);

    // --- Session -------------------------------------------------------------------------------------

    [[nodiscard]] Role role() const noexcept { return role_; }
    [[nodiscard]] bool isHost() const noexcept { return role_ == Role::Host; }
    /// True when the local peer is in the session and not in the middle of a migration.
    [[nodiscard]] bool ready() const noexcept { return role_ == Role::Host || role_ == Role::Peer; }
    [[nodiscard]] NodeId localNode() const noexcept { return localNode_; }
    [[nodiscard]] NodeId hostNode() const noexcept { return hostNode_; }
    [[nodiscard]] const PeerId &hostPeer() const noexcept { return hostPeer_; }
    /// Number of host migrations this peer went through.
    [[nodiscard]] std::uint32_t epoch() const noexcept { return epoch_; }
    /// Tick of the session: the host's own, or the last one a peer received.
    [[nodiscard]] Tick sessionTick() const noexcept;
    [[nodiscard]] const std::vector<PeerInfo> &directory() const noexcept { return directory_; }

    // --- World, whatever the role ------------------------------------------------------------------

    [[nodiscard]] std::size_t entityCount() const noexcept;
    /// Visits every entity: `fn(id, data)`. For an entity under local authority `data.state` is
    /// the local, freshest state.
    void forEachEntity(const std::function<void(NetEntityId id, const EntityData &data)> &fn) const;
    [[nodiscard]] bool getEntity(NetEntityId id, EntityData &out) const;
    [[nodiscard]] bool hasAuthority(NetEntityId id) const noexcept;

    /// Spawns an entity owned and simulated by the local peer. The outcome arrives through
    /// callbacks.onSpawnResult (at once on the host). @return the request id.
    std::uint32_t spawn(EntityData data);
    /// Sets the state of an entity under local authority.
    Status setState(NetEntityId id, const EntityState &state);
    /// Destroys an entity under local authority.
    Status despawn(NetEntityId id);
    /// Asks for the authority over `id`. The answer is visible through onAuthorityChanged.
    Status requestAuthority(NetEntityId id);

    // --- Underlying building blocks ------------------------------------------------------------------

    [[nodiscard]] ServerCore *server() noexcept { return server_.get(); }
    [[nodiscard]] ClientCore *client() noexcept { return client_.get(); }
    [[nodiscard]] SessionBridge &bridge() noexcept { return *bridge_; }

private:
    PeerNode(std::shared_ptr<SessionBridge> bridge, const P2pConfig &config);

    void makeServer(NodeId nodeId);
    void makeClient();
    void route(BridgeEvent &event, TimeUs now);
    void broadcastDirectory();
    [[nodiscard]] std::vector<std::uint8_t> joinPayload() const;
    [[nodiscard]] const PeerInfo *findInfo(NodeId node) const;
    [[nodiscard]] bool nodeAlive(NodeId node) const;

    // Host side
    bool onHostControl(const PeerId &peer, NodeId node, ControlMsg type, ByteReader &body);
    void onMigrationState(const PeerId &peer, std::span<const std::uint8_t> message);
    void setAuthority(NetEntity &entity, NodeId authority);

    // Peer side
    bool onPeerControl(ControlMsg type, ByteReader &body);
    void onReplicaChanged(const Replica &replica);
    void onHostLost(TimeUs now);
    void tryNextCandidate(TimeUs now);
    void becomeHost(TimeUs now);
    void sendMigrationState();

    std::shared_ptr<SessionBridge> bridge_;
    P2pConfig config_;
    Role role_{Role::None};
    NodeId localNode_{kInvalidNode};
    NodeId hostNode_{kInvalidNode};
    PeerId hostPeer_{};
    std::uint32_t epoch_{0};
    std::string advertisedAddress_;

    std::unique_ptr<ServerCore> server_;
    std::unique_ptr<ClientCore> client_;
    std::vector<PeerInfo> directory_;
    std::uint32_t nextJoinOrder_{1};
    std::uint32_t nextRequestId_{1};

    // Host
    std::unordered_map<PeerId, std::string> announcedAddresses_;
    std::unordered_map<NodeId, std::size_t> spawnCounts_;
    struct Promoted {
        std::uint32_t sourceVersion;   ///< Version the entity had under the previous host.
        std::uint32_t adoptedVersion;  ///< Version it got here; unchanged means "not simulated yet".
    };
    std::unordered_map<NetEntityId, Promoted> promoted_;

    // Peer
    std::unordered_map<NetEntityId, EntityState> localStates_;
    std::unordered_map<NetEntityId, NodeId> knownAuthority_;
    std::vector<BridgeEvent> stashedJoins_;
    std::vector<PeerInfo> candidates_;
    NodeId previousHost_{kInvalidNode};
    TimeUs migrationDeadlineUs_{0};
    bool hostLostPending_{false};
    ErrorCode hostLostReason_{ErrorCode::Ok};
};

} // namespace cynodyr
