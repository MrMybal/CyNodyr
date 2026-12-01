#pragma once

/// @file ReplicationLayer.h
/// The hub of a server mesh. It decouples the clients from the nodes that simulate the world.
///
///   clients ──(one CyTransport session each)──▶ ReplicationLayer ◀──(mesh sessions)── SimNodes
///
/// A client keeps a single session, with the ReplicationLayer, for as long as it plays. Which
/// SimNode simulates its entity is invisible to it and can change at any moment (border crossing,
/// zone split or merge): the client is never disconnected, never reloads, never stops predicting.
///
/// What the layer does every tick:
///   - mirrors the authoritative state every SimNode uploads into one EntityWorld, and replicates
///     it to the clients exactly as a dedicated server would (interest management, delta snapshots,
///     bandwidth budgets: it embeds a ServerCore);
///   - routes each client's inputs and ServerRpcs to the node that simulates the client's entity,
///     and CrossNodeRpcs between nodes;
///   - decides which nodes need a ghost of which entity (GhostManager) and keeps the ghosts fresh;
///   - coordinates authority handoffs: while one is in flight it holds the entity's traffic, then
///     releases it, in order, to whichever node ends up with the entity;
///   - watches the load of the nodes and splits or merges zones (DynamicSplitter).
///
/// Two transport backends are used: one facing the clients, one facing the mesh. They are separate
/// networks in production (the internet, the datacentre).

#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/meshing/AuthorityHandoff.h>
#include <cynodyr/meshing/DynamicSplitter.h>
#include <cynodyr/meshing/GhostManager.h>
#include <cynodyr/meshing/ZoneDirectory.h>
#include <cynodyr/replication/NetEntity.h>
#include <cynodyr/replication/RpcRouter.h>
#include <cynodyr/topology/ClientServer.h>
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

struct ReplicationLayerConfig {
    NodeId nodeId{0xFFFF};          ///< Identity of the layer in the mesh.
    NodeId firstClientNode{0x10000}; ///< Client NodeIds start here, above every SimNode id.
    /// Client-facing replication (tick rate, interest, bandwidth, limits). nodeId and
    /// firstClientNode are taken from the fields above.
    ServerConfig clients{};
    GhostConfig ghosts{};
    SplitConfig splitter{};
    TimeUs splitterIntervalUs{250'000};
    std::size_t maxHeldPerEntity{4096}; ///< Messages held for one entity during a handoff.
    std::size_t maxEntitySize{16 * 1024};
    SessionBridgeOptions clientBridge{};
    SessionBridgeOptions meshBridge{};
};

struct ReplicationLayerCallbacks {
    std::function<bool(const PeerId &peer, std::span<const std::uint8_t> joinPayload)> onJoinRequest;
    std::function<void(const PeerId &peer, NodeId client)> onClientJoined;
    std::function<void(const PeerId &peer, NodeId client, ErrorCode reason)> onClientLeft;
    std::function<void(NodeId node)> onNodeRegistered;
    std::function<void(NodeId node)> onNodeLost;
    /// The directory changed because of a split or a merge.
    std::function<void(const SplitDecision &decision)> onZonesChanged;
};

struct ReplicationLayerStats {
    std::uint64_t entityUpdates{0};
    std::uint64_t rejectedUpdates{0};   ///< Uploads from a node that is not the entity's authority.
    std::uint64_t ghostUpdates{0};
    std::uint64_t inputsRouted{0};
    std::uint64_t rpcsRouted{0};
    std::uint64_t crossNodeRpcs{0};
    std::uint64_t unroutable{0};        ///< Traffic for an entity nobody simulates.
    std::uint64_t handoffsPrepared{0};
    std::uint64_t handoffsCommitted{0};
    std::uint64_t handoffsAborted{0};
    std::uint64_t messagesHeld{0};      ///< Messages queued during handoffs, then delivered in order.
    std::uint64_t splits{0};
    std::uint64_t merges{0};
};

class ReplicationLayer {
public:
    [[nodiscard]] static Result<std::unique_ptr<ReplicationLayer>>
    create(std::shared_ptr<cytransport::ITransportBackend> clientBackend,
           std::shared_ptr<cytransport::ITransportBackend> meshBackend, const ReplicationLayerConfig &config = {});
    ~ReplicationLayer();

    ReplicationLayerCallbacks callbacks;

    Status listenClients(std::string_view address = {});
    Status listenMesh(std::string_view address = {});

    /// One step: client and mesh intake, ghosts, split/merge decisions, replication to the clients.
    void tick(TimeUs now);

    // --- Zones ---------------------------------------------------------------------------------------

    [[nodiscard]] const ZoneDirectory &zones() const noexcept { return zones_; }
    /// Assigns a region of the world to a SimNode and publishes the directory.
    Result<ZoneId> addZone(const cyskalyr::DAabb &bounds, NodeId node);
    /// Edits the directory in place (`edit(ZoneDirectory &)`), then publishes it.
    void editZones(const std::function<void(ZoneDirectory &zones)> &edit);
    [[nodiscard]] DynamicSplitter &splitter() noexcept { return splitter_; }

    // --- Nodes ---------------------------------------------------------------------------------------

    [[nodiscard]] std::vector<NodeId> nodes() const;
    /// Registered nodes that simulate no zone: where a split can go.
    [[nodiscard]] std::vector<NodeId> idleNodes() const;
    [[nodiscard]] bool nodeRegistered(NodeId node) const { return peerOfNode_.count(node) != 0; }

    /// Recovery after a SimNode was lost (ReplicationLayerCallbacks::onNodeLost): hands every entity
    /// `lostNode` simulated to `newNode`, from the last state it uploaded. Reassign the lost node's
    /// zones first (editZones), so that the entities are not handed over again. What the lost node
    /// simulated after its last upload is gone; persistent entities should be reloaded from the
    /// database instead when that matters. @return the number of entities handed to `newNode`.
    std::size_t adoptOrphans(NodeId lostNode, NodeId newNode);

    /// Calls a CrossNode RPC on a SimNode (target entity invalid: addressed to the node itself).
    Status callNode(NodeId node, RpcId id, std::span<const std::uint8_t> args);
    /// CrossNode RPCs the SimNodes address to the layer (invalid target entity) are bound here.
    [[nodiscard]] RpcRouter &meshRpc() noexcept { return meshRpc_; }

    // --- Entities and clients ------------------------------------------------------------------------

    /// Every entity of the mesh, as last uploaded by its authority.
    [[nodiscard]] const EntityWorld &world() const noexcept { return clients_->world(); }
    /// The node that simulates `entity` now; kInvalidNode when unknown.
    [[nodiscard]] NodeId authorityOf(NetEntityId entity) const;
    [[nodiscard]] const GhostManager &ghosts() const noexcept { return ghosts_; }

    /// The client-facing server: clients, views, client RPCs. Its input, RPC-forwarding and
    /// join/leave callbacks belong to the layer (use ReplicationLayerCallbacks instead).
    [[nodiscard]] ServerCore &clients() noexcept { return *clients_; }

    /// Declares the entity `client` plays: its inputs go to the node that simulates that entity, its
    /// ServerRpcs without a target too, and its view follows it.
    void setControlledEntity(const PeerId &client, NetEntityId entity);

    [[nodiscard]] const ReplicationLayerStats &stats() const noexcept { return stats_; }

private:
    struct PendingHandoff {
        std::uint64_t id{0};
        NodeId from{kInvalidNode};
        NodeId to{kInvalidNode};
        std::vector<std::vector<std::uint8_t>> held;
    };

    ReplicationLayer(std::shared_ptr<SessionBridge> clientBridge, std::shared_ptr<SessionBridge> meshBridge,
                     const ReplicationLayerConfig &config);

    void onMeshEvent(BridgeEvent &event, TimeUs now);
    void onMeshMessage(const PeerId &peer, NodeId node, std::span<const std::uint8_t> message, TimeUs now);
    void onEntityUpdate(NodeId node, ByteReader &in);
    void onEntityRemove(NodeId node, ByteReader &in);
    void onHandoff(NodeId node, std::span<const std::uint8_t> message);
    void onNodeLost(const PeerId &peer);
    void publishZones();
    void updateGhosts();
    void sendGhost(NetEntityId id, NodeId node, const NetEntity &entity);
    void runSplitter(TimeUs now);
    Status sendToNode(NodeId node, std::span<const std::uint8_t> message);
    /// Delivers a mesh message to the node that simulates `entity`, or holds it during a handoff.
    void routeToEntity(NetEntityId entity, std::vector<std::uint8_t> message);

    std::shared_ptr<SessionBridge> clientBridge_;
    std::shared_ptr<SessionBridge> meshBridge_;
    ReplicationLayerConfig config_;
    std::unique_ptr<ServerCore> clients_;
    ZoneDirectory zones_;
    GhostManager ghosts_;
    DynamicSplitter splitter_;
    RpcRouter meshRpc_;

    std::unordered_map<PeerId, NodeId> nodeOfPeer_;
    std::unordered_map<NodeId, PeerId> peerOfNode_;
    std::unordered_map<NetEntityId, NodeId> authority_;
    std::unordered_map<NetEntityId, PendingHandoff> pending_;
    std::unordered_map<PeerId, NetEntityId> controlled_;
    /// Per entity and holder node: the version last sent as a ghost (0: a full state is due).
    std::unordered_map<NetEntityId, std::unordered_map<NodeId, std::shared_ptr<const EntitySnapshot>>> ghostSent_;
    std::unordered_map<NetEntityId, std::uint32_t> ghostEvaluated_;
    std::uint64_t ghostZonesVersion_{0};
    TimeUs lastSplitterUs_{0};
    ReplicationLayerStats stats_;
    std::vector<GhostChange> ghostChanges_;
    ByteWriter scratch_;
};

} // namespace cynodyr
