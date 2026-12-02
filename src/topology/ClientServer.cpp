#include <cynodyr/topology/ClientServer.h>
#include "Trace.h"

#include <cyskalyr/core/Scalar.h>

#include <algorithm>
#include <utility>

namespace cynodyr {

namespace {

constexpr std::uint8_t kClientFrameKind = 1;
constexpr std::uint8_t kAuthorityFrameKind = 1;
constexpr std::size_t kMaxAuthorityStatesPerFrame = 64;
constexpr std::size_t kMaxQueuedInputs = 128;
constexpr TimeUs kKickGraceUs = 2'000'000; // time the kick notice has to cross a lossy link

void writeState(ByteWriter &out, const EntityState &state) {
    out.vec3d(state.position);
    out.f32(state.rotation.x);
    out.f32(state.rotation.y);
    out.f32(state.rotation.z);
    out.f32(state.rotation.w);
    out.f32(state.velocity.x);
    out.f32(state.velocity.y);
    out.f32(state.velocity.z);
    out.bytes(state.payload);
}

[[nodiscard]] bool readState(ByteReader &in, std::size_t maxPayload, EntityState &state) {
    state.position = in.vec3d();
    state.rotation.x = in.f32();
    state.rotation.y = in.f32();
    state.rotation.z = in.f32();
    state.rotation.w = in.f32();
    state.velocity.x = in.f32();
    state.velocity.y = in.f32();
    state.velocity.z = in.f32();
    const auto payload = in.bytes(maxPayload);
    state.payload.assign(payload.begin(), payload.end());
    return in.ok();
}

} // namespace

// ---------------------------------------------------------------------------------------------------
// ServerCore
// ---------------------------------------------------------------------------------------------------

ServerCore::ServerCore(std::shared_ptr<SessionBridge> bridge, const ServerConfig &config,
                       const INetSerializer &serializer)
    : bridge_(std::move(bridge)), config_(config), serializer_(&serializer), world_(config.nodeId),
      interest_(config.interest), datagramLimiter_(config.datagramLimit), rpcLimiter_(config.rpcLimit),
      controlLimiter_(config.controlLimit), bulkLimiter_(config.bulkLimit),
      nextClientNode_(config.firstClientNode != 0 ? config.firstClientNode : config.nodeId + 1) {
    if (config_.tickRate == 0) {
        config_.tickRate = 60;
    }
    if (config_.interestRefreshTicks == 0) {
        config_.interestRefreshTicks = 1;
    }
}

TimeUs ServerCore::serverTimeUs(TimeUs now) const noexcept {
    const TimeUs period = tickPeriodUs();
    return static_cast<TimeUs>(tick_) * period + std::clamp<TimeUs>(now - tickStartUs_, 0, period);
}

ServerCore::Client *ServerCore::findClient(const PeerId &peer) {
    const auto it = clients_.find(peer);
    return it == clients_.end() ? nullptr : &it->second;
}

const ServerCore::Client *ServerCore::findClient(const PeerId &peer) const {
    const auto it = clients_.find(peer);
    return it == clients_.end() ? nullptr : &it->second;
}

std::size_t ServerCore::clientCount() const noexcept {
    std::size_t count = 0;
    for (const auto &[peer, client] : clients_) {
        count += client.joined ? 1 : 0;
    }
    return count;
}

std::vector<PeerId> ServerCore::clients() const {
    std::vector<PeerId> out;
    for (const auto &[peer, client] : clients_) {
        if (client.joined) {
            out.push_back(peer);
        }
    }
    return out;
}

NodeId ServerCore::nodeOf(const PeerId &peer) const {
    const Client *client = findClient(peer);
    return client != nullptr && client->joined ? client->node : kInvalidNode;
}

PeerId ServerCore::peerOf(NodeId node) const {
    for (const auto &[peer, client] : clients_) {
        if (client.joined && client.node == node) {
            return peer;
        }
    }
    return {};
}

const ClientStats *ServerCore::statsOf(const PeerId &peer) const {
    const Client *client = findClient(peer);
    return client == nullptr ? nullptr : &client->stats;
}

bool ServerCore::synchronized(const PeerId &peer) const {
    const Client *client = findClient(peer);
    return client != nullptr && client->joined && !client->relevanceDirty && client->sender->synchronized(world_);
}

std::size_t ServerCore::trackedCount(const PeerId &peer) const {
    const Client *client = findClient(peer);
    return client == nullptr ? 0 : client->sender->trackedCount();
}

void ServerCore::setView(const PeerId &peer, const cyskalyr::DVec3 &position, std::uint32_t layerMask) {
    if (Client *client = findClient(peer)) {
        client->view.position = position;
        client->view.layerMask = layerMask;
        client->viewEntity = {};
        client->hasView = true;
    }
}

void ServerCore::setViewEntity(const PeerId &peer, NetEntityId entity, std::uint32_t layerMask) {
    if (Client *client = findClient(peer)) {
        client->viewEntity = entity;
        client->view.layerMask = layerMask;
        client->hasView = true;
    }
}

void ServerCore::reserveNode(const PeerId &peer, NodeId node) {
    reserved_[peer] = node;
    reserveNodesUpTo(node);
}

void ServerCore::reserveNodesUpTo(NodeId node) noexcept { nextClientNode_ = std::max(nextClientNode_, node + 1); }

void ServerCore::beginTick(TimeUs now) {
    CYNODYR_SCOPE("ServerCore::beginTick");
    ++tick_;
    tickStartUs_ = now;
    std::vector<std::pair<PeerId, ErrorCode>> drop;
    for (const auto &[peer, client] : clients_) {
        if (client.kicked && now >= client.kickAtUs) {
            drop.emplace_back(peer, client.kickReason);
        } else if (!client.joined && !client.kicked && now - client.connectedUs > config_.joinTimeoutUs) {
            drop.emplace_back(peer, ErrorCode::Timeout);
        }
    }
    for (const auto &[peer, reason] : drop) {
        bridge_->disconnect(peer);
        removeClient(peer, reason);
    }
}

void ServerCore::removeClient(const PeerId &peer, ErrorCode reason) {
    const auto it = clients_.find(peer);
    if (it == clients_.end()) {
        return;
    }
    const bool joined = it->second.joined;
    const NodeId node = it->second.node;
    clients_.erase(it);
    datagramLimiter_.forget(peer);
    rpcLimiter_.forget(peer);
    controlLimiter_.forget(peer);
    bulkLimiter_.forget(peer);
    if (joined && callbacks.onClientLeft) {
        callbacks.onClientLeft(peer, node, reason);
    }
}

void ServerCore::violation(Client &client, ErrorCode reason) {
    CYNODYR_COUNT(violations, 1);
    CYNODYR_LOG(Warning, "Protocol", "Client frame rejected");
    ++client.stats.violations;
    if (callbacks.onViolation) {
        callbacks.onViolation(client.peer, reason);
    }
    if (config_.maxViolations != 0 && client.stats.violations >= config_.maxViolations && !client.kicked) {
        kick(client.peer, ErrorCode::RateLimited);
    }
}

void ServerCore::kick(const PeerId &peer, ErrorCode reason) {
    Client *client = findClient(peer);
    if (client == nullptr || client->kicked) {
        return;
    }
    ByteWriter message(4);
    message.u8(static_cast<std::uint8_t>(ControlMsg::Kick));
    message.u8(static_cast<std::uint8_t>(reason));
    (void)bridge_->sendMessage(peer, StreamKind::Control, message.view());
    // The close is abrupt: leave the message a moment to reach the client.
    client->kicked = true;
    client->kickReason = reason;
    client->kickAtUs = monotonicNowUs() + kKickGraceUs;
}

void ServerCore::handleEvent(BridgeEvent &event, TimeUs now) {
    CYNODYR_SCOPE("ServerCore::handleEvent");
    switch (event.type) {
    case BridgeEvent::Type::Connected: {
        Client &client = clients_[event.peer];
        client = Client{};
        client.peer = event.peer;
        client.connectedUs = now;
        client.sender = std::make_unique<SnapshotSender>(*serializer_, config_.snapshot);
        client.budget = BandwidthBudget(config_.bandwidth);
        client.slot = nextSlot_++;
        return;
    }
    case BridgeEvent::Type::Disconnected:
        removeClient(event.peer, event.reason);
        return;
    case BridgeEvent::Type::ConnectFailed:
        return;
    case BridgeEvent::Type::Datagram: {
        Client *client = findClient(event.peer);
        if (client == nullptr || client->kicked) {
            return;
        }
        if (!datagramLimiter_.allow(event.peer, now)) {
            violation(*client, ErrorCode::RateLimited);
            return;
        }
        if (!client->joined) {
            return; // nothing is accepted before the join
        }
        switch (event.channel) {
        case DatagramChannel::Input:
            onInputFrame(*client, event.payload);
            break;
        case DatagramChannel::Unreliable:
            onUnreliable(*client, event.payload, now);
            break;
        case DatagramChannel::AuthorityState:
            onAuthorityState(*client, event.payload);
            break;
        default:
            break;
        }
        return;
    }
    case BridgeEvent::Type::Message: {
        Client *client = findClient(event.peer);
        if (client == nullptr || client->kicked) {
            return;
        }
        switch (event.stream) {
        case StreamKind::Control:
            onControl(*client, event.payload, now);
            break;
        case StreamKind::Rpc:
            if (client->joined) {
                onRpcFrame(*client, event.payload, true, now);
            }
            break;
        case StreamKind::Bulk:
            if (!bulkLimiter_.allow(event.peer, now)) {
                violation(*client, ErrorCode::RateLimited);
            } else if (client->joined && callbacks.onBulk) {
                callbacks.onBulk(client->peer, client->node, event.payload);
            }
            break;
        case StreamKind::Mesh:
            violation(*client, ErrorCode::PermissionDenied); // clients do not speak the mesh protocol
            break;
        }
        return;
    }
    }
}

void ServerCore::onControl(Client &client, std::span<const std::uint8_t> message, TimeUs now) {
    if (!controlLimiter_.allow(client.peer, now)) {
        violation(client, ErrorCode::RateLimited);
        return;
    }
    ByteReader body(message);
    const auto type = static_cast<ControlMsg>(body.u8());
    if (!body.ok()) {
        violation(client, ErrorCode::Malformed);
        return;
    }
    if (type == ControlMsg::JoinRequest) {
        onJoin(client, body, now);
        return;
    }
    if (!client.joined || !callbacks.onControl || !callbacks.onControl(client.peer, client.node, type, body)) {
        violation(client, ErrorCode::Malformed);
    }
}

void ServerCore::onJoin(Client &client, ByteReader &body, TimeUs now) {
    const NodeId requested = body.u32();
    const auto payload = body.bytes(config_.maxJoinPayload);
    if (!body.ok() || !body.atEnd() || client.joined) {
        violation(client, ErrorCode::Malformed);
        return;
    }
    ErrorCode refusal = ErrorCode::Ok;
    if (clientCount() >= config_.maxClients) {
        refusal = ErrorCode::Unavailable;
    } else if (callbacks.onJoinRequest && !callbacks.onJoinRequest(client.peer, payload)) {
        refusal = ErrorCode::PermissionDenied;
    }
    if (refusal != ErrorCode::Ok) {
        ByteWriter reject(4);
        reject.u8(static_cast<std::uint8_t>(ControlMsg::JoinReject));
        reject.u8(static_cast<std::uint8_t>(refusal));
        (void)bridge_->sendMessage(client.peer, StreamKind::Control, reject.view());
        client.kicked = true;
        client.kickReason = refusal;
        client.kickAtUs = now + kKickGraceUs;
        return;
    }
    // A NodeId is honoured only when the server reserved it for this very peer.
    const auto reserved = reserved_.find(client.peer);
    if (reserved != reserved_.end() && (requested == kInvalidNode || requested == reserved->second)) {
        client.node = reserved->second;
    } else {
        client.node = nextClientNode_++;
    }
    client.joined = true;
    client.relevanceDirty = true;

    ByteWriter accept(32);
    accept.u8(static_cast<std::uint8_t>(ControlMsg::JoinAccept));
    accept.u32(client.node);
    accept.u32(config_.nodeId);
    accept.u16(config_.tickRate);
    accept.u32(tick_);
    (void)bridge_->sendMessage(client.peer, StreamKind::Control, accept.view());
    if (callbacks.onClientJoined) {
        callbacks.onClientJoined(client.peer, client.node);
    }
}

void ServerCore::onInputFrame(Client &client, std::span<const std::uint8_t> frame) {
    CYNODYR_SCOPE("ServerCore::onInputFrame");
    ByteReader in(frame);
    if (in.u8() != kClientFrameKind) {
        violation(client, ErrorCode::Malformed);
        return;
    }
    const std::uint64_t rttMs = in.varUBounded(60'000);
    if (!in.ok() || !client.sender->onAck(in)) {
        violation(client, ErrorCode::Malformed);
        return;
    }
    client.reportedRttMs = static_cast<double>(rttMs);
    const std::uint64_t count = in.varUBounded(config_.maxInputsPerFrame);
    if (!in.ok()) {
        violation(client, ErrorCode::Malformed);
        return;
    }
    ++client.stats.inputFrames;
    const PeerId peer = client.peer;
    const NodeId node = client.node;
    for (std::uint64_t i = 0; i < count; ++i) {
        const Tick inputTick = static_cast<Tick>(in.varUBounded(0xFFFFFFFFu));
        const auto input = in.bytes(config_.maxInputSize);
        if (!in.ok()) {
            if (Client *again = findClient(peer)) {
                violation(*again, ErrorCode::Malformed);
            }
            return;
        }
        Client *current = findClient(peer); // the callback below may have dropped the client
        if (current == nullptr) {
            return;
        }
        if (inputTick <= current->lastInputTick) {
            continue; // redundant copy of an input already delivered
        }
        current->lastInputTick = inputTick;
        ++current->stats.inputs;
        if (callbacks.onInput) {
            callbacks.onInput(peer, node, inputTick, input);
        }
    }
}

void ServerCore::onUnreliable(Client &client, std::span<const std::uint8_t> frame, TimeUs now) {
    ByteReader in(frame);
    const auto type = static_cast<UnreliableMsg>(in.u8());
    if (!in.ok()) {
        violation(client, ErrorCode::Malformed);
        return;
    }
    if (type == UnreliableMsg::Ping) {
        ByteWriter pong(24);
        pong.u8(static_cast<std::uint8_t>(UnreliableMsg::Pong));
        if (!ClockSync::writePong(in, serverTimeUs(now), pong)) {
            violation(client, ErrorCode::Malformed);
            return;
        }
        (void)bridge_->sendDatagram(client.peer, DatagramChannel::Unreliable, pong.view());
    } else if (type == UnreliableMsg::Rpc) {
        onRpcFrame(client, in.rest(), false, now);
    } else {
        violation(client, ErrorCode::Malformed);
    }
}

void ServerCore::onRpcFrame(Client &client, std::span<const std::uint8_t> frame, bool reliable, TimeUs now) {
    CYNODYR_SCOPE("ServerCore::onRpcFrame");
    RpcRouter::Call call;
    if (!RpcRouter::decode(frame, call)) {
        ++rpc_.stats().rejectedMalformed;
        violation(client, ErrorCode::Malformed);
        return;
    }
    if (call.kind != RpcKind::Server) {
        ++rpc_.stats().rejectedPermission; // a client may only call ServerRpcs
        violation(client, ErrorCode::PermissionDenied);
        return;
    }
    const RpcPolicy *policy = rpc_.policyOf(RpcKind::Server, call.id);
    if (!rpcLimiter_.allow(client.peer, now, policy != nullptr ? policy->cost : 1.0)) {
        ++rpc_.stats().rejectedRateLimited;
        violation(client, ErrorCode::RateLimited);
        return;
    }
    if (policy == nullptr) {
        if (callbacks.onUnboundServerRpc) {
            (void)callbacks.onUnboundServerRpc(client.peer, client.node, call, reliable);
        } else {
            ++rpc_.stats().rejectedUnknown;
            violation(client, ErrorCode::NotFound);
        }
        return;
    }
    if (policy->requireOwnership) {
        const NetEntity *entity = world_.find(call.entity);
        if (entity == nullptr || entity->data.owner != client.node) {
            ++rpc_.stats().rejectedPermission;
            violation(client, ErrorCode::PermissionDenied);
            return;
        }
    }
    RpcContext context;
    context.senderPeer = client.peer;
    context.senderNode = client.node;
    context.reliable = reliable;
    context.now = now;
    (void)rpc_.dispatch(call, context);
}

void ServerCore::onAuthorityState(Client &client, std::span<const std::uint8_t> frame) {
    if (!config_.allowClientAuthority) {
        violation(client, ErrorCode::PermissionDenied);
        return;
    }
    ByteReader in(frame);
    if (in.u8() != kAuthorityFrameKind) {
        violation(client, ErrorCode::Malformed);
        return;
    }
    const std::uint64_t count = in.varUBounded(kMaxAuthorityStatesPerFrame);
    for (std::uint64_t i = 0; i < count; ++i) {
        const NetEntityId id{in.varU()};
        EntityState state;
        if (!in.ok() || !readState(in, config_.snapshot.maxPayloadSize, state)) {
            violation(client, ErrorCode::Malformed);
            return;
        }
        const NetEntity *entity = world_.find(id);
        if (entity == nullptr || entity->data.authority != client.node) {
            // Not a violation by itself: authority may just have moved while this was in flight.
            ++rejectedAuthorityStates_;
            continue;
        }
        (void)world_.setState(id, state);
    }
}

void ServerCore::refreshRelevance(Client &client) {
    relevanceScratch_.clear();
    const double tickRate = static_cast<double>(config_.tickRate);
    if (config_.fullRelevance) {
        for (const auto &[id, entity] : world_.entities()) {
            relevanceScratch_.push_back({id, 0.0, tickRate});
        }
    } else {
        Observer observer = client.view;
        if (!client.hasView) {
            observer.rangeScale = 0.0; // no viewpoint: only AlwaysRelevant entities
        } else if (client.viewEntity.valid()) {
            if (const NetEntity *entity = world_.find(client.viewEntity)) {
                observer.position = entity->data.state.position;
                client.view.position = observer.position;
            }
        }
        interest_.query(observer, relevanceScratch_);
        for (Relevance &r : relevanceScratch_) {
            const NetEntity *entity = world_.find(r.id);
            if (entity != nullptr && entity->data.owner == client.node) {
                r.hz = tickRate; // what a client controls is always refreshed at full rate
            } else if (r.hz > tickRate) {
                r.hz = tickRate;
            }
        }
    }
    client.sender->setRelevant(relevanceScratch_, interest_.minRate());
    client.relevanceDirty = false;
}

void ServerCore::replicate(TimeUs now) {
    CYNODYR_SCOPE("ServerCore::replicate");
    CYNODYR_VALUE(serverEntities, world_.size());
    if (!config_.fullRelevance) {
        interest_.syncFrom(world_);
    }
    const double dt = 1.0 / static_cast<double>(config_.tickRate);
    for (auto &[peer, client] : clients_) {
        if (!client.joined || client.kicked) {
            continue;
        }
        const cytransport::LinkMetrics metrics = bridge_->metrics(peer);
        client.budget.update(metrics, now);
        client.stats.currentBps = client.budget.currentBps();
        const double rttMs = std::max(metrics.rttMs, client.reportedRttMs);
        client.stats.rttMs = rttMs;
        const TimeUs resend =
            rttMs > 0.0 ? static_cast<TimeUs>(rttMs * 1500.0) + 2 * tickPeriodUs() : TimeUs{100'000};
        client.sender->setResendDelay(std::clamp<TimeUs>(resend, 60'000, 1'500'000));

        if (client.relevanceDirty || (tick_ + client.slot) % config_.interestRefreshTicks == 0) {
            refreshRelevance(client);
        }
        client.sender->beginTick(dt);

        const std::size_t mtu = std::min(bridge_->maxDatagramSize(peer), config_.maxSnapshotBytes);
        for (std::size_t sent = 0; sent < config_.maxPacketsPerTick; ++sent) {
            const std::size_t available = client.budget.available();
            if (mtu < 64 || available < config_.packetOverheadBytes + std::min(mtu, config_.minPacketFillBytes)) {
                break;
            }
            const std::size_t maxBytes = std::min(mtu, available - config_.packetOverheadBytes);
            if (!client.sender->buildPacket(world_, tick_, client.lastInputTick, now, maxBytes, mtu,
                                            packetScratch_)) {
                break;
            }
            const Status status = bridge_->sendDatagram(peer, DatagramChannel::Snapshot, packetScratch_.view());
            client.budget.consume(packetScratch_.size() + config_.packetOverheadBytes);
            ++client.stats.snapshotPackets;
            client.stats.snapshotBytes += packetScratch_.size();
            if (!status) {
                break;
            }
        }
    }
}

Status ServerCore::sendClientRpc(const PeerId &peer, RpcId id, NetEntityId entity, std::span<const std::uint8_t> args,
                                 bool reliable) {
    ByteWriter frame(args.size() + 24);
    if (!reliable) {
        frame.u8(static_cast<std::uint8_t>(UnreliableMsg::Rpc));
    }
    RpcRouter::encode(frame, RpcKind::Client, id, entity, args);
    return reliable ? bridge_->sendMessage(peer, StreamKind::Rpc, frame.view())
                    : bridge_->sendDatagram(peer, DatagramChannel::Unreliable, frame.view());
}

std::size_t ServerCore::sendMulticastRpc(RpcId id, NetEntityId entity, std::span<const std::uint8_t> args,
                                         bool reliable) {
    ByteWriter frame(args.size() + 24);
    if (!reliable) {
        frame.u8(static_cast<std::uint8_t>(UnreliableMsg::Rpc));
    }
    RpcRouter::encode(frame, RpcKind::Multicast, id, entity, args);
    std::size_t recipients = 0;
    for (const auto &[peer, client] : clients_) {
        if (!client.joined || client.kicked) {
            continue;
        }
        if (entity.valid() && !config_.fullRelevance && !client.sender->knows(entity)) {
            continue; // filtered by interest: this client does not see the entity
        }
        const Status status = reliable ? bridge_->sendMessage(peer, StreamKind::Rpc, frame.view())
                                       : bridge_->sendDatagram(peer, DatagramChannel::Unreliable, frame.view());
        recipients += status.ok() ? 1 : 0;
    }
    return recipients;
}

Status ServerCore::sendControl(const PeerId &peer, std::span<const std::uint8_t> message) {
    return bridge_->sendMessage(peer, StreamKind::Control, message);
}

void ServerCore::broadcastControl(std::span<const std::uint8_t> message) {
    for (const auto &[peer, client] : clients_) {
        if (client.joined && !client.kicked) {
            (void)bridge_->sendMessage(peer, StreamKind::Control, message);
        }
    }
}

// ---------------------------------------------------------------------------------------------------
// ClientCore
// ---------------------------------------------------------------------------------------------------

ClientCore::ClientCore(std::shared_ptr<SessionBridge> bridge, const ClientConfig &config,
                       const INetSerializer &serializer)
    : bridge_(std::move(bridge)), config_(config), receiver_(serializer, config.snapshot), clock_(config.clock) {}

double ClientCore::serverTickNow(TimeUs now) const noexcept {
    return static_cast<double>(clock_.serverTimeUs(now)) * static_cast<double>(tickRate_) / 1'000'000.0;
}

Status ClientCore::connect(const PeerId &server, std::string_view address, std::span<const std::uint8_t> joinPayload,
                           NodeId requestedNode) {
    if (state_ != State::Idle) {
        return ErrorCode::AlreadyExists;
    }
    server_ = server;
    joinPayload_.assign(joinPayload.begin(), joinPayload.end());
    requestedNode_ = requestedNode;
    stateTimed_ = false;
    if (bridge_->isConnected(server)) {
        state_ = State::Joining;
        sendJoin();
        return {};
    }
    const Status status = bridge_->connect(server, address);
    if (!status) {
        return status;
    }
    state_ = State::Connecting;
    return {};
}

void ClientCore::leave(bool closeSession) {
    if (closeSession && state_ != State::Idle) {
        bridge_->disconnect(server_);
    }
    state_ = State::Idle;
    localNode_ = kInvalidNode;
    serverNode_ = kInvalidNode;
    inputs_.clear();
    ackedInputTick_ = 0;
    authority_.clear();
    clock_.reset();
    if (closeSession) {
        receiver_.clear();
    } else {
        receiver_.resetStream(); // the replicas survive: the next host continues from them
    }
}

void ClientCore::sendJoin() {
    ByteWriter request(joinPayload_.size() + 16);
    request.u8(static_cast<std::uint8_t>(ControlMsg::JoinRequest));
    request.u32(requestedNode_);
    request.bytes(joinPayload_);
    (void)bridge_->sendMessage(server_, StreamKind::Control, request.view());
}

void ClientCore::fail(ErrorCode reason) {
    const bool wasActive = state_ != State::Idle;
    state_ = State::Idle;
    localNode_ = kInvalidNode;
    inputs_.clear();
    ackedInputTick_ = 0;
    clock_.reset();
    if (wasActive && callbacks.onDisconnected) {
        callbacks.onDisconnected(reason);
    }
}

void ClientCore::handleEvent(BridgeEvent &event, TimeUs now) {
    if (state_ == State::Idle || event.peer != server_) {
        return;
    }
    switch (event.type) {
    case BridgeEvent::Type::Connected:
        if (state_ == State::Connecting) {
            state_ = State::Joining;
            stateTimed_ = false;
            sendJoin();
        }
        return;
    case BridgeEvent::Type::ConnectFailed:
    case BridgeEvent::Type::Disconnected:
        fail(event.reason == ErrorCode::Ok ? ErrorCode::Disconnected : event.reason);
        return;
    case BridgeEvent::Type::Datagram:
        if (state_ != State::Joined) {
            return;
        }
        if (event.channel == DatagramChannel::Snapshot) {
            onSnapshot(event.payload);
        } else if (event.channel == DatagramChannel::Unreliable) {
            ByteReader in(event.payload);
            const auto type = static_cast<UnreliableMsg>(in.u8());
            if (type == UnreliableMsg::Pong) {
                (void)clock_.onPong(in, now);
            } else if (type == UnreliableMsg::Rpc) {
                onRpcFrame(in.rest(), false, now);
            }
        }
        return;
    case BridgeEvent::Type::Message:
        if (event.stream == StreamKind::Control) {
            onControl(event.payload, now);
        } else if (event.stream == StreamKind::Rpc && state_ == State::Joined) {
            onRpcFrame(event.payload, true, now);
        } else if (event.stream == StreamKind::Bulk && state_ == State::Joined && callbacks.onBulk) {
            callbacks.onBulk(event.payload);
        }
        return;
    }
}

void ClientCore::onControl(std::span<const std::uint8_t> message, TimeUs) {
    ByteReader body(message);
    const auto type = static_cast<ControlMsg>(body.u8());
    switch (type) {
    case ControlMsg::JoinAccept: {
        const NodeId node = body.u32();
        const NodeId serverNode = body.u32();
        const std::uint16_t tickRate = body.u16();
        (void)body.u32(); // server tick at admission
        if (!body.ok() || state_ != State::Joining || node == kInvalidNode || tickRate == 0) {
            return;
        }
        localNode_ = node;
        serverNode_ = serverNode;
        tickRate_ = tickRate;
        state_ = State::Joined;
        if (callbacks.onJoined) {
            callbacks.onJoined(localNode_);
        }
        return;
    }
    case ControlMsg::JoinReject:
    case ControlMsg::Kick: {
        const auto reason = static_cast<ErrorCode>(body.u8());
        bridge_->disconnect(server_);
        fail(body.ok() && reason != ErrorCode::Ok ? reason : ErrorCode::PermissionDenied);
        return;
    }
    default:
        if (state_ == State::Joined && callbacks.onControl) {
            (void)callbacks.onControl(type, body);
        }
        return;
    }
}

void ClientCore::onSnapshot(std::span<const std::uint8_t> packet) {
    CYNODYR_SCOPE("ClientCore::onSnapshot");
    SnapshotHeader header;
    changes_.clear();
    const Status status = receiver_.onPacket(packet, header, changes_);
    if (status.code() == ErrorCode::OutOfRange) {
        return; // stale packet
    }
    if (!status) {
        bridge_->disconnect(server_);
        fail(ErrorCode::Malformed);
        return;
    }
    ++snapshotsApplied_;
    snapshotBytes_ += packet.size();
    ackedInputTick_ = std::max(ackedInputTick_, header.lastInputTick);
    while (!inputs_.empty() && inputs_.front().tick <= ackedInputTick_) {
        inputs_.pop_front();
    }
    for (const NetEntityId id : changes_.despawned) {
        authority_.erase(id);
        if (callbacks.onDespawn) {
            callbacks.onDespawn(id);
        }
    }
    for (const NetEntityId id : changes_.spawned) {
        const Replica *replica = receiver_.find(id);
        if (replica != nullptr && callbacks.onSpawn) {
            callbacks.onSpawn(*replica);
        }
    }
    for (const NetEntityId id : changes_.updated) {
        const Replica *replica = receiver_.find(id);
        if (replica != nullptr && callbacks.onUpdate) {
            callbacks.onUpdate(*replica);
        }
    }
    if (callbacks.onSnapshot) {
        callbacks.onSnapshot(header);
    }
}

void ClientCore::onRpcFrame(std::span<const std::uint8_t> frame, bool reliable, TimeUs now) {
    RpcRouter::Call call;
    if (!RpcRouter::decode(frame, call)) {
        ++rpc_.stats().rejectedMalformed;
        return;
    }
    if (call.kind != RpcKind::Client && call.kind != RpcKind::Multicast) {
        ++rpc_.stats().rejectedPermission;
        return;
    }
    RpcContext context;
    context.senderPeer = server_;
    context.senderNode = serverNode_;
    context.reliable = reliable;
    context.now = now;
    (void)rpc_.dispatch(call, context);
}

void ClientCore::pushInput(Tick inputTick, std::span<const std::uint8_t> input) {
    if (input.size() > config_.maxInputSize || (!inputs_.empty() && inputTick <= inputs_.back().tick)) {
        return;
    }
    inputs_.push_back({inputTick, std::vector<std::uint8_t>(input.begin(), input.end())});
    while (inputs_.size() > kMaxQueuedInputs) {
        inputs_.pop_front();
    }
}

Status ClientCore::sendServerRpc(RpcId id, NetEntityId entity, std::span<const std::uint8_t> args, bool reliable) {
    if (state_ != State::Joined) {
        return ErrorCode::Disconnected;
    }
    ByteWriter frame(args.size() + 24);
    if (!reliable) {
        frame.u8(static_cast<std::uint8_t>(UnreliableMsg::Rpc));
    }
    RpcRouter::encode(frame, RpcKind::Server, id, entity, args);
    return reliable ? bridge_->sendMessage(server_, StreamKind::Rpc, frame.view())
                    : bridge_->sendDatagram(server_, DatagramChannel::Unreliable, frame.view());
}

Status ClientCore::sendControl(std::span<const std::uint8_t> message) {
    return state_ == State::Joined ? bridge_->sendMessage(server_, StreamKind::Control, message)
                                   : Status{ErrorCode::Disconnected};
}

Status ClientCore::sendBulk(std::span<const std::uint8_t> message) {
    return state_ == State::Joined ? bridge_->sendMessage(server_, StreamKind::Bulk, message)
                                   : Status{ErrorCode::Disconnected};
}

bool ClientCore::hasAuthority(NetEntityId id) const noexcept {
    const Replica *replica = receiver_.find(id);
    return replica != nullptr && localNode_ != kInvalidNode && replica->data.authority == localNode_;
}

Status ClientCore::setAuthorityState(NetEntityId id, const EntityState &state) {
    if (!hasAuthority(id)) {
        return ErrorCode::PermissionDenied;
    }
    LocalAuthority &local = authority_[id];
    if (local.dirty || !(local.state == state)) {
        local.state = state;
        local.dirty = true;
    }
    return {};
}

const EntityState *ClientCore::stateOf(NetEntityId id) const noexcept {
    const Replica *replica = receiver_.find(id);
    if (replica == nullptr) {
        return nullptr;
    }
    if (replica->data.authority == localNode_) {
        const auto it = authority_.find(id);
        if (it != authority_.end()) {
            return &it->second.state;
        }
    }
    return &replica->data.state;
}

void ClientCore::update(TimeUs now) {
    CYNODYR_SCOPE("ClientCore::update");
    if (state_ == State::Idle) {
        return;
    }
    if (state_ != State::Joined) {
        if (!stateTimed_) {
            stateTimed_ = true;
            stateSinceUs_ = now;
        } else if (now - stateSinceUs_ > config_.joinTimeoutUs) {
            bridge_->disconnect(server_);
            fail(ErrorCode::Timeout);
        }
        return;
    }
    const std::size_t mtu = bridge_->maxDatagramSize(server_);
    if (mtu < 64) {
        return;
    }

    if (clock_.wantsPing(now)) {
        scratch_.clear();
        scratch_.u8(static_cast<std::uint8_t>(UnreliableMsg::Ping));
        clock_.writePing(now, scratch_);
        (void)bridge_->sendDatagram(server_, DatagramChannel::Unreliable, scratch_.view());
    }

    // Client frame: acknowledgements, then as many of the newest unacknowledged inputs as fit.
    scratch_.clear();
    scratch_.u8(kClientFrameKind);
    scratch_.varU(static_cast<std::uint64_t>(cyskalyr::roundToI64(std::max(0.0, clock_.rttMs()))));
    receiver_.writeAck(scratch_);
    std::size_t first = inputs_.size() > config_.inputRedundancy ? inputs_.size() - config_.inputRedundancy : 0;
    std::size_t bytes = scratch_.size() + 2;
    for (std::size_t i = inputs_.size(); i > first; --i) {
        bytes += inputs_[i - 1].data.size() + 8;
        if (bytes > mtu) {
            first = i;
            break;
        }
    }
    scratch_.varU(inputs_.size() - first);
    for (std::size_t i = first; i < inputs_.size(); ++i) {
        scratch_.varU(inputs_[i].tick);
        scratch_.bytes(inputs_[i].data);
    }
    (void)bridge_->sendDatagram(server_, DatagramChannel::Input, scratch_.view());

    // Entities this client has authority over: sent until the server's copy matches.
    if (!authority_.empty()) {
        ByteWriter states;
        std::size_t count = 0;
        for (auto it = authority_.begin(); it != authority_.end();) {
            const Replica *replica = receiver_.find(it->first);
            if (replica == nullptr || replica->data.authority != localNode_) {
                it = authority_.erase(it);
                continue;
            }
            LocalAuthority &local = it->second;
            const bool confirmed = replica->data.state == local.state;
            const bool due = local.dirty || now - local.lastSentUs >= config_.authorityResendUs;
            if (!confirmed && due && count < kMaxAuthorityStatesPerFrame &&
                states.size() + local.state.payload.size() + 80 < mtu) {
                states.varU(it->first.value);
                writeState(states, local.state);
                local.dirty = false;
                local.lastSentUs = now;
                ++count;
            } else if (confirmed) {
                local.dirty = false;
            }
            ++it;
        }
        if (count > 0) {
            scratch_.clear();
            scratch_.u8(kAuthorityFrameKind);
            scratch_.varU(count);
            scratch_.raw(states.view());
            (void)bridge_->sendDatagram(server_, DatagramChannel::AuthorityState, scratch_.view());
        }
    }
}

// ---------------------------------------------------------------------------------------------------
// GameServer / GameClient
// ---------------------------------------------------------------------------------------------------

Result<std::unique_ptr<GameServer>> GameServer::create(std::shared_ptr<cytransport::ITransportBackend> backend,
                                                       const ServerConfig &config,
                                                       const SessionBridgeOptions &bridgeOptions) {
    auto bridge = SessionBridge::create(std::move(backend), bridgeOptions);
    if (!bridge) {
        return bridge.code();
    }
    return std::unique_ptr<GameServer>(new GameServer(std::move(bridge).value(), config));
}

void GameServer::tick(TimeUs now, const std::function<void(Tick tick)> &simulate) {
    CYNODYR_SCOPE("GameServer::tick");
    core_.beginTick(now);
    bridge_->poll([this, now](BridgeEvent &event) { core_.handleEvent(event, now); });
    if (simulate) {
        CYNODYR_SCOPE("GameServer::simulate");
        simulate(core_.tick());
    }
    core_.replicate(now);
}

Result<std::unique_ptr<GameClient>> GameClient::create(std::shared_ptr<cytransport::ITransportBackend> backend,
                                                       const ClientConfig &config,
                                                       const SessionBridgeOptions &bridgeOptions) {
    auto bridge = SessionBridge::create(std::move(backend), bridgeOptions);
    if (!bridge) {
        return bridge.code();
    }
    return std::unique_ptr<GameClient>(new GameClient(std::move(bridge).value(), config));
}

void GameClient::tick(TimeUs now) {
    CYNODYR_SCOPE("GameClient::tick");
    bridge_->poll([this, now](BridgeEvent &event) { core_.handleEvent(event, now); });
    core_.update(now);
}

} // namespace cynodyr
