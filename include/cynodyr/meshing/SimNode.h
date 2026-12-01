#pragma once

/// @file SimNode.h
/// A simulation node of a server mesh (a dedicated game server process, DGS).
///
/// A SimNode simulates the entities that stand in its zones and nothing else. It has no client
/// connections: it holds one session with the ReplicationLayer, to which it streams the state of
/// its entities, and from which it receives the inputs and RPCs of the clients whose entity it
/// simulates, the ghosts of the entities approaching its zones, the zone directory, and the
/// handoff traffic.
///
/// Its EntityWorld holds both kinds of entities, told apart by `data.authority`:
///   authoritative  authority == nodeId(): simulated here, the game code may modify them;
///   ghost          authority != nodeId(): read-only copies refreshed by the mesh. To act on one,
///                  call the node that simulates it with callCrossNode().
///
/// Every tick the node looks for authoritative entities that crossed into a zone simulated by
/// another node and hands them over (AuthorityHandoff.h).

#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/meshing/AuthorityHandoff.h>
#include <cynodyr/meshing/ZoneDirectory.h>
#include <cynodyr/replication/NetEntity.h>
#include <cynodyr/replication/RpcRouter.h>
#include <cynodyr/transport/SessionBridge.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cynodyr {

struct SimNodeConfig {
    NodeId nodeId{1};               ///< Unique in the mesh, at most 0xFFFF (it stamps entity ids).
    std::uint16_t tickRate{60};
    HandoffConfig handoff{};
    /// An entity is handed over once it is this deep inside the other node's zone, so that one
    /// walking along a border does not bounce between two nodes.
    double handoffHysteresis{200.0}; ///< Centimetres (2 m).
    std::size_t maxHandoffsPerTick{32}; ///< Migrations are spread out (a split moves half a zone).
    TimeUs handoffRetryUs{1'000'000};   ///< Wait before retrying a handoff that was refused or timed out.
    TimeUs loadReportIntervalUs{250'000};
    std::size_t maxEntitySize{16 * 1024};
    SessionBridgeOptions bridge{};
};

struct SimNodeCallbacks {
    /// An input of the client that controls `entity`, which this node simulates. After the callback
    /// the node stamps the entity with `inputTick` (the client's reconciliation anchor).
    std::function<void(NodeId client, NetEntityId entity, Tick inputTick, std::span<const std::uint8_t> input)> onInput;
    /// Authority over `entity` arrived from another node. `extra` is what the source's preCommit
    /// hook attached (a lease token, for instance).
    std::function<void(NetEntityId entity, NodeId from, std::span<const std::uint8_t> extra)> onEntityAcquired;
    /// Authority over `entity` left for `to`; the local copy is now a ghost.
    std::function<void(NetEntityId entity, NodeId to)> onEntityReleased;
    std::function<void(NetEntityId entity)> onGhostAdded;
    std::function<void(NetEntityId entity)> onGhostRemoved;
    std::function<void()> onZonesChanged;
    /// May this node take `entity` from `from`? Absent: yes.
    std::function<bool(NetEntityId entity, NodeId from)> acceptHandoff;
    /// Runs before an entity is committed to another node: persist it and transfer its lease, then
    /// call `done` on the tick thread (see AuthorityHandoff::Hooks::preCommit). Absent: nothing to do.
    std::function<void(NetEntityId entity, NodeId to, AuthorityHandoff::PreCommitDone done)> preCommit;
    std::function<void(NetEntityId entity, NodeId to, bool committed)> onHandoffFinished;
};

struct SimNodeStats {
    std::uint64_t inputsApplied{0};
    std::uint64_t misrouted{0}; ///< Inputs or RPCs for an entity this node does not simulate.
    std::uint64_t updatesSent{0};
    std::uint64_t ghostUpdates{0};
    double tickTimeMs{0.0};     ///< Smoothed duration of the simulate callback.
};

class SimNode {
public:
    [[nodiscard]] static Result<std::unique_ptr<SimNode>>
    create(std::shared_ptr<cytransport::ITransportBackend> backend, const SimNodeConfig &config);
    ~SimNode();

    SimNodeCallbacks callbacks;

    /// Connects to the ReplicationLayer's mesh endpoint.
    Status connect(const PeerId &replicationLayer, std::string_view address = {});

    /// One step: mesh intake, `simulate(tick)`, border scan and handoffs, state upload.
    void tick(TimeUs now, const std::function<void(Tick tick)> &simulate = {});

    /// True once the ReplicationLayer registered this node.
    [[nodiscard]] bool ready() const noexcept { return welcomed_; }
    [[nodiscard]] NodeId nodeId() const noexcept { return config_.nodeId; }
    [[nodiscard]] Tick tickCount() const noexcept { return tick_; }

    // --- Entities ------------------------------------------------------------------------------------

    [[nodiscard]] EntityWorld &world() noexcept { return world_; }
    [[nodiscard]] const EntityWorld &world() const noexcept { return world_; }
    /// Creates an entity simulated by this node.
    NetEntity &spawn(EntityData data);
    /// Destroys an entity this node simulates. @return false for a ghost or an unknown id.
    bool destroy(NetEntityId id);
    [[nodiscard]] bool isAuthoritative(NetEntityId id) const noexcept;
    [[nodiscard]] bool isGhost(NetEntityId id) const noexcept;
    [[nodiscard]] std::size_t authoritativeCount() const noexcept;
    [[nodiscard]] std::size_t ghostCount() const noexcept { return world_.size() - authoritativeCount(); }

    [[nodiscard]] const ZoneDirectory &zones() const noexcept { return zones_; }
    [[nodiscard]] AuthorityHandoff &handoff() noexcept { return *handoff_; }
    [[nodiscard]] const SimNodeStats &stats() const noexcept { return stats_; }
    [[nodiscard]] SessionBridge &bridge() noexcept { return *bridge_; }

    // --- RPCs ----------------------------------------------------------------------------------------

    /// Bind RpcKind::Server handlers (calls of clients, relayed with their NodeId and subject to the
    /// ownership policy) and RpcKind::CrossNode handlers (calls of other nodes and of the layer).
    [[nodiscard]] RpcRouter &rpc() noexcept { return rpc_; }

    /// Calls a CrossNode RPC on the node that simulates `entity` (locally when it is this one).
    /// This is how game code acts on a ghost. With an invalid entity the call goes to the
    /// ReplicationLayer itself.
    Status callCrossNode(RpcId id, NetEntityId entity, std::span<const std::uint8_t> args);
    /// Calls a ClientRpc on one client, through the ReplicationLayer.
    Status callClient(NodeId client, RpcId id, NetEntityId entity, std::span<const std::uint8_t> args);
    /// Calls a MulticastRpc on every client that currently replicates `entity`.
    Status callMulticast(RpcId id, NetEntityId entity, std::span<const std::uint8_t> args);

private:
    SimNode(std::shared_ptr<SessionBridge> bridge, const SimNodeConfig &config);
    void onEvent(BridgeEvent &event, TimeUs now);
    void onMesh(std::span<const std::uint8_t> message, TimeUs now);
    void onGhostUpsert(ByteReader &in);
    void onRpc(ByteReader &in, RpcKind expected, TimeUs now);
    Status sendMesh(std::span<const std::uint8_t> message);
    void scanBorders(TimeUs now);
    void uploadState();

    std::shared_ptr<SessionBridge> bridge_;
    SimNodeConfig config_;
    PeerId layer_{};
    NodeId layerNode_{kInvalidNode};
    bool connected_{false};
    bool helloSent_{false};
    bool welcomed_{false};
    Tick tick_{0};

    EntityWorld world_;
    ZoneDirectory zones_;
    RpcRouter rpc_;
    std::unique_ptr<AuthorityHandoff> handoff_;
    /// Authoritative entities as last uploaded: the baseline of the next delta.
    std::unordered_map<NetEntityId, std::shared_ptr<const EntitySnapshot>> uploaded_;
    std::unordered_map<NetEntityId, TimeUs> handoffRetryAt_;
    TimeUs lastLoadReportUs_{0};
    SimNodeStats stats_;
    ByteWriter scratch_;
};

} // namespace cynodyr
