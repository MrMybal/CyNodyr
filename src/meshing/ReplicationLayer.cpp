#include <cynodyr/meshing/ReplicationLayer.h>
#include "Trace.h"

#include <cynodyr/replication/SnapshotCodec.h>
#include <cynodyr/transport/ChannelMap.h>

#include <algorithm>
#include <utility>

namespace cynodyr {

namespace {
const EntityData &emptyEntity() {
    static const EntityData empty{};
    return empty;
}
} // namespace

ReplicationLayer::ReplicationLayer(std::shared_ptr<SessionBridge> clientBridge,
                                   std::shared_ptr<SessionBridge> meshBridge, const ReplicationLayerConfig &config)
    : clientBridge_(std::move(clientBridge)), meshBridge_(std::move(meshBridge)), config_(config),
      ghosts_(config.ghosts), splitter_(config.splitter) {
    ServerConfig serverConfig = config.clients;
    serverConfig.nodeId = config.nodeId;
    serverConfig.firstClientNode = config.firstClientNode;
    clients_ = std::make_unique<ServerCore>(clientBridge_, serverConfig);

    clients_->callbacks.onJoinRequest = [this](const PeerId &peer, std::span<const std::uint8_t> payload) {
        return !callbacks.onJoinRequest || callbacks.onJoinRequest(peer, payload);
    };
    clients_->callbacks.onClientJoined = [this](const PeerId &peer, NodeId client) {
        if (callbacks.onClientJoined) {
            callbacks.onClientJoined(peer, client);
        }
    };
    clients_->callbacks.onClientLeft = [this](const PeerId &peer, NodeId client, ErrorCode reason) {
        controlled_.erase(peer);
        if (callbacks.onClientLeft) {
            callbacks.onClientLeft(peer, client, reason);
        }
    };
    // Inputs go to whichever node simulates the client's entity right now.
    clients_->callbacks.onInput = [this](const PeerId &peer, NodeId client, Tick inputTick,
                                         std::span<const std::uint8_t> input) {
        const auto it = controlled_.find(peer);
        if (it == controlled_.end()) {
            ++stats_.unroutable;
            return;
        }
        ByteWriter message(input.size() + 24);
        message.u8(static_cast<std::uint8_t>(MeshMsg::ClientInput));
        message.u32(client);
        message.varU(it->second.value);
        message.varU(inputTick);
        message.bytes(input);
        ++stats_.inputsRouted;
        routeToEntity(it->second, message.take());
    };
    // So do the ServerRpcs the layer does not handle itself.
    clients_->callbacks.onUnboundServerRpc = [this](const PeerId &peer, NodeId client, const RpcRouter::Call &call,
                                                    bool reliable) {
        NetEntityId target = call.entity;
        if (!target.valid()) {
            const auto it = controlled_.find(peer);
            if (it != controlled_.end()) {
                target = it->second;
            }
        }
        if (!target.valid()) {
            ++stats_.unroutable;
            return Status{ErrorCode::NotFound};
        }
        ByteWriter message(call.args.size() + 32);
        message.u8(static_cast<std::uint8_t>(MeshMsg::ServerRpc));
        message.u32(client);
        message.u8(reliable ? 1 : 0);
        RpcRouter::encode(message, RpcKind::Server, call.id, call.entity, call.args);
        ++stats_.rpcsRouted;
        routeToEntity(target, message.take());
        return Status{};
    };
}

ReplicationLayer::~ReplicationLayer() = default;

Result<std::unique_ptr<ReplicationLayer>>
ReplicationLayer::create(std::shared_ptr<cytransport::ITransportBackend> clientBackend,
                         std::shared_ptr<cytransport::ITransportBackend> meshBackend,
                         const ReplicationLayerConfig &config) {
    if (config.nodeId == kInvalidNode || config.firstClientNode <= config.nodeId) {
        return ErrorCode::InvalidArgument;
    }
    auto clientBridge = SessionBridge::create(std::move(clientBackend), config.clientBridge);
    if (!clientBridge) {
        return clientBridge.code();
    }
    auto meshBridge = SessionBridge::create(std::move(meshBackend), config.meshBridge);
    if (!meshBridge) {
        return meshBridge.code();
    }
    return std::unique_ptr<ReplicationLayer>(
        new ReplicationLayer(std::move(clientBridge).value(), std::move(meshBridge).value(), config));
}

Status ReplicationLayer::listenClients(std::string_view address) { return clientBridge_->listen(address); }
Status ReplicationLayer::listenMesh(std::string_view address) { return meshBridge_->listen(address); }

std::vector<NodeId> ReplicationLayer::nodes() const {
    std::vector<NodeId> out;
    for (const auto &[node, peer] : peerOfNode_) {
        out.push_back(node);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<NodeId> ReplicationLayer::idleNodes() const {
    std::vector<NodeId> out;
    for (const auto &[node, peer] : peerOfNode_) {
        if (!zones_.ownsAny(node)) {
            out.push_back(node);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

NodeId ReplicationLayer::authorityOf(NetEntityId entity) const {
    const auto it = authority_.find(entity);
    return it == authority_.end() ? kInvalidNode : it->second;
}

void ReplicationLayer::setControlledEntity(const PeerId &client, NetEntityId entity) {
    controlled_[client] = entity;
    clients_->setViewEntity(client, entity);
}

Status ReplicationLayer::sendToNode(NodeId node, std::span<const std::uint8_t> message) {
    const auto it = peerOfNode_.find(node);
    if (it == peerOfNode_.end()) {
        return ErrorCode::NotFound;
    }
    return meshBridge_->sendMessage(it->second, StreamKind::Mesh, message);
}

void ReplicationLayer::routeToEntity(NetEntityId entity, std::vector<std::uint8_t> message) {
    const auto pending = pending_.find(entity);
    if (pending != pending_.end()) {
        // A handoff is in flight: whoever ends up simulating the entity gets this, in order.
        if (pending->second.held.size() < config_.maxHeldPerEntity) {
            pending->second.held.push_back(std::move(message));
            ++stats_.messagesHeld;
        } else {
            ++stats_.unroutable;
        }
        return;
    }
    const auto authority = authority_.find(entity);
    if (authority == authority_.end() || !sendToNode(authority->second, message)) {
        ++stats_.unroutable;
    }
}

Status ReplicationLayer::callNode(NodeId node, RpcId id, std::span<const std::uint8_t> args) {
    ByteWriter message(args.size() + 32);
    message.u8(static_cast<std::uint8_t>(MeshMsg::CrossNodeRpc));
    message.u32(config_.nodeId);
    RpcRouter::encode(message, RpcKind::CrossNode, id, NetEntityId{}, args);
    return sendToNode(node, message.view());
}

// ---------------------------------------------------------------------------------------------------
// Zones
// ---------------------------------------------------------------------------------------------------

Result<ZoneId> ReplicationLayer::addZone(const cyskalyr::DAabb &bounds, NodeId node) {
    auto added = zones_.addZone(bounds, node);
    if (added) {
        publishZones();
    }
    return added;
}

void ReplicationLayer::editZones(const std::function<void(ZoneDirectory &zones)> &edit) {
    const std::uint64_t before = zones_.version();
    edit(zones_);
    if (zones_.version() != before) {
        publishZones();
    }
}

void ReplicationLayer::publishZones() {
    ByteWriter message(64 + zones_.zones().size() * 64);
    message.u8(static_cast<std::uint8_t>(MeshMsg::Directory));
    zones_.write(message);
    for (const auto &[node, peer] : peerOfNode_) {
        (void)meshBridge_->sendMessage(peer, StreamKind::Mesh, message.view());
    }
}

// ---------------------------------------------------------------------------------------------------
// Tick
// ---------------------------------------------------------------------------------------------------

void ReplicationLayer::tick(TimeUs now) {
    CYNODYR_SCOPE("ReplicationLayer::tick");
    clients_->beginTick(now);
    clientBridge_->poll([this, now](BridgeEvent &event) { clients_->handleEvent(event, now); });
    meshBridge_->poll([this, now](BridgeEvent &event) { onMeshEvent(event, now); });
    updateGhosts();
    if (now - lastSplitterUs_ >= config_.splitterIntervalUs) {
        lastSplitterUs_ = now;
        runSplitter(now);
    }
    clients_->replicate(now);
}

void ReplicationLayer::onMeshEvent(BridgeEvent &event, TimeUs now) {
    switch (event.type) {
    case BridgeEvent::Type::Disconnected:
        onNodeLost(event.peer);
        break;
    case BridgeEvent::Type::Message:
        if (event.stream == StreamKind::Mesh) {
            const auto it = nodeOfPeer_.find(event.peer);
            onMeshMessage(event.peer, it == nodeOfPeer_.end() ? kInvalidNode : it->second, event.payload, now);
        }
        break;
    default:
        break;
    }
}

void ReplicationLayer::onMeshMessage(const PeerId &peer, NodeId node, std::span<const std::uint8_t> message,
                                     TimeUs now) {
    ByteReader in(message);
    const auto type = static_cast<MeshMsg>(in.u8());
    if (type == MeshMsg::NodeHello) {
        const NodeId claimed = in.u32();
        if (!in.ok() || claimed == kInvalidNode || claimed > 0xFFFFu || claimed == config_.nodeId ||
            peerOfNode_.count(claimed) != 0 || node != kInvalidNode) {
            meshBridge_->disconnect(peer); // malformed, or the id is taken
            return;
        }
        nodeOfPeer_[peer] = claimed;
        peerOfNode_[claimed] = peer;
        ByteWriter welcome(8);
        welcome.u8(static_cast<std::uint8_t>(MeshMsg::NodeWelcome));
        welcome.u32(config_.nodeId);
        welcome.u16(clients_->config().tickRate);
        (void)meshBridge_->sendMessage(peer, StreamKind::Mesh, welcome.view());
        ByteWriter directory;
        directory.u8(static_cast<std::uint8_t>(MeshMsg::Directory));
        zones_.write(directory);
        (void)meshBridge_->sendMessage(peer, StreamKind::Mesh, directory.view());
        ghostZonesVersion_ = ~zones_.version(); // a new node may need ghosts: re-evaluate everything
        if (callbacks.onNodeRegistered) {
            callbacks.onNodeRegistered(claimed);
        }
        return;
    }
    if (node == kInvalidNode) {
        return; // nothing is accepted before the hello
    }
    switch (type) {
    case MeshMsg::EntityUpdate:
        onEntityUpdate(node, in);
        break;
    case MeshMsg::EntityRemove:
        onEntityRemove(node, in);
        break;
    case MeshMsg::LoadReport: {
        NodeLoad load;
        load.entityCount = static_cast<std::size_t>(in.varU());
        load.tickTimeMs = in.f64();
        load.reportedUs = now;
        if (in.ok()) {
            splitter_.reportLoad(node, load);
        }
        break;
    }
    case MeshMsg::ClientRpc: {
        const NodeId client = in.u32();
        RpcRouter::Call call;
        if (in.ok() && RpcRouter::decode(in.rest(), call) && call.kind == RpcKind::Client) {
            const PeerId target = clients_->peerOf(client);
            if (!target.isNull()) {
                (void)clients_->sendClientRpc(target, call.id, call.entity, call.args);
            }
        }
        break;
    }
    case MeshMsg::MulticastRpc: {
        RpcRouter::Call call;
        if (RpcRouter::decode(in.rest(), call) && call.kind == RpcKind::Multicast) {
            (void)clients_->sendMulticastRpc(call.id, call.entity, call.args);
        }
        break;
    }
    case MeshMsg::CrossNodeRpc: {
        (void)in.u32(); // the origin a node claims is not trusted: the session says who it is
        RpcRouter::Call call;
        if (!in.ok() || !RpcRouter::decode(in.rest(), call) || call.kind != RpcKind::CrossNode) {
            break;
        }
        ++stats_.crossNodeRpcs;
        if (!call.entity.valid()) {
            RpcContext context;
            context.senderNode = node;
            context.now = now;
            (void)meshRpc_.dispatch(call, context); // addressed to the layer itself
            break;
        }
        ByteWriter forward(call.args.size() + 32);
        forward.u8(static_cast<std::uint8_t>(MeshMsg::CrossNodeRpc));
        forward.u32(node);
        RpcRouter::encode(forward, RpcKind::CrossNode, call.id, call.entity, call.args);
        routeToEntity(call.entity, forward.take());
        break;
    }
    case MeshMsg::Handoff:
        onHandoff(node, in.rest());
        break;
    default:
        break;
    }
}

void ReplicationLayer::onEntityUpdate(NodeId node, ByteReader &in) {
    const NetEntityId id{in.varU()};
    std::uint32_t version = static_cast<std::uint32_t>(in.varUBounded(0xFFFFFFFFu));
    const bool full = in.u8() != 0;
    if (!in.ok() || !id.valid()) {
        return;
    }
    EntityWorld &world = clients_->world();
    NetEntity *entity = world.find(id);
    const auto authority = authority_.find(id);
    if (authority != authority_.end() && authority->second != node) {
        ++stats_.rejectedUpdates; // only the node that simulates an entity may describe it
        return;
    }
    if (!full && entity == nullptr) {
        ++stats_.rejectedUpdates;
        return;
    }
    EntityData data;
    if (!snapshot::decodeEntity(full ? emptyEntity() : entity->data, in, defaultNetSerializer(), config_.maxEntitySize,
                                data)) {
        ++stats_.rejectedUpdates;
        return;
    }
    data.authority = node;
    ++stats_.entityUpdates;
    if (entity == nullptr) {
        authority_[id] = node;
        world.adopt(id, data, version);
        return;
    }
    // Versions only grow in the mirror: that is what lets a client follow an entity across nodes.
    version = std::max(version, entity->version + 1);
    entity->data = std::move(data);
    world.setVersion(*entity, version);
}

void ReplicationLayer::onEntityRemove(NodeId node, ByteReader &in) {
    const NetEntityId id{in.varU()};
    const auto authority = authority_.find(id);
    if (!in.ok() || authority == authority_.end() || authority->second != node) {
        return;
    }
    authority_.erase(authority);
    clients_->world().destroy(id);
    pending_.erase(id);
    ghostEvaluated_.erase(id);
    ghostChanges_.clear();
    ghosts_.remove(id, ghostChanges_);
    for (const GhostChange &change : ghostChanges_) {
        ByteWriter message(12);
        message.u8(static_cast<std::uint8_t>(MeshMsg::GhostRemove));
        message.varU(id.value);
        (void)sendToNode(change.node, message.view());
    }
    ghostSent_.erase(id);
}

void ReplicationLayer::onHandoff(NodeId node, std::span<const std::uint8_t> message) {
    ByteReader in(message);
    HandoffHeader header;
    if (!HandoffHeader::read(in, header)) {
        return;
    }
    // A node may only speak for itself: as the source, or as the destination.
    const bool fromSource = header.type == HandoffMsg::Prepare || header.type == HandoffMsg::Commit ||
                            header.type == HandoffMsg::Abort;
    if (node != (fromSource ? header.from : header.to)) {
        return;
    }
    const auto forward = [&](NodeId recipient) {
        ByteWriter out(message.size() + 1);
        out.u8(static_cast<std::uint8_t>(MeshMsg::Handoff));
        out.raw(message);
        return sendToNode(recipient, out.view());
    };
    const auto releaseHeld = [&](PendingHandoff &handoff, NodeId recipient) {
        for (const auto &held : handoff.held) {
            if (!sendToNode(recipient, held)) {
                ++stats_.unroutable;
            }
        }
    };
    switch (header.type) {
    case HandoffMsg::Prepare: {
        const auto authority = authority_.find(header.entity);
        const bool valid = authority != authority_.end() && authority->second == header.from &&
                           peerOfNode_.count(header.to) != 0 && pending_.count(header.entity) == 0;
        if (!valid) {
            ByteWriter nack(32);
            nack.u8(static_cast<std::uint8_t>(MeshMsg::Handoff));
            HandoffHeader refusal = header;
            refusal.type = HandoffMsg::PrepareNack;
            refusal.write(nack);
            (void)sendToNode(header.from, nack.view());
            return;
        }
        // From now on the entity's inputs and RPCs wait here.
        pending_[header.entity] = PendingHandoff{header.handoffId, header.from, header.to, {}};
        ++stats_.handoffsPrepared;
        (void)forward(header.to);
        return;
    }
    case HandoffMsg::PrepareAck:
    case HandoffMsg::PrepareNack:
    case HandoffMsg::CommitAck:
        (void)forward(header.from);
        return;
    case HandoffMsg::Commit: {
        const auto it = pending_.find(header.entity);
        if (it == pending_.end() || it->second.id != header.handoffId || peerOfNode_.count(header.to) == 0) {
            // The destination is gone (or the handoff was cancelled here) but the source has already
            // let the entity go: return it to the source, which takes it back.
            ByteWriter bounce(message.size() + 1);
            bounce.u8(static_cast<std::uint8_t>(MeshMsg::Handoff));
            HandoffHeader{HandoffMsg::Commit, header.handoffId, header.entity, header.to, header.from}.write(bounce);
            bounce.raw(in.rest());
            (void)sendToNode(header.from, bounce.view());
            if (it != pending_.end() && it->second.id == header.handoffId) {
                releaseHeld(it->second, header.from); // after the commit: the source simulates it again
                pending_.erase(it);
            }
            ++stats_.handoffsAborted;
            return;
        }
        // The switch: the destination simulates the entity from here on. It receives the commit
        // first, then everything that was held, in the order it arrived.
        authority_[header.entity] = header.to;
        (void)forward(header.to);
        releaseHeld(it->second, header.to);
        pending_.erase(it);
        ++stats_.handoffsCommitted;
        // The destination no longer holds a ghost (it holds the entity); the source keeps its copy
        // as a ghost if it is still close to the border, and is told to drop it otherwise.
        auto sent = ghostSent_.find(header.entity);
        if (sent != ghostSent_.end()) {
            sent->second.erase(header.to);
        }
        ghostEvaluated_.erase(header.entity); // re-evaluated on this very tick
        const NetEntity *entity = clients_->world().find(header.entity);
        if (entity != nullptr) {
            ghostChanges_.clear();
            ghosts_.update(header.entity, entity->data.state.position, header.to, zones_, ghostChanges_);
            for (const GhostChange &change : ghostChanges_) {
                if (!change.added && change.node != header.to) {
                    ByteWriter remove(12);
                    remove.u8(static_cast<std::uint8_t>(MeshMsg::GhostRemove));
                    remove.varU(header.entity.value);
                    (void)sendToNode(change.node, remove.view());
                    ghostSent_[header.entity].erase(change.node);
                }
            }
            if (!ghosts_.holds(header.entity, header.from)) {
                ByteWriter remove(12);
                remove.u8(static_cast<std::uint8_t>(MeshMsg::GhostRemove));
                remove.varU(header.entity.value);
                (void)sendToNode(header.from, remove.view());
            }
        }
        return;
    }
    case HandoffMsg::Abort: {
        const auto it = pending_.find(header.entity);
        if (it != pending_.end() && it->second.id == header.handoffId) {
            releaseHeld(it->second, header.from); // the source keeps the entity: it gets what waited
            pending_.erase(it);
            ++stats_.handoffsAborted;
        }
        (void)forward(header.to);
        return;
    }
    }
}

void ReplicationLayer::onNodeLost(const PeerId &peer) {
    CYNODYR_SCOPE("ReplicationLayer::onNodeLost");
    const auto it = nodeOfPeer_.find(peer);
    if (it == nodeOfPeer_.end()) {
        return;
    }
    const NodeId node = it->second;
    nodeOfPeer_.erase(it);
    peerOfNode_.erase(node);
    splitter_.forgetNode(node);
    ghosts_.forgetNode(node);
    for (auto &[id, holders] : ghostSent_) {
        holders.erase(node);
    }
    // Handoffs it took part in cannot complete: whatever was held goes to the surviving source.
    for (auto pending = pending_.begin(); pending != pending_.end();) {
        if (pending->second.from != node && pending->second.to != node) {
            ++pending;
            continue;
        }
        if (pending->second.from != node) {
            // The destination died: the source keeps the entity. It is sent a refusal, which cancels
            // the handoff if it has not committed yet. What is held stays held until the source
            // answers: with an Abort (it still simulates the entity) or with the Commit it had
            // already emitted, which is returned to it. Either way it gets the held traffic after.
            ByteWriter nack(32);
            nack.u8(static_cast<std::uint8_t>(MeshMsg::Handoff));
            HandoffHeader{HandoffMsg::PrepareNack, pending->second.id, pending->first, pending->second.from, node}
                .write(nack);
            (void)sendToNode(pending->second.from, nack.view());
            ++pending;
            continue;
        }
        ++stats_.handoffsAborted;
        pending = pending_.erase(pending);
    }
    if (callbacks.onNodeLost) {
        callbacks.onNodeLost(node); // its zones and entities are the application's to reassign
    }
}

std::size_t ReplicationLayer::adoptOrphans(NodeId lostNode, NodeId newNode) {
    if (peerOfNode_.count(lostNode) != 0 || peerOfNode_.count(newNode) == 0) {
        return 0;
    }
    std::size_t adopted = 0;
    const EntityWorld &world = clients_->world();
    for (auto &[id, node] : authority_) {
        const NetEntity *entity = node == lostNode ? world.find(id) : nullptr;
        if (entity == nullptr) {
            continue;
        }
        // The same message that ends a handoff: the node starts simulating the entity from this state.
        ByteWriter message(256);
        message.u8(static_cast<std::uint8_t>(MeshMsg::Handoff));
        HandoffHeader{HandoffMsg::Commit, 0, id, lostNode, newNode}.write(message);
        message.u32(entity->version);
        ByteWriter body;
        snapshot::encodeEntity(emptyEntity(), entity->data, defaultNetSerializer(), body);
        message.bytes(body.view());
        message.bytes({});
        if (sendToNode(newNode, message.view())) {
            node = newNode;
            ghostEvaluated_.erase(id);
            ++adopted;
        }
    }
    return adopted;
}

// ---------------------------------------------------------------------------------------------------
// Ghosts
// ---------------------------------------------------------------------------------------------------

void ReplicationLayer::sendGhost(NetEntityId id, NodeId node, const NetEntity &entity) {
    auto &last = ghostSent_[id][node];
    if (last && last->version == entity.version) {
        return;
    }
    scratch_.clear();
    scratch_.u8(static_cast<std::uint8_t>(MeshMsg::GhostUpsert));
    scratch_.varU(id.value);
    scratch_.varU(entity.version);
    scratch_.u8(last ? 0 : 1);
    snapshot::encodeEntity(last ? last->data : emptyEntity(), entity.data, defaultNetSerializer(), scratch_);
    if (sendToNode(node, scratch_.view())) {
        last = clients_->world().snapshotOf(entity);
        ++stats_.ghostUpdates;
    }
}

void ReplicationLayer::updateGhosts() {
    CYNODYR_SCOPE("ReplicationLayer::updateGhosts");
    const EntityWorld &world = clients_->world();
    const bool zonesChanged = ghostZonesVersion_ != zones_.version();
    ghostZonesVersion_ = zones_.version();
    for (const auto &[id, entity] : world.entities()) {
        std::uint32_t &evaluated = ghostEvaluated_[id];
        if (!zonesChanged && evaluated == entity.version) {
            continue; // neither the entity nor the map moved
        }
        evaluated = entity.version;
        const auto authority = authority_.find(id);
        if (authority == authority_.end()) {
            continue;
        }
        ghostChanges_.clear();
        ghosts_.update(id, entity.data.state.position, authority->second, zones_, ghostChanges_);
        for (const GhostChange &change : ghostChanges_) {
            if (change.added) {
                ghostSent_[id].erase(change.node); // a new holder starts from a full state
            } else {
                ByteWriter remove(12);
                remove.u8(static_cast<std::uint8_t>(MeshMsg::GhostRemove));
                remove.varU(id.value);
                (void)sendToNode(change.node, remove.view());
                const auto sent = ghostSent_.find(id);
                if (sent != ghostSent_.end()) {
                    sent->second.erase(change.node);
                }
            }
        }
        for (const NodeId holder : ghosts_.holdersOf(id)) {
            sendGhost(id, holder, entity);
        }
    }
}

// ---------------------------------------------------------------------------------------------------
// Dynamic split / merge
// ---------------------------------------------------------------------------------------------------

void ReplicationLayer::runSplitter(TimeUs now) {
    CYNODYR_SCOPE("ReplicationLayer::runSplitter");
    const std::vector<NodeId> idle = idleNodes();
    const SplitDecision decision = splitter_.evaluate(now, zones_, clients_->world(), idle);
    if (decision.kind == SplitDecision::Kind::None) {
        return;
    }
    if (decision.kind == SplitDecision::Kind::Split) {
        if (!zones_.split(decision.zone, decision.axis, decision.coordinate, decision.targetNode)) {
            return;
        }
        ++stats_.splits;
    } else {
        if (!zones_.merge(decision.zone, decision.absorbed)) {
            return;
        }
        ++stats_.merges;
    }
    splitter_.applied(decision, now);
    // The nodes learn the new map; the entities standing on the wrong side of it migrate by
    // ordinary handoffs, started by the nodes that hold them.
    publishZones();
    if (callbacks.onZonesChanged) {
        callbacks.onZonesChanged(decision);
    }
}

} // namespace cynodyr
