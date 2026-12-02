#include <cynodyr/topology/PeerToPeer.h>
#include "Trace.h"

#include <cynodyr/replication/SnapshotCodec.h>

#include <algorithm>
#include <utility>

namespace cynodyr {

namespace {

constexpr std::size_t kMaxAddressLength = 256;
constexpr std::size_t kMaxDirectoryEntries = 1024;
constexpr std::size_t kMigrationChunk = 128;        // entities per MigrationState message
constexpr std::uint32_t kPromotionVersionJump = 1u << 20; // puts a new host's versions above any peer's
constexpr std::size_t kMaxStashedJoins = 64;

const EntityData &emptyEntity() {
    static const EntityData empty{};
    return empty;
}

void writeEntity(ByteWriter &out, const EntityData &data) {
    ByteWriter body;
    snapshot::encodeEntity(emptyEntity(), data, defaultNetSerializer(), body);
    out.bytes(body.view());
}

[[nodiscard]] bool readEntity(ByteReader &in, std::size_t maxPayload, EntityData &data) {
    const auto body = in.bytes(maxPayload + 256);
    if (!in.ok()) {
        return false;
    }
    ByteReader reader(body);
    return snapshot::decodeEntity(emptyEntity(), reader, defaultNetSerializer(), maxPayload, data) && reader.atEnd();
}

} // namespace

PeerNode::PeerNode(std::shared_ptr<SessionBridge> bridge, const P2pConfig &config)
    : bridge_(std::move(bridge)), config_(config) {}

PeerNode::~PeerNode() = default;

Result<std::unique_ptr<PeerNode>> PeerNode::create(std::shared_ptr<cytransport::ITransportBackend> backend,
                                                   const P2pConfig &config) {
    auto bridge = SessionBridge::create(std::move(backend), config.bridge);
    if (!bridge) {
        return bridge.code();
    }
    return std::unique_ptr<PeerNode>(new PeerNode(std::move(bridge).value(), config));
}

Status PeerNode::listen(std::string_view address) { return bridge_->listen(address); }

std::vector<std::uint8_t> PeerNode::joinPayload() const {
    ByteWriter payload;
    payload.str(advertisedAddress_);
    return payload.take();
}

const PeerInfo *PeerNode::findInfo(NodeId node) const {
    for (const PeerInfo &info : directory_) {
        if (info.node == node) {
            return &info;
        }
    }
    return nullptr;
}

bool PeerNode::nodeAlive(NodeId node) const { return node == localNode_ || findInfo(node) != nullptr; }

Tick PeerNode::sessionTick() const noexcept {
    if (server_) {
        return server_->tick();
    }
    return client_ ? client_->lastServerTick() : 0;
}

// ---------------------------------------------------------------------------------------------------
// Roles
// ---------------------------------------------------------------------------------------------------

Status PeerNode::host() {
    if (role_ != Role::None) {
        return ErrorCode::AlreadyExists;
    }
    localNode_ = 1;
    hostNode_ = 1;
    hostPeer_ = bridge_->localPeer();
    epoch_ = 0;
    directory_.assign(1, PeerInfo{localNode_, bridge_->localPeer(), advertisedAddress_, 0});
    nextJoinOrder_ = 1;
    makeServer(localNode_);
    role_ = Role::Host;
    if (callbacks.onSessionReady) {
        callbacks.onSessionReady(localNode_, true);
    }
    return {};
}

Status PeerNode::join(const PeerId &hostPeer, std::string_view hostAddress) {
    if (role_ != Role::None) {
        return ErrorCode::AlreadyExists;
    }
    makeClient();
    hostPeer_ = hostPeer;
    const auto payload = joinPayload();
    const Status status = client_->connect(hostPeer, hostAddress, payload);
    if (!status) {
        client_.reset();
        return status;
    }
    role_ = Role::Joining;
    return {};
}

void PeerNode::leave() {
    if (client_) {
        client_->leave(true);
    }
    client_.reset();
    server_.reset();
    for (const PeerId &peer : bridge_->peers()) {
        bridge_->disconnect(peer);
    }
    role_ = Role::None;
    directory_.clear();
    localStates_.clear();
    knownAuthority_.clear();
    promoted_.clear();
    stashedJoins_.clear();
    candidates_.clear();
    localNode_ = hostNode_ = kInvalidNode;
}

void PeerNode::makeServer(NodeId nodeId) {
    ServerConfig config;
    config.nodeId = nodeId;
    config.tickRate = config_.tickRate;
    config.maxClients = config_.maxPeers;
    config.fullRelevance = true;      // co-op sized sessions: everybody replicates everything,
    config.allowClientAuthority = true; // which is also what lets any peer take over as host
    config.bandwidth = config_.bandwidth;
    config.snapshot = config_.snapshot;
    server_ = std::make_unique<ServerCore>(bridge_, config);

    server_->callbacks.onJoinRequest = [this](const PeerId &peer, std::span<const std::uint8_t> payload) {
        ByteReader reader(payload);
        std::string address = reader.str(kMaxAddressLength);
        if (!reader.ok() || !reader.atEnd()) {
            return false;
        }
        bool known = false;
        for (const PeerInfo &info : directory_) {
            known = known || info.peer == peer;
        }
        if (!known && directory_.size() >= config_.maxPeers) {
            return false;
        }
        announcedAddresses_[peer] = std::move(address);
        return true;
    };
    server_->callbacks.onClientJoined = [this](const PeerId &peer, NodeId node) {
        PeerInfo info{node, peer, announcedAddresses_[peer], 0};
        announcedAddresses_.erase(peer);
        bool isNew = true;
        for (PeerInfo &existing : directory_) {
            if (existing.peer == peer) { // a peer that followed a migration keeps its place
                existing.node = node;
                existing.address = info.address;
                info = existing;
                isNew = false;
            }
        }
        if (isNew) {
            info.joinOrder = nextJoinOrder_++;
            directory_.push_back(info);
        }
        broadcastDirectory();
        if (isNew && callbacks.onPeerJoined) {
            callbacks.onPeerJoined(info);
        }
    };
    server_->callbacks.onClientLeft = [this](const PeerId &peer, NodeId node, ErrorCode) {
        PeerInfo gone{node, peer, {}, 0};
        const auto it = std::find_if(directory_.begin(), directory_.end(),
                                     [&](const PeerInfo &info) { return info.peer == peer; });
        if (it == directory_.end()) {
            return;
        }
        gone = *it;
        directory_.erase(it);
        spawnCounts_.erase(node);
        // What the departed peer simulated is now simulated here; the game decides what to keep.
        std::vector<NetEntityId> orphans;
        for (const auto &[id, entity] : server_->world().entities()) {
            if (entity.data.authority == node) {
                orphans.push_back(id);
            }
        }
        for (const NetEntityId id : orphans) {
            setAuthority(*server_->world().find(id), localNode_);
        }
        broadcastDirectory();
        if (callbacks.onPeerLeft) {
            callbacks.onPeerLeft(gone);
        }
    };
    server_->callbacks.onControl = [this](const PeerId &peer, NodeId node, ControlMsg type, ByteReader &body) {
        return onHostControl(peer, node, type, body);
    };
    server_->callbacks.onBulk = [this](const PeerId &peer, NodeId, std::span<const std::uint8_t> message) {
        onMigrationState(peer, message);
    };
    if (callbacks.onServerCreated) {
        callbacks.onServerCreated(*server_);
    }
}

void PeerNode::makeClient() {
    ClientConfig config;
    config.snapshot = config_.snapshot;
    client_ = std::make_unique<ClientCore>(bridge_, config);
    client_->callbacks.onJoined = [this](NodeId node) {
        localNode_ = node;
        hostNode_ = client_->serverNode();
        // Entities this peer simulates: hand their current state to the (possibly new) host.
        for (const auto &[id, state] : localStates_) {
            (void)client_->setAuthorityState(id, state);
        }
        if (role_ == Role::Migrating) {
            sendMigrationState(); // the role becomes Peer again when the host answers
        } else {
            role_ = Role::Peer;
            if (callbacks.onSessionReady) {
                callbacks.onSessionReady(localNode_, false);
            }
        }
    };
    client_->callbacks.onDisconnected = [this](ErrorCode reason) {
        // Handled after the event dispatch: the reaction may replace the object that is calling.
        hostLostPending_ = true;
        hostLostReason_ = reason;
    };
    client_->callbacks.onControl = [this](ControlMsg type, ByteReader &body) { return onPeerControl(type, body); };
    client_->callbacks.onSpawn = [this](const Replica &replica) { onReplicaChanged(replica); };
    client_->callbacks.onUpdate = [this](const Replica &replica) { onReplicaChanged(replica); };
    client_->callbacks.onDespawn = [this](NetEntityId id) {
        localStates_.erase(id);
        knownAuthority_.erase(id);
    };
    if (callbacks.onClientCreated) {
        callbacks.onClientCreated(*client_);
    }
}

void PeerNode::tick(TimeUs now) {
    CYNODYR_SCOPE("PeerNode::tick");
    if (server_) {
        server_->beginTick(now);
    }
    bridge_->poll([this, now](BridgeEvent &event) { route(event, now); });

    if (hostLostPending_) {
        hostLostPending_ = false;
        onHostLost(now);
    }
    if (role_ == Role::Migrating && now > migrationDeadlineUs_) {
        tryNextCandidate(now); // the elected host never answered
    }
    if (server_) {
        server_->replicate(now);
    } else if (client_) {
        if (role_ == Role::Peer) {
            // An entity is driven locally only while this peer has authority over it.
            for (auto it = localStates_.begin(); it != localStates_.end();) {
                it = client_->hasAuthority(it->first) ? std::next(it) : localStates_.erase(it);
            }
        }
        client_->update(now);
    }
}

void PeerNode::route(BridgeEvent &event, TimeUs now) {
    if (server_) {
        server_->handleEvent(event, now);
        return;
    }
    if (client_) {
        // A peer that already elected this one sends its join before this peer noticed the host is
        // gone: keep it for the promotion.
        if (event.type == BridgeEvent::Type::Message && event.stream == StreamKind::Control &&
            event.peer != client_->server() && !event.payload.empty() &&
            event.payload[0] == static_cast<std::uint8_t>(ControlMsg::JoinRequest) &&
            stashedJoins_.size() < kMaxStashedJoins) {
            stashedJoins_.push_back(std::move(event));
            return;
        }
        client_->handleEvent(event, now);
    }
}

void PeerNode::broadcastDirectory() {
    ByteWriter message;
    message.u8(static_cast<std::uint8_t>(ControlMsg::PeerDirectory));
    message.u32(epoch_);
    message.u32(localNode_);
    message.varU(directory_.size());
    for (const PeerInfo &info : directory_) {
        message.u32(info.node);
        message.peerId(info.peer);
        message.str(info.address);
        message.u32(info.joinOrder);
    }
    server_->broadcastControl(message.view());
}

// ---------------------------------------------------------------------------------------------------
// Host side
// ---------------------------------------------------------------------------------------------------

void PeerNode::setAuthority(NetEntity &entity, NodeId authority) {
    const NodeId previous = entity.data.authority;
    if (previous == authority) {
        return;
    }
    entity.data.authority = authority;
    server_->world().touch(entity);
    if (callbacks.onAuthorityChanged) {
        callbacks.onAuthorityChanged(entity.id, previous, authority);
    }
}

bool PeerNode::onHostControl(const PeerId &peer, NodeId node, ControlMsg type, ByteReader &body) {
    EntityWorld &world = server_->world();
    switch (type) {
    case ControlMsg::SpawnRequest: {
        const std::uint32_t requestId = body.u32();
        EntityData data;
        if (!body.ok() || !readEntity(body, config_.snapshot.maxPayloadSize, data) || !body.atEnd()) {
            return false;
        }
        // A peer only ever spawns what it owns and simulates itself.
        data.owner = node;
        data.authority = node;
        data.lastInputTick = 0;
        NetEntityId id{};
        const bool allowed = spawnCounts_[node] < config_.maxSpawnsPerPeer &&
                             (!callbacks.allowSpawn || callbacks.allowSpawn(node, data));
        if (allowed) {
            ++spawnCounts_[node];
            id = world.spawn(data).id;
        }
        ByteWriter reply;
        reply.u8(static_cast<std::uint8_t>(ControlMsg::SpawnResult));
        reply.u32(requestId);
        reply.varU(id.value);
        (void)server_->sendControl(peer, reply.view());
        return true;
    }
    case ControlMsg::DespawnRequest: {
        const NetEntityId id{body.varU()};
        if (!body.ok() || !body.atEnd()) {
            return false;
        }
        const NetEntity *entity = world.find(id);
        if (entity != nullptr && entity->data.authority == node) {
            world.destroy(id);
            promoted_.erase(id);
        }
        return true; // a request for an entity that is gone or moved on is not an offence
    }
    case ControlMsg::AuthorityRequest: {
        const NetEntityId id{body.varU()};
        if (!body.ok() || !body.atEnd()) {
            return false;
        }
        NetEntity *entity = world.find(id);
        bool granted = false;
        if (entity != nullptr) {
            granted = entity->data.authority == node ||
                      (callbacks.allowAuthorityTransfer
                           ? callbacks.allowAuthorityTransfer(node, *entity)
                           : (entity->data.flags & EntityFlags::TransferableAuthority) != 0);
            if (granted) {
                setAuthority(*entity, node);
            }
        }
        ByteWriter reply;
        reply.u8(static_cast<std::uint8_t>(ControlMsg::AuthorityResult));
        reply.varU(id.value);
        reply.u8(granted ? 1 : 0);
        (void)server_->sendControl(peer, reply.view());
        return true;
    }
    default:
        return false;
    }
}

void PeerNode::onMigrationState(const PeerId &peer, std::span<const std::uint8_t> message) {
    ByteReader in(message);
    if (static_cast<BulkMsg>(in.u8()) != BulkMsg::MigrationState) {
        return;
    }
    const std::uint32_t epoch = in.u32();
    const bool last = in.u8() != 0;
    const std::uint64_t count = in.varUBounded(kMigrationChunk);
    if (!in.ok() || epoch != epoch_) {
        return;
    }
    EntityWorld &world = server_->world();
    const NodeId sender = server_->nodeOf(peer);
    for (std::uint64_t i = 0; i < count; ++i) {
        const NetEntityId id{in.varU()};
        const std::uint32_t version = static_cast<std::uint32_t>(in.varUBounded(0xFFFFFFFFu));
        EntityData data;
        if (!in.ok() || !id.valid() || !readEntity(in, config_.snapshot.maxPayloadSize, data)) {
            return;
        }
        if (!nodeAlive(data.authority)) {
            data.authority = localNode_; // simulated by a node that is gone: taken over here
        }
        NetEntity *entity = world.find(id);
        if (entity == nullptr) {
            // The previous host spawned it so late that this peer was the only one to hear of it.
            if (NetEntity *adopted = world.adopt(id, data, version + kPromotionVersionJump)) {
                promoted_[id] = {version, adopted->version};
            }
            continue;
        }
        if (entity->data.authority == sender) {
            continue; // its own entities arrive through the authority channel
        }
        // A fresher copy of an entity the previous host simulated wins, as long as this host has
        // not started simulating it.
        const auto it = promoted_.find(id);
        if (it != promoted_.end() && entity->data.authority == localNode_ && data.authority == localNode_ &&
            version > it->second.sourceVersion && entity->version == it->second.adoptedVersion) {
            entity->data = data;
            world.touch(*entity);
            it->second = {version, entity->version};
        }
    }
    if (!last) {
        return;
    }
    // Tell the peer what exists now; it drops whatever it still holds that is not listed.
    ByteWriter reply;
    reply.u8(static_cast<std::uint8_t>(ControlMsg::MigrationResult));
    reply.u32(epoch_);
    reply.varU(world.size());
    for (const auto &[id, entity] : world.entities()) {
        reply.varU(id.value);
    }
    (void)server_->sendControl(peer, reply.view());
}

// ---------------------------------------------------------------------------------------------------
// Peer side
// ---------------------------------------------------------------------------------------------------

void PeerNode::onReplicaChanged(const Replica &replica) {
    NodeId &known = knownAuthority_[replica.id];
    if (known != replica.data.authority) {
        const NodeId previous = known;
        known = replica.data.authority;
        if (previous != kInvalidNode && callbacks.onAuthorityChanged) {
            callbacks.onAuthorityChanged(replica.id, previous, replica.data.authority);
        }
    }
}

bool PeerNode::onPeerControl(ControlMsg type, ByteReader &body) {
    switch (type) {
    case ControlMsg::PeerDirectory: {
        const std::uint32_t epoch = body.u32();
        const NodeId hostNode = body.u32();
        const std::uint64_t count = body.varUBounded(kMaxDirectoryEntries);
        std::vector<PeerInfo> directory;
        for (std::uint64_t i = 0; i < count && body.ok(); ++i) {
            PeerInfo info;
            info.node = body.u32();
            info.peer = body.peerId();
            info.address = body.str(kMaxAddressLength);
            info.joinOrder = body.u32();
            directory.push_back(std::move(info));
        }
        if (!body.ok() || !body.atEnd()) {
            return false;
        }
        epoch_ = std::max(epoch_, epoch);
        hostNode_ = hostNode;
        std::vector<PeerInfo> previous = std::move(directory_);
        directory_ = std::move(directory);
        std::uint32_t myOrder = 0xFFFFFFFFu;
        for (const PeerInfo &info : directory_) {
            if (info.peer == bridge_->localPeer()) {
                myOrder = info.joinOrder;
            }
        }
        for (const PeerInfo &info : directory_) {
            const bool known = std::any_of(previous.begin(), previous.end(),
                                           [&](const PeerInfo &p) { return p.node == info.node; });
            // A session with every other peer, kept warm: whoever becomes host is one message away.
            // The later joiner of a pair opens it, so that the two never connect at the same time.
            if (info.joinOrder < myOrder && !bridge_->isConnected(info.peer)) {
                (void)bridge_->connect(info.peer, info.address);
            }
            if (!known && info.node != localNode_ && callbacks.onPeerJoined) {
                callbacks.onPeerJoined(info);
            }
        }
        for (const PeerInfo &info : previous) {
            if (findInfo(info.node) == nullptr && callbacks.onPeerLeft) {
                callbacks.onPeerLeft(info);
            }
        }
        return true;
    }
    case ControlMsg::SpawnResult: {
        const std::uint32_t requestId = body.u32();
        const NetEntityId id{body.varU()};
        if (body.ok() && callbacks.onSpawnResult) {
            callbacks.onSpawnResult(requestId, id);
        }
        return body.ok();
    }
    case ControlMsg::AuthorityResult:
        return true; // the grant itself is visible in the replicated entity
    case ControlMsg::MigrationResult: {
        const std::uint32_t epoch = body.u32();
        const std::uint64_t count = body.varU();
        if (!body.ok() || role_ != Role::Migrating || epoch != epoch_) {
            return body.ok();
        }
        std::unordered_set<NetEntityId> alive;
        for (std::uint64_t i = 0; i < count && body.ok(); ++i) {
            alive.insert(NetEntityId{body.varU()});
        }
        if (!body.ok()) {
            return false;
        }
        std::vector<NetEntityId> gone;
        for (const auto &[id, replica] : client_->replicas()) {
            if (alive.count(id) == 0) {
                gone.push_back(id);
            }
        }
        for (const NetEntityId id : gone) {
            client_->receiver().erase(id);
            localStates_.erase(id);
            knownAuthority_.erase(id);
        }
        role_ = Role::Peer;
        if (callbacks.onHostMigrated) {
            callbacks.onHostMigrated(previousHost_, hostNode_, false);
        }
        return true;
    }
    default:
        return false;
    }
}

void PeerNode::onHostLost(TimeUs now) {
    if (role_ == Role::Joining) {
        role_ = Role::None; // the session was never entered
        client_.reset();
        if (callbacks.onSessionLost) {
            callbacks.onSessionLost(hostLostReason_);
        }
        return;
    }
    if (role_ == Role::Migrating) {
        tryNextCandidate(now); // the elected host is gone too
        return;
    }
    if (role_ != Role::Peer) {
        return;
    }
    // Deterministic election: every peer holds the same directory and picks the earliest joiner.
    previousHost_ = hostNode_;
    PeerInfo oldHost{};
    candidates_.clear();
    for (const PeerInfo &info : directory_) {
        if (info.node == hostNode_) {
            oldHost = info;
        } else {
            candidates_.push_back(info);
        }
    }
    std::sort(candidates_.begin(), candidates_.end(),
              [](const PeerInfo &a, const PeerInfo &b) { return a.joinOrder < b.joinOrder; });
    directory_ = candidates_;
    ++epoch_;
    role_ = Role::Migrating;
    if (callbacks.onPeerLeft) {
        callbacks.onPeerLeft(oldHost);
    }
    tryNextCandidate(now);
}

void PeerNode::tryNextCandidate(TimeUs now) {
    if (candidates_.empty()) {
        role_ = Role::None;
        client_.reset();
        if (callbacks.onSessionLost) {
            callbacks.onSessionLost(ErrorCode::Unavailable);
        }
        return;
    }
    const PeerInfo elected = candidates_.front();
    candidates_.erase(candidates_.begin());
    if (elected.node == localNode_ || elected.peer == bridge_->localPeer()) {
        becomeHost(now);
        return;
    }
    hostPeer_ = elected.peer;
    hostNode_ = elected.node;
    const NodeId myNode = localNode_;
    client_->leave(false); // keeps the replicas and the transport sessions
    localNode_ = myNode;
    const auto payload = joinPayload();
    migrationDeadlineUs_ = now + config_.migrationTimeoutUs;
    if (!client_->connect(elected.peer, elected.address, payload, myNode)) {
        tryNextCandidate(now);
    }
}

void PeerNode::becomeHost(TimeUs now) {
    CYNODYR_SCOPE("PeerNode::becomeHost");
    CYNODYR_EVENT("P2P/HostPromotion");
    const NodeId oldHost = previousHost_;
    hostNode_ = localNode_;
    hostPeer_ = bridge_->localPeer();
    const Tick resumeTick = client_->lastServerTick();

    // Promote the replicas: this peer's view of the world becomes the authoritative world.
    std::vector<std::pair<Replica, EntityState>> replicas;
    replicas.reserve(client_->replicas().size());
    for (const auto &[id, replica] : client_->replicas()) {
        const auto local = localStates_.find(id);
        replicas.emplace_back(replica, local != localStates_.end() ? local->second : replica.data.state);
    }
    client_.reset();
    makeServer(localNode_);
    server_->setTick(resumeTick);
    promoted_.clear();
    EntityWorld &world = server_->world();
    for (auto &[replica, state] : replicas) {
        EntityData data = replica.data;
        data.state = std::move(state);
        if (!nodeAlive(data.authority)) {
            data.authority = localNode_; // the old host's entities are simulated here from now on
        }
        if (const NetEntity *adopted = world.adopt(replica.id, data, replica.version + kPromotionVersionJump)) {
            promoted_[replica.id] = {replica.version, adopted->version};
        }
    }
    localStates_.clear();
    knownAuthority_.clear();

    // The survivors keep their identity: node ids and join order are reserved for them.
    NodeId highest = localNode_;
    std::uint32_t highestOrder = 0;
    for (const PeerInfo &info : directory_) {
        highest = std::max(highest, info.node);
        highestOrder = std::max(highestOrder, info.joinOrder);
        if (info.node != localNode_) {
            server_->reserveNode(info.peer, info.node);
        }
    }
    server_->reserveNodesUpTo(std::max(highest, oldHost));
    nextJoinOrder_ = highestOrder + 1;
    for (PeerInfo &info : directory_) {
        if (info.node == localNode_) {
            info.address = advertisedAddress_;
        }
    }

    role_ = Role::Host;
    // Sessions that already exist are clients-to-be; joins that arrived early are served now.
    for (const PeerId &peer : bridge_->peers()) {
        BridgeEvent connected;
        connected.type = BridgeEvent::Type::Connected;
        connected.peer = peer;
        server_->handleEvent(connected, now);
    }
    std::vector<BridgeEvent> stashed = std::move(stashedJoins_);
    stashedJoins_.clear();
    for (BridgeEvent &event : stashed) {
        server_->handleEvent(event, now);
    }
    if (callbacks.onHostMigrated) {
        callbacks.onHostMigrated(oldHost, localNode_, true);
    }
}

void PeerNode::sendMigrationState() {
    // Everything this peer holds, so that the new host can adopt what it missed and keep the
    // freshest copy of what the old host simulated.
    std::vector<const Replica *> replicas;
    for (const auto &[id, replica] : client_->replicas()) {
        replicas.push_back(&replica);
    }
    std::size_t index = 0;
    do {
        const std::size_t count = std::min(kMigrationChunk, replicas.size() - index);
        ByteWriter message;
        message.u8(static_cast<std::uint8_t>(BulkMsg::MigrationState));
        message.u32(epoch_);
        message.u8(index + count == replicas.size() ? 1 : 0);
        message.varU(count);
        for (std::size_t i = 0; i < count; ++i) {
            const Replica &replica = *replicas[index + i];
            EntityData data = replica.data;
            const auto local = localStates_.find(replica.id);
            if (local != localStates_.end()) {
                data.state = local->second;
            }
            message.varU(replica.id.value);
            message.varU(replica.version);
            writeEntity(message, data);
        }
        (void)client_->sendBulk(message.view());
        index += count;
    } while (index < replicas.size());
}

// ---------------------------------------------------------------------------------------------------
// World access
// ---------------------------------------------------------------------------------------------------

std::size_t PeerNode::entityCount() const noexcept {
    if (server_) {
        return server_->world().size();
    }
    return client_ ? client_->replicas().size() : 0;
}

void PeerNode::forEachEntity(const std::function<void(NetEntityId id, const EntityData &data)> &fn) const {
    if (server_) {
        for (const auto &[id, entity] : server_->world().entities()) {
            fn(id, entity.data);
        }
        return;
    }
    if (!client_) {
        return;
    }
    for (const auto &[id, replica] : client_->replicas()) {
        const auto local = localStates_.find(id);
        if (local == localStates_.end()) {
            fn(id, replica.data);
        } else {
            EntityData data = replica.data;
            data.state = local->second;
            fn(id, data);
        }
    }
}

bool PeerNode::getEntity(NetEntityId id, EntityData &out) const {
    if (server_) {
        const NetEntity *entity = server_->world().find(id);
        if (entity == nullptr) {
            return false;
        }
        out = entity->data;
        return true;
    }
    const Replica *replica = client_ ? client_->find(id) : nullptr;
    if (replica == nullptr) {
        return false;
    }
    out = replica->data;
    const auto local = localStates_.find(id);
    if (local != localStates_.end()) {
        out.state = local->second;
    }
    return true;
}

bool PeerNode::hasAuthority(NetEntityId id) const noexcept {
    if (server_) {
        const NetEntity *entity = server_->world().find(id);
        return entity != nullptr && entity->data.authority == localNode_;
    }
    if (!client_) {
        return false;
    }
    if (role_ == Role::Migrating) {
        return localStates_.count(id) != 0; // between two hosts: what was driven here still is
    }
    return client_->hasAuthority(id);
}

std::uint32_t PeerNode::spawn(EntityData data) {
    const std::uint32_t requestId = nextRequestId_++;
    if (server_) {
        data.owner = data.owner != kInvalidNode ? data.owner : localNode_;
        data.authority = localNode_;
        const NetEntityId id = server_->world().spawn(data).id;
        if (callbacks.onSpawnResult) {
            callbacks.onSpawnResult(requestId, id);
        }
        return requestId;
    }
    if (client_ && role_ == Role::Peer) {
        ByteWriter message;
        message.u8(static_cast<std::uint8_t>(ControlMsg::SpawnRequest));
        message.u32(requestId);
        writeEntity(message, data);
        if (client_->sendControl(message.view())) {
            return requestId;
        }
    }
    if (callbacks.onSpawnResult) {
        callbacks.onSpawnResult(requestId, NetEntityId{});
    }
    return requestId;
}

Status PeerNode::setState(NetEntityId id, const EntityState &state) {
    if (server_) {
        const NetEntity *entity = server_->world().find(id);
        if (entity == nullptr) {
            return ErrorCode::NotFound;
        }
        if (entity->data.authority != localNode_) {
            return ErrorCode::PermissionDenied;
        }
        (void)server_->world().setState(id, state);
        return {};
    }
    if (!client_) {
        return ErrorCode::Disconnected;
    }
    if (role_ == Role::Migrating || role_ == Role::Joining) {
        const auto it = localStates_.find(id);
        if (it == localStates_.end()) {
            return ErrorCode::PermissionDenied;
        }
        it->second = state; // sent to the next host as soon as it is joined
        return {};
    }
    const Status status = client_->setAuthorityState(id, state);
    if (status) {
        localStates_[id] = state;
    }
    return status;
}

Status PeerNode::despawn(NetEntityId id) {
    if (server_) {
        const NetEntity *entity = server_->world().find(id);
        if (entity == nullptr) {
            return ErrorCode::NotFound;
        }
        if (entity->data.authority != localNode_) {
            return ErrorCode::PermissionDenied;
        }
        server_->world().destroy(id);
        promoted_.erase(id);
        return {};
    }
    if (!client_ || role_ != Role::Peer) {
        return ErrorCode::Disconnected;
    }
    if (!client_->hasAuthority(id)) {
        return ErrorCode::PermissionDenied;
    }
    ByteWriter message;
    message.u8(static_cast<std::uint8_t>(ControlMsg::DespawnRequest));
    message.varU(id.value);
    localStates_.erase(id);
    return client_->sendControl(message.view());
}

Status PeerNode::requestAuthority(NetEntityId id) {
    if (server_) {
        NetEntity *entity = server_->world().find(id);
        if (entity == nullptr) {
            return ErrorCode::NotFound;
        }
        const bool allowed = callbacks.allowAuthorityTransfer
                                 ? callbacks.allowAuthorityTransfer(localNode_, *entity)
                                 : (entity->data.flags & EntityFlags::TransferableAuthority) != 0;
        if (!allowed) {
            return ErrorCode::PermissionDenied;
        }
        setAuthority(*entity, localNode_);
        return {};
    }
    if (!client_ || role_ != Role::Peer) {
        return ErrorCode::Disconnected;
    }
    ByteWriter message;
    message.u8(static_cast<std::uint8_t>(ControlMsg::AuthorityRequest));
    message.varU(id.value);
    return client_->sendControl(message.view());
}

} // namespace cynodyr
