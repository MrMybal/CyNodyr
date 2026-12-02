#include <cynodyr/meshing/SimNode.h>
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

SimNode::SimNode(std::shared_ptr<SessionBridge> bridge, const SimNodeConfig &config)
    : bridge_(std::move(bridge)), config_(config), world_(config.nodeId) {
    AuthorityHandoff::Hooks hooks;
    hooks.send = [this](std::span<const std::uint8_t> message) {
        ByteWriter out(message.size() + 1);
        out.u8(static_cast<std::uint8_t>(MeshMsg::Handoff));
        out.raw(message);
        (void)sendMesh(out.view());
    };
    hooks.accept = [this](NetEntityId entity, NodeId from) {
        return !callbacks.acceptHandoff || callbacks.acceptHandoff(entity, from);
    };
    hooks.preCommit = [this](NetEntityId entity, NodeId to, AuthorityHandoff::PreCommitDone done) {
        if (callbacks.preCommit) {
            callbacks.preCommit(entity, to, std::move(done));
        } else {
            done(Status{}, {});
        }
    };
    hooks.release = [this](NetEntityId id, NodeId to, EntityData &data, std::uint32_t &version) {
        NetEntity *entity = world_.find(id);
        if (entity == nullptr || entity->data.authority != config_.nodeId) {
            return false;
        }
        data = entity->data;
        version = entity->version;
        // Demoted in the same step: from now on the local copy is a ghost of the destination's.
        entity->data.authority = to;
        uploaded_.erase(id);
        if (callbacks.onEntityReleased) {
            callbacks.onEntityReleased(id, to);
        }
        return true;
    };
    hooks.acquire = [this](NetEntityId id, NodeId from, const EntityData &data, std::uint32_t version,
                           std::span<const std::uint8_t> extra) {
        NetEntity *entity = world_.find(id);
        if (entity == nullptr) {
            entity = world_.adopt(id, data, version + 1);
        } else {
            // Promote the ghost. The version stays above both copies so that every observer of the
            // entity takes the next update as newer.
            entity->data = data;
            world_.setVersion(*entity, std::max(entity->version, version) + 1);
        }
        if (entity != nullptr) {
            entity->data.authority = config_.nodeId;
        }
        uploaded_.erase(id); // the first upload after a handoff is a full state
        handoffRetryAt_.erase(id);
        if (callbacks.onEntityAcquired) {
            callbacks.onEntityAcquired(id, from, extra);
        }
    };
    hooks.finished = [this](NetEntityId entity, NodeId to, bool committed) {
        if (!committed) {
            handoffRetryAt_[entity] = monotonicNowUs() + config_.handoffRetryUs;
        }
        if (callbacks.onHandoffFinished) {
            callbacks.onHandoffFinished(entity, to, committed);
        }
    };
    handoff_ = std::make_unique<AuthorityHandoff>(config.nodeId, config.handoff, std::move(hooks));
}

SimNode::~SimNode() = default;

Result<std::unique_ptr<SimNode>> SimNode::create(std::shared_ptr<cytransport::ITransportBackend> backend,
                                                 const SimNodeConfig &config) {
    if (config.nodeId == kInvalidNode || config.nodeId > 0xFFFFu || config.tickRate == 0) {
        return ErrorCode::InvalidArgument;
    }
    auto bridge = SessionBridge::create(std::move(backend), config.bridge);
    if (!bridge) {
        return bridge.code();
    }
    return std::unique_ptr<SimNode>(new SimNode(std::move(bridge).value(), config));
}

Status SimNode::connect(const PeerId &replicationLayer, std::string_view address) {
    layer_ = replicationLayer;
    return bridge_->connect(replicationLayer, address);
}

Status SimNode::sendMesh(std::span<const std::uint8_t> message) {
    return connected_ ? bridge_->sendMessage(layer_, StreamKind::Mesh, message) : Status{ErrorCode::Disconnected};
}

NetEntity &SimNode::spawn(EntityData data) {
    data.authority = config_.nodeId;
    return world_.spawn(data);
}

bool SimNode::destroy(NetEntityId id) {
    if (!isAuthoritative(id) || handoff_->outgoing(id)) {
        return false;
    }
    return world_.destroy(id);
}

bool SimNode::isAuthoritative(NetEntityId id) const noexcept {
    const NetEntity *entity = world_.find(id);
    return entity != nullptr && entity->data.authority == config_.nodeId;
}

bool SimNode::isGhost(NetEntityId id) const noexcept {
    const NetEntity *entity = world_.find(id);
    return entity != nullptr && entity->data.authority != config_.nodeId;
}

std::size_t SimNode::authoritativeCount() const noexcept {
    std::size_t count = 0;
    for (const auto &[id, entity] : world_.entities()) {
        count += entity.data.authority == config_.nodeId ? 1 : 0;
    }
    return count;
}

// ---------------------------------------------------------------------------------------------------
// Tick
// ---------------------------------------------------------------------------------------------------

void SimNode::tick(TimeUs now, const std::function<void(Tick tick)> &simulate) {
    CYNODYR_SCOPE("SimNode::tick");
    bridge_->poll([this, now](BridgeEvent &event) { onEvent(event, now); });
    if (connected_ && !helloSent_) {
        helloSent_ = true;
        ByteWriter hello(8);
        hello.u8(static_cast<std::uint8_t>(MeshMsg::NodeHello));
        hello.u32(config_.nodeId);
        (void)sendMesh(hello.view());
    }
    ++tick_;
    if (simulate) {
        const TimeUs started = monotonicNowUs();
        simulate(tick_);
        const double ms = static_cast<double>(monotonicNowUs() - started) / 1000.0;
        stats_.tickTimeMs = stats_.tickTimeMs * 0.9 + ms * 0.1;
    }
    if (!welcomed_) {
        return;
    }
    scanBorders(now);
    handoff_->update(now);
    uploadState();
    if (now - lastLoadReportUs_ >= config_.loadReportIntervalUs) {
        lastLoadReportUs_ = now;
        ByteWriter report(24);
        report.u8(static_cast<std::uint8_t>(MeshMsg::LoadReport));
        report.varU(authoritativeCount());
        report.f64(stats_.tickTimeMs);
        report.u32(tick_);
        (void)sendMesh(report.view());
    }
}

void SimNode::onEvent(BridgeEvent &event, TimeUs now) {
    if (event.peer != layer_) {
        return;
    }
    switch (event.type) {
    case BridgeEvent::Type::Connected:
        connected_ = true;
        helloSent_ = false;
        break;
    case BridgeEvent::Type::Disconnected:
    case BridgeEvent::Type::ConnectFailed:
        connected_ = false;
        welcomed_ = false;
        uploaded_.clear(); // a new layer session starts from full states
        break;
    case BridgeEvent::Type::Message:
        if (event.stream == StreamKind::Mesh) {
            onMesh(event.payload, now);
        }
        break;
    case BridgeEvent::Type::Datagram:
        break;
    }
}

void SimNode::onMesh(std::span<const std::uint8_t> message, TimeUs now) {
    ByteReader in(message);
    const auto type = static_cast<MeshMsg>(in.u8());
    switch (type) {
    case MeshMsg::NodeWelcome:
        layerNode_ = in.u32();
        welcomed_ = in.ok();
        break;
    case MeshMsg::Directory:
        if (zones_.read(in) && callbacks.onZonesChanged) {
            callbacks.onZonesChanged();
        }
        break;
    case MeshMsg::GhostUpsert:
        onGhostUpsert(in);
        break;
    case MeshMsg::GhostRemove: {
        const NetEntityId id{in.varU()};
        // Never drop an entity this node simulates: the notice can cross a handoff.
        if (in.ok() && isGhost(id)) {
            world_.destroy(id);
            if (callbacks.onGhostRemoved) {
                callbacks.onGhostRemoved(id);
            }
        }
        break;
    }
    case MeshMsg::ClientInput: {
        const NodeId client = in.u32();
        const NetEntityId id{in.varU()};
        const Tick inputTick = static_cast<Tick>(in.varUBounded(0xFFFFFFFFu));
        const auto input = in.bytes(4096);
        if (!in.ok()) {
            break;
        }
        if (!isAuthoritative(id)) {
            ++stats_.misrouted;
            break;
        }
        ++stats_.inputsApplied;
        if (callbacks.onInput) {
            callbacks.onInput(client, id, inputTick, input);
        }
        if (NetEntity *entity = world_.find(id); entity != nullptr && entity->data.lastInputTick != inputTick) {
            entity->data.lastInputTick = inputTick; // the state and its anchor travel together
            world_.touch(*entity);
        }
        break;
    }
    case MeshMsg::ServerRpc:
        onRpc(in, RpcKind::Server, now);
        break;
    case MeshMsg::CrossNodeRpc:
        onRpc(in, RpcKind::CrossNode, now);
        break;
    case MeshMsg::Handoff:
        handoff_->onMessage(in.rest(), now);
        break;
    default:
        break;
    }
}

void SimNode::onGhostUpsert(ByteReader &in) {
    const NetEntityId id{in.varU()};
    const std::uint32_t version = static_cast<std::uint32_t>(in.varUBounded(0xFFFFFFFFu));
    const bool full = in.u8() != 0;
    if (!in.ok() || !id.valid()) {
        return;
    }
    NetEntity *entity = world_.find(id);
    if (entity != nullptr && entity->data.authority == config_.nodeId) {
        return; // this node simulates it now: the copy on its way is obsolete
    }
    if (!full && entity == nullptr) {
        return; // a delta for a ghost that was dropped meanwhile; the next full state restores it
    }
    EntityData data;
    if (!snapshot::decodeEntity(full ? emptyEntity() : entity->data, in, defaultNetSerializer(), config_.maxEntitySize,
                                data) ||
        data.authority == config_.nodeId) {
        return;
    }
    ++stats_.ghostUpdates;
    if (entity == nullptr) {
        if (world_.adopt(id, data, version) != nullptr && callbacks.onGhostAdded) {
            callbacks.onGhostAdded(id);
        }
        return;
    }
    entity->data = std::move(data);
    world_.setVersion(*entity, version);
}

void SimNode::onRpc(ByteReader &in, RpcKind expected, TimeUs now) {
    const NodeId sender = in.u32();
    const bool reliable = expected == RpcKind::CrossNode || in.u8() != 0;
    RpcRouter::Call call;
    if (!in.ok() || !RpcRouter::decode(in.rest(), call) || call.kind != expected) {
        ++rpc_.stats().rejectedMalformed;
        return;
    }
    const RpcPolicy *policy = rpc_.policyOf(call.kind, call.id);
    if (policy == nullptr) {
        ++rpc_.stats().rejectedUnknown;
        return;
    }
    if (call.entity.valid() && !isAuthoritative(call.entity)) {
        ++stats_.misrouted; // the entity moved on while the call was in flight
        return;
    }
    if (expected == RpcKind::Server && policy->requireOwnership) {
        const NetEntity *entity = world_.find(call.entity);
        if (entity == nullptr || entity->data.owner != sender) {
            ++rpc_.stats().rejectedPermission;
            return;
        }
    }
    RpcContext context;
    context.senderNode = sender;
    context.reliable = reliable;
    context.now = now;
    (void)rpc_.dispatch(call, context);
}

void SimNode::scanBorders(TimeUs now) {
    CYNODYR_SCOPE("SimNode::scanBorders");
    if (zones_.empty()) {
        return;
    }
    std::size_t started = 0;
    for (const auto &[id, entity] : world_.entities()) {
        if (started >= config_.maxHandoffsPerTick) {
            break;
        }
        if (entity.data.authority != config_.nodeId || (entity.data.flags & EntityFlags::PinnedToNode) != 0 ||
            handoff_->outgoing(id)) {
            continue;
        }
        const Zone *zone = zones_.zoneAt(entity.data.state.position);
        if (zone == nullptr || zone->node == config_.nodeId || zone->node == kInvalidNode ||
            cyskalyr::depthInside(zone->bounds, entity.data.state.position) < config_.handoffHysteresis) {
            continue;
        }
        const auto retry = handoffRetryAt_.find(id);
        if (retry != handoffRetryAt_.end()) {
            if (now < retry->second) {
                continue;
            }
            handoffRetryAt_.erase(retry);
        }
        if (handoff_->begin(id, zone->node, now)) {
            ++started;
        }
    }
}

void SimNode::uploadState() {
    CYNODYR_SCOPE("SimNode::uploadState");
    for (const auto &[id, entity] : world_.entities()) {
        if (entity.data.authority != config_.nodeId) {
            continue;
        }
        auto &last = uploaded_[id];
        if (last && last->version == entity.version) {
            continue;
        }
        scratch_.clear();
        scratch_.u8(static_cast<std::uint8_t>(MeshMsg::EntityUpdate));
        scratch_.varU(id.value);
        scratch_.varU(entity.version);
        scratch_.u8(last ? 0 : 1);
        snapshot::encodeEntity(last ? last->data : emptyEntity(), entity.data, defaultNetSerializer(), scratch_);
        if (!sendMesh(scratch_.view())) {
            return; // disconnected or saturated: retried on the next tick from the same baseline
        }
        last = world_.snapshotOf(entity);
        ++stats_.updatesSent;
    }
    // What was uploaded and no longer exists here was destroyed (a handoff erases its entry itself).
    for (auto it = uploaded_.begin(); it != uploaded_.end();) {
        if (!it->second) {
            it = uploaded_.erase(it); // the upload above did not go through
            continue;
        }
        if (isAuthoritative(it->first)) {
            ++it;
            continue;
        }
        scratch_.clear();
        scratch_.u8(static_cast<std::uint8_t>(MeshMsg::EntityRemove));
        scratch_.varU(it->first.value);
        (void)sendMesh(scratch_.view());
        it = uploaded_.erase(it);
    }
}

// ---------------------------------------------------------------------------------------------------
// RPCs
// ---------------------------------------------------------------------------------------------------

Status SimNode::callCrossNode(RpcId id, NetEntityId entity, std::span<const std::uint8_t> args) {
    if (entity.valid() && isAuthoritative(entity)) {
        // The target is simulated here: no network involved.
        RpcRouter::Call call{RpcKind::CrossNode, id, entity, args};
        RpcContext context;
        context.senderNode = config_.nodeId;
        context.now = monotonicNowUs();
        return rpc_.dispatch(call, context);
    }
    ByteWriter message(args.size() + 32);
    message.u8(static_cast<std::uint8_t>(MeshMsg::CrossNodeRpc));
    message.u32(config_.nodeId);
    RpcRouter::encode(message, RpcKind::CrossNode, id, entity, args);
    return sendMesh(message.view());
}

Status SimNode::callClient(NodeId client, RpcId id, NetEntityId entity, std::span<const std::uint8_t> args) {
    ByteWriter message(args.size() + 32);
    message.u8(static_cast<std::uint8_t>(MeshMsg::ClientRpc));
    message.u32(client);
    RpcRouter::encode(message, RpcKind::Client, id, entity, args);
    return sendMesh(message.view());
}

Status SimNode::callMulticast(RpcId id, NetEntityId entity, std::span<const std::uint8_t> args) {
    ByteWriter message(args.size() + 32);
    message.u8(static_cast<std::uint8_t>(MeshMsg::MulticastRpc));
    RpcRouter::encode(message, RpcKind::Multicast, id, entity, args);
    return sendMesh(message.view());
}

} // namespace cynodyr
