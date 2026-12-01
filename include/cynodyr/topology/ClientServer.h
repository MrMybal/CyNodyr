#pragma once

/// @file ClientServer.h
/// The authoritative client-server topology.
///
///   ServerCore  the authority: owns the EntityWorld, admits clients, validates everything they
///               send (rate limits, bounds, ownership), and replicates to each client the entities
///               its interest set holds, as delta snapshots paced by a bandwidth budget.
///   ClientCore  a client: joins, keeps replicas of the entities the server sends, acknowledges
///               snapshots, sends redundant inputs and RPCs, synchronises its clock.
///
/// Both are driven by bridge events and never block. They are building blocks: GameServer and
/// GameClient wrap one core and its SessionBridge for the plain client-server case; the P2P
/// topology (PeerToPeer.h) and the server mesh (ReplicationLayer.h) compose the same cores.
///
/// Client frame (DatagramChannel::Input):
///   u8 kind=1 | varU rttMs | ack (see SnapshotCodec.h) | varU inputCount | inputCount * (varU tick | bytes)

#include <cynodyr/core/ClockSync.h>
#include <cynodyr/core/NetSerializer.h>
#include <cynodyr/core/RateLimiter.h>
#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/replication/InterestGraph.h>
#include <cynodyr/replication/NetEntity.h>
#include <cynodyr/replication/RpcRouter.h>
#include <cynodyr/replication/SnapshotCodec.h>
#include <cynodyr/transport/BandwidthBudget.h>
#include <cynodyr/transport/ChannelMap.h>
#include <cynodyr/transport/SessionBridge.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cynodyr {

// ---------------------------------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------------------------------

struct ServerConfig {
    NodeId nodeId{1};               ///< Identity of this server in the session; stamps the entity ids.
    NodeId firstClientNode{0};      ///< First NodeId handed to a client; 0 means nodeId + 1.
    std::uint16_t tickRate{60};
    std::size_t maxClients{64};

    InterestConfig interest{};
    bool fullRelevance{false};      ///< Replicate every entity to every client (small sessions, P2P).
    std::uint32_t interestRefreshTicks{4};

    BandwidthConfig bandwidth{};
    std::size_t maxSnapshotBytes{1200};   ///< Upper bound of one snapshot datagram.
    std::size_t packetOverheadBytes{48};  ///< Headers below CyNodyr, charged to the budget per packet.
    /// A packet is built only once the budget covers this many payload bytes. Under a tight budget
    /// this batches updates into fewer, fuller packets instead of spending the budget on headers;
    /// with a comfortable budget the bucket is always above it and nothing is delayed.
    std::size_t minPacketFillBytes{400};
    std::size_t maxPacketsPerTick{2};
    SnapshotLimits snapshot{};

    RateLimitConfig datagramLimit{300.0, 600.0}; ///< Datagrams accepted per client.
    RateLimitConfig rpcLimit{30.0, 60.0};        ///< RPC cost accepted per client.
    RateLimitConfig controlLimit{20.0, 40.0};    ///< Control messages accepted per client.
    RateLimitConfig bulkLimit{100.0, 1000.0};    ///< Bulk messages accepted per client.
    std::uint32_t maxViolations{0};              ///< Refused frames before a client is kicked; 0 = never.

    std::size_t maxInputsPerFrame{32};
    std::size_t maxInputSize{256};
    std::size_t maxJoinPayload{1024};
    TimeUs joinTimeoutUs{5'000'000};

    bool allowClientAuthority{false}; ///< Accept state from clients for the entities they have authority over.
};

struct ClientStats {
    std::uint64_t snapshotPackets{0};
    std::uint64_t snapshotBytes{0};   ///< Snapshot payload bytes, without packetOverheadBytes.
    std::uint64_t inputFrames{0};
    std::uint64_t inputs{0};
    std::uint64_t violations{0};
    std::uint64_t currentBps{0};
    double rttMs{0.0};
};

struct ServerCallbacks {
    /// Admission control: return false to refuse the client. Absent: everyone is admitted.
    std::function<bool(const PeerId &peer, std::span<const std::uint8_t> joinPayload)> onJoinRequest;
    std::function<void(const PeerId &peer, NodeId node)> onClientJoined;
    std::function<void(const PeerId &peer, NodeId node, ErrorCode reason)> onClientLeft;
    /// One input of a client, delivered once and in increasing tick order.
    std::function<void(const PeerId &peer, NodeId node, Tick inputTick, std::span<const std::uint8_t> input)> onInput;
    /// A frame of `peer` was refused (flood, malformed, forbidden).
    std::function<void(const PeerId &peer, ErrorCode reason)> onViolation;

    // Extension points used by the topologies built on ServerCore.
    /// A control message ServerCore does not know. Return false to count it as a violation.
    std::function<bool(const PeerId &peer, NodeId node, ControlMsg type, ByteReader &body)> onControl;
    std::function<void(const PeerId &peer, NodeId node, std::span<const std::uint8_t> message)> onBulk;
    /// A ServerRpc without a local binding (already rate limited). Absent: it is a violation.
    std::function<Status(const PeerId &peer, NodeId node, const RpcRouter::Call &call, bool reliable)>
        onUnboundServerRpc;
};

class ServerCore {
public:
    ServerCore(std::shared_ptr<SessionBridge> bridge, const ServerConfig &config = {},
               const INetSerializer &serializer = defaultNetSerializer());

    ServerCallbacks callbacks;

    // --- Driving: once per tick, in this order -----------------------------------------------------

    /// Starts tick N+1. Call before delivering the bridge events of this tick.
    void beginTick(TimeUs now);
    /// Feeds one bridge event (see SessionBridge::poll).
    void handleEvent(BridgeEvent &event, TimeUs now);
    /// Sends snapshots to every client, within its budget. Call after the simulation step.
    void replicate(TimeUs now);

    // --- State ---------------------------------------------------------------------------------------

    [[nodiscard]] EntityWorld &world() noexcept { return world_; }
    [[nodiscard]] const EntityWorld &world() const noexcept { return world_; }
    [[nodiscard]] RpcRouter &rpc() noexcept { return rpc_; }
    [[nodiscard]] const InterestGraph &interest() const noexcept { return interest_; }
    [[nodiscard]] const ServerConfig &config() const noexcept { return config_; }
    [[nodiscard]] SessionBridge &bridge() noexcept { return *bridge_; }

    [[nodiscard]] Tick tick() const noexcept { return tick_; }
    void setTick(Tick tick) noexcept { tick_ = tick; }
    /// Server time: tick * tick period, plus the time elapsed since the tick began.
    [[nodiscard]] TimeUs serverTimeUs(TimeUs now) const noexcept;
    [[nodiscard]] TimeUs tickPeriodUs() const noexcept { return 1'000'000 / config_.tickRate; }

    // --- Clients -------------------------------------------------------------------------------------

    [[nodiscard]] std::size_t clientCount() const noexcept;
    [[nodiscard]] std::vector<PeerId> clients() const;
    [[nodiscard]] NodeId nodeOf(const PeerId &peer) const;
    [[nodiscard]] PeerId peerOf(NodeId node) const;
    [[nodiscard]] const ClientStats *statsOf(const PeerId &peer) const;
    /// True when `peer` acknowledged the current version of every entity relevant to it.
    [[nodiscard]] bool synchronized(const PeerId &peer) const;
    /// Entities currently replicated to `peer`.
    [[nodiscard]] std::size_t trackedCount(const PeerId &peer) const;

    /// Where `peer` observes the world from. Without a view only AlwaysRelevant entities reach it.
    void setView(const PeerId &peer, const cyskalyr::DVec3 &position, std::uint32_t layerMask = 0xFFFFFFFFu);
    /// The view follows `entity` (typically the avatar the client owns).
    void setViewEntity(const PeerId &peer, NetEntityId entity, std::uint32_t layerMask = 0xFFFFFFFFu);

    /// Pins the NodeId `peer` gets when it joins (host migration keeps identities stable).
    void reserveNode(const PeerId &peer, NodeId node);
    /// Makes sure future clients get a NodeId above `node`.
    void reserveNodesUpTo(NodeId node) noexcept;

    Status sendClientRpc(const PeerId &peer, RpcId id, NetEntityId entity, std::span<const std::uint8_t> args,
                         bool reliable = true);
    /// Calls the RPC on every client that currently replicates `entity` (all clients when the
    /// entity is invalid). @return the number of clients called.
    std::size_t sendMulticastRpc(RpcId id, NetEntityId entity, std::span<const std::uint8_t> args,
                                 bool reliable = true);
    Status sendControl(const PeerId &peer, std::span<const std::uint8_t> message);
    void broadcastControl(std::span<const std::uint8_t> message);

    /// Tells the client why, then closes its session.
    void kick(const PeerId &peer, ErrorCode reason);

    [[nodiscard]] std::uint64_t rejectedAuthorityStates() const noexcept { return rejectedAuthorityStates_; }

private:
    struct Client {
        PeerId peer{};
        NodeId node{kInvalidNode};
        bool joined{false};
        bool kicked{false};
        TimeUs connectedUs{0};
        TimeUs kickAtUs{0};
        ErrorCode kickReason{ErrorCode::Ok};
        std::unique_ptr<SnapshotSender> sender;
        BandwidthBudget budget{};
        Observer view{};
        NetEntityId viewEntity{};
        bool hasView{false};
        bool relevanceDirty{true};
        std::uint32_t slot{0};
        Tick lastInputTick{0};
        double reportedRttMs{0.0};
        ClientStats stats{};
    };

    Client *findClient(const PeerId &peer);
    [[nodiscard]] const Client *findClient(const PeerId &peer) const;
    void removeClient(const PeerId &peer, ErrorCode reason);
    void violation(Client &client, ErrorCode reason);
    void onControl(Client &client, std::span<const std::uint8_t> message, TimeUs now);
    void onJoin(Client &client, ByteReader &body, TimeUs now);
    void onInputFrame(Client &client, std::span<const std::uint8_t> frame);
    void onUnreliable(Client &client, std::span<const std::uint8_t> frame, TimeUs now);
    void onRpcFrame(Client &client, std::span<const std::uint8_t> frame, bool reliable, TimeUs now);
    void onAuthorityState(Client &client, std::span<const std::uint8_t> frame);
    void refreshRelevance(Client &client);

    std::shared_ptr<SessionBridge> bridge_;
    ServerConfig config_;
    const INetSerializer *serializer_;
    EntityWorld world_;
    InterestGraph interest_;
    RpcRouter rpc_;
    RateLimiter datagramLimiter_;
    RateLimiter rpcLimiter_;
    RateLimiter controlLimiter_;
    RateLimiter bulkLimiter_;
    std::unordered_map<PeerId, Client> clients_;
    std::unordered_map<PeerId, NodeId> reserved_;
    NodeId nextClientNode_;
    std::uint32_t nextSlot_{0};
    Tick tick_{0};
    TimeUs tickStartUs_{0};
    std::uint64_t rejectedAuthorityStates_{0};
    std::vector<Relevance> relevanceScratch_;
    ByteWriter packetScratch_;
};

// ---------------------------------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------------------------------

struct ClientConfig {
    std::size_t inputRedundancy{12};   ///< Unacknowledged inputs repeated in every frame.
    std::size_t maxInputSize{256};
    TimeUs joinTimeoutUs{8'000'000};
    TimeUs authorityResendUs{100'000}; ///< Period at which unconfirmed authority state is sent again.
    SnapshotLimits snapshot{};
    ClockSyncConfig clock{};
};

struct ClientCallbacks {
    std::function<void(NodeId localNode)> onJoined;
    /// The join failed or the session ended. `reason` is Ok after leave().
    std::function<void(ErrorCode reason)> onDisconnected;
    std::function<void(const Replica &replica)> onSpawn;
    std::function<void(const Replica &replica)> onUpdate;
    std::function<void(NetEntityId id)> onDespawn;
    /// A snapshot was applied; `header.serverTick` stamps the replicas it touched.
    std::function<void(const SnapshotHeader &header)> onSnapshot;

    // Extension points used by the topologies built on ClientCore.
    std::function<bool(ControlMsg type, ByteReader &body)> onControl;
    std::function<void(std::span<const std::uint8_t> message)> onBulk;
};

class ClientCore {
public:
    enum class State : std::uint8_t { Idle, Connecting, Joining, Joined };

    ClientCore(std::shared_ptr<SessionBridge> bridge, const ClientConfig &config = {},
               const INetSerializer &serializer = defaultNetSerializer());

    ClientCallbacks callbacks;

    /// Connects (or reuses the session with `server`) and asks to join.
    /// `requestedNode` asks for a given NodeId (host migration); 0 lets the server choose.
    Status connect(const PeerId &server, std::string_view address = {}, std::span<const std::uint8_t> joinPayload = {},
                   NodeId requestedNode = kInvalidNode);
    /// Leaves the session. With `closeSession` false the transport session is kept (P2P).
    void leave(bool closeSession = true);

    // --- Driving: once per tick ------------------------------------------------------------------

    void handleEvent(BridgeEvent &event, TimeUs now);
    /// Sends the client frame (acks + inputs), authority state and clock pings.
    void update(TimeUs now);

    // --- State ---------------------------------------------------------------------------------------

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] bool joined() const noexcept { return state_ == State::Joined; }
    [[nodiscard]] const PeerId &server() const noexcept { return server_; }
    [[nodiscard]] NodeId localNode() const noexcept { return localNode_; }
    [[nodiscard]] NodeId serverNode() const noexcept { return serverNode_; }
    [[nodiscard]] std::uint16_t tickRate() const noexcept { return tickRate_; }
    [[nodiscard]] SessionBridge &bridge() noexcept { return *bridge_; }

    [[nodiscard]] const std::unordered_map<NetEntityId, Replica> &replicas() const noexcept {
        return receiver_.replicas();
    }
    [[nodiscard]] const Replica *find(NetEntityId id) const noexcept { return receiver_.find(id); }
    [[nodiscard]] SnapshotReceiver &receiver() noexcept { return receiver_; }
    [[nodiscard]] Tick lastServerTick() const noexcept { return receiver_.lastServerTick(); }

    [[nodiscard]] ClockSync &clock() noexcept { return clock_; }
    /// Estimated server time now, and the same expressed in (fractional) server ticks.
    [[nodiscard]] TimeUs serverTimeUs(TimeUs now) const noexcept { return clock_.serverTimeUs(now); }
    [[nodiscard]] double serverTickNow(TimeUs now) const noexcept;

    // --- Inputs & RPCs -------------------------------------------------------------------------------

    /// Queues the input of `inputTick` (strictly increasing). It is repeated in every frame until
    /// the server acknowledges it or newer inputs push it out of the redundancy window.
    void pushInput(Tick inputTick, std::span<const std::uint8_t> input);
    /// Newest input the server reported having received.
    [[nodiscard]] Tick ackedInputTick() const noexcept { return ackedInputTick_; }

    Status sendServerRpc(RpcId id, NetEntityId entity, std::span<const std::uint8_t> args, bool reliable = true);
    Status sendControl(std::span<const std::uint8_t> message);
    Status sendBulk(std::span<const std::uint8_t> message);
    [[nodiscard]] RpcRouter &rpc() noexcept { return rpc_; }

    // --- Entity authority (P2P) ------------------------------------------------------------------

    [[nodiscard]] bool hasAuthority(NetEntityId id) const noexcept;
    /// Sets the state of an entity this client has authority over; it is sent until the server's
    /// copy matches. @return PermissionDenied when the client is not the authority.
    Status setAuthorityState(NetEntityId id, const EntityState &state);
    /// The state to show for `id`: the local one when this client is its authority, else the replica's.
    [[nodiscard]] const EntityState *stateOf(NetEntityId id) const noexcept;

    [[nodiscard]] std::uint64_t snapshotsApplied() const noexcept { return snapshotsApplied_; }
    [[nodiscard]] std::uint64_t snapshotBytesReceived() const noexcept { return snapshotBytes_; }

private:
    struct PendingInput {
        Tick tick;
        std::vector<std::uint8_t> data;
    };
    struct LocalAuthority {
        EntityState state;
        TimeUs lastSentUs{0};
        bool dirty{true};
    };
    void sendJoin();
    void fail(ErrorCode reason);
    void onSnapshot(std::span<const std::uint8_t> packet);
    void onRpcFrame(std::span<const std::uint8_t> frame, bool reliable, TimeUs now);
    void onControl(std::span<const std::uint8_t> message, TimeUs now);

    std::shared_ptr<SessionBridge> bridge_;
    ClientConfig config_;
    State state_{State::Idle};
    PeerId server_{};
    NodeId localNode_{kInvalidNode};
    NodeId serverNode_{kInvalidNode};
    NodeId requestedNode_{kInvalidNode};
    std::uint16_t tickRate_{60};
    std::vector<std::uint8_t> joinPayload_;
    TimeUs stateSinceUs_{0};
    bool stateTimed_{false};

    SnapshotReceiver receiver_;
    SnapshotReceiver::Changes changes_;
    ClockSync clock_;
    RpcRouter rpc_;
    std::deque<PendingInput> inputs_;
    Tick ackedInputTick_{0};
    std::unordered_map<NetEntityId, LocalAuthority> authority_;
    std::uint64_t snapshotsApplied_{0};
    std::uint64_t snapshotBytes_{0};
    ByteWriter scratch_;
};

// ---------------------------------------------------------------------------------------------------
// Ready-made endpoints: one core + its bridge
// ---------------------------------------------------------------------------------------------------

/// A dedicated authoritative server.
class GameServer {
public:
    [[nodiscard]] static Result<std::unique_ptr<GameServer>>
    create(std::shared_ptr<cytransport::ITransportBackend> backend, const ServerConfig &config = {},
           const SessionBridgeOptions &bridgeOptions = {});

    Status listen(std::string_view address = {}) { return bridge_->listen(address); }

    /// One simulation step: network intake, then `simulate(tick)`, then replication.
    void tick(TimeUs now, const std::function<void(Tick tick)> &simulate = {});

    [[nodiscard]] ServerCore &core() noexcept { return core_; }
    [[nodiscard]] EntityWorld &world() noexcept { return core_.world(); }
    [[nodiscard]] RpcRouter &rpc() noexcept { return core_.rpc(); }
    [[nodiscard]] SessionBridge &bridge() noexcept { return *bridge_; }

private:
    GameServer(std::shared_ptr<SessionBridge> bridge, const ServerConfig &config)
        : bridge_(std::move(bridge)), core_(bridge_, config) {}
    std::shared_ptr<SessionBridge> bridge_;
    ServerCore core_;
};

/// A client of a dedicated server (or of a ReplicationLayer).
class GameClient {
public:
    [[nodiscard]] static Result<std::unique_ptr<GameClient>>
    create(std::shared_ptr<cytransport::ITransportBackend> backend, const ClientConfig &config = {},
           const SessionBridgeOptions &bridgeOptions = {});

    Status connect(const PeerId &server, std::string_view address = {}, std::span<const std::uint8_t> joinPayload = {}) {
        return core_.connect(server, address, joinPayload);
    }

    /// Network intake, then the client frame.
    void tick(TimeUs now);

    [[nodiscard]] ClientCore &core() noexcept { return core_; }
    [[nodiscard]] SessionBridge &bridge() noexcept { return *bridge_; }

private:
    GameClient(std::shared_ptr<SessionBridge> bridge, const ClientConfig &config)
        : bridge_(std::move(bridge)), core_(bridge_, config) {}
    std::shared_ptr<SessionBridge> bridge_;
    ClientCore core_;
};

} // namespace cynodyr
