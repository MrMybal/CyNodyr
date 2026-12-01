// Milestone 4: static and dynamic server meshing.
//
// One ReplicationLayer, three SimNodes and two clients, on CyTransport::Loopback and
// CyTransport::Udp; the clients' links have 120 ms of ping, 8 % of loss and jitter.
//
//   - a player approaches a zone border: a ghost of it appears on the neighbouring node;
//   - players on two different nodes shoot each other across the border (CrossNodeRpc on a ghost);
//   - the player crosses: authority is handed over with no disconnection, no despawn, no lost or
//     duplicated input, and never two nodes simulating the entity;
//   - a spike of entities overloads a node: its zone is split onto an idle node, then merged back
//     when the population drops.

#include "TestHarness.h"
#include "TestNet.h"

#include <cynodyr/core/Hash.h>
#include <cynodyr/meshing/ReplicationLayer.h>
#include <cynodyr/meshing/SimNode.h>
#include <cynodyr/topology/ClientServer.h>

#include <cstring>
#include <map>
#include <set>
#include <string>

using namespace cynodyr;
using cytest::Transport;

// ---------------------------------------------------------------------------------------------------
// Unit contracts
// ---------------------------------------------------------------------------------------------------

CY_TEST(ZoneDirectory_LookupSplitMergeAndSerialization) {
    ZoneDirectory zones;
    // Two 1 km x 1 km zones, 1 km tall, side by side along X, ten thousand kilometres from the origin.
    const cyskalyr::DAabb a{{1.0e9, 0, -50'000}, {1.0e9 + 100'000, 100'000, 50'000}};
    const cyskalyr::DAabb b{{1.0e9 + 100'000, 0, -50'000}, {1.0e9 + 200'000, 100'000, 50'000}};
    const ZoneId za = zones.addZone(a, 1).value();
    const ZoneId zb = zones.addZone(b, 2).value();
    CHECK(zones.addZone(cyskalyr::inflated(a, -1'000.0), 3).code() == ErrorCode::AlreadyExists); // overlaps
    CHECK(zones.addZone({{0, 0, 0}, {0, 100, 100}}, 3).code() == ErrorCode::InvalidArgument);
    CHECK(zones.nodeAt({1.0e9 + 99'999.9, 50'000, 0}) == 1);
    CHECK(zones.nodeAt({1.0e9 + 100'000.0, 50'000, 0}) == 2); // the border belongs to exactly one zone
    CHECK(zones.nodeAt({0, 0, 0}) == kInvalidNode);
    CHECK(zones.neighbors(za) == std::vector<ZoneId>{zb});

    std::vector<NodeId> near;
    zones.nodesNear({1.0e9 + 85'000, 50'000, 0}, 20'000.0, 1, near); // 150 m from zone B, margin 200 m
    CHECK(near == std::vector<NodeId>{2});
    near.clear();
    zones.nodesNear({1.0e9 + 70'000, 50'000, 0}, 20'000.0, 1, near); // 300 m
    CHECK(near.empty());

    // Split zone A at x = +40'000 (400 m): the lower part stays, the upper part goes to node 3.
    const std::uint64_t versionBefore = zones.version();
    const ZoneId zc = zones.split(za, 0, 1.0e9 + 40'000, 3).value();
    CHECK(zones.version() > versionBefore);
    CHECK(zones.find(zc)->parent == za && zones.find(zc)->node == 3);
    CHECK(zones.nodeAt({1.0e9 + 39'900, 50'000, 0}) == 1 && zones.nodeAt({1.0e9 + 40'000, 50'000, 0}) == 3);
    CHECK(zones.split(za, 0, 1.0e9 + 40'000, 3).code() == ErrorCode::InvalidArgument); // on the face: empty half
    CHECK(zones.merge(zb, za).code() == ErrorCode::InvalidArgument);                // not adjacent any more

    ByteWriter writer;
    zones.write(writer);
    ZoneDirectory copy;
    ByteReader reader(writer.view());
    CHECK(copy.read(reader));
    CHECK(copy.zones() == zones.zones() && copy.version() == zones.version());
    const std::uint8_t garbage[] = {1, 2, 3};
    ByteReader bad(garbage);
    CHECK(!copy.read(bad));
    CHECK(copy.zones() == zones.zones()); // a malformed directory changes nothing

    CHECK(zones.merge(za, zc).ok());
    CHECK(zones.zones().size() == 2 && zones.find(za)->bounds == a);
    CHECK(zones.zonesOf(3).empty() && !zones.ownsAny(3));

    // Zones are built from sectors when the game thinks in sectors (CySkalyr's default: 65'536 cm = 655.36 m).
    const cyskalyr::DAabb sectors = ZoneDirectory::fromSectors({0, 0, 0}, {2, 1, 1});
    CHECK((sectors.lower == cyskalyr::DVec3{0.0, 0.0, 0.0}));
    CHECK((sectors.upper == cyskalyr::DVec3{131'072.0, 65'536.0, 65'536.0}));
}

CY_TEST(Ghosts_AppearNearBordersWithHysteresis) {
    ZoneDirectory zones;
    (void)zones.addZone({{0, 0, -50'000}, {100'000, 100'000, 50'000}}, 1);
    (void)zones.addZone({{100'000, 0, -50'000}, {200'000, 100'000, 50'000}}, 2);
    GhostManager ghosts({20'000.0, 25'000.0}); // 200 m, released beyond 250 m
    const NetEntityId e = NetEntityId::make(1, 1);
    std::vector<GhostChange> changes;

    ghosts.update(e, {70'000, 50'000, 0}, 1, zones, changes);
    CHECK(changes.empty() && ghosts.ghostCount() == 0);
    ghosts.update(e, {81'000, 50'000, 0}, 1, zones, changes); // 190 m from node 2's zone
    REQUIRE(changes.size() == 1);
    CHECK(changes[0].added && changes[0].node == 2 && ghosts.holds(e, 2));
    changes.clear();
    ghosts.update(e, {77'000, 50'000, 0}, 1, zones, changes); // 230 m: inside the hysteresis band, kept
    CHECK(changes.empty() && ghosts.holds(e, 2));
    ghosts.update(e, {74'000, 50'000, 0}, 1, zones, changes); // 260 m: released
    REQUIRE(changes.size() == 1);
    CHECK(!changes[0].added && !ghosts.holds(e, 2));
    changes.clear();

    // After a handoff the roles swap: node 2 simulates it, node 1 holds the ghost.
    ghosts.update(e, {99'000, 50'000, 0}, 1, zones, changes);
    changes.clear();
    ghosts.update(e, {101'000, 50'000, 0}, 2, zones, changes);
    CHECK(ghosts.holds(e, 1) && !ghosts.holds(e, 2));
    CHECK(changes.size() == 2);
    changes.clear();
    ghosts.remove(e, changes);
    CHECK(changes.size() == 1 && !changes[0].added && changes[0].node == 1 && ghosts.ghostCount() == 0);
}

CY_TEST(Handoff_TwoPhasesNeverLeaveTwoAuthorities) {
    // Two AuthorityHandoff state machines wired back to back through a queue that plays the layer.
    struct Node {
        NodeId id{0};
        std::map<std::uint64_t, EntityData> authoritative;
        std::unique_ptr<AuthorityHandoff> handoff;
        std::vector<std::vector<std::uint8_t>> outbox;
        bool acceptIncoming{true};
        AuthorityHandoff::PreCommitDone pendingPreCommit;
        bool deferPreCommit{false};
        int finishedCommitted{0};
        int finishedAborted{0};
        std::vector<std::uint8_t> acquiredExtra;
    };
    Node a;
    Node b;
    a.id = 1;
    b.id = 2;
    const auto wire = [](Node &node) {
        AuthorityHandoff::Hooks hooks;
        hooks.send = [&node](std::span<const std::uint8_t> m) { node.outbox.emplace_back(m.begin(), m.end()); };
        hooks.accept = [&node](NetEntityId, NodeId) { return node.acceptIncoming; };
        hooks.preCommit = [&node](NetEntityId, NodeId, AuthorityHandoff::PreCommitDone done) {
            if (node.deferPreCommit) {
                node.pendingPreCommit = std::move(done);
            } else {
                done(Status{}, {0xAB, 0xCD});
            }
        };
        hooks.release = [&node](NetEntityId id, NodeId, EntityData &data, std::uint32_t &version) {
            const auto it = node.authoritative.find(id.value);
            if (it == node.authoritative.end()) {
                return false;
            }
            data = it->second;
            version = 7;
            node.authoritative.erase(it);
            return true;
        };
        hooks.acquire = [&node](NetEntityId id, NodeId, const EntityData &data, std::uint32_t, std::span<const std::uint8_t> extra) {
            node.authoritative[id.value] = data;
            node.acquiredExtra.assign(extra.begin(), extra.end());
        };
        hooks.finished = [&node](NetEntityId, NodeId, bool committed) {
            (committed ? node.finishedCommitted : node.finishedAborted) += 1;
        };
        node.handoff = std::make_unique<AuthorityHandoff>(node.id, HandoffConfig{}, std::move(hooks));
    };
    wire(a);
    wire(b);
    const NetEntityId e = NetEntityId::make(1, 42);
    EntityData data;
    data.state.position = {1.0e9, 300.0, 200.0};
    data.state.payload = {9, 8, 7};
    a.authoritative[e.value] = data;

    TimeUs now = 0;
    int worstAuthorities = 0;
    const auto pump = [&] {
        for (int round = 0; round < 8; ++round) {
            for (Node *from : {&a, &b}) {
                Node *to = from == &a ? &b : &a;
                std::vector<std::vector<std::uint8_t>> outbox;
                outbox.swap(from->outbox);
                for (const auto &message : outbox) {
                    to->handoff->onMessage(message, now);
                    const int owners = static_cast<int>(a.authoritative.count(e.value) + b.authoritative.count(e.value));
                    worstAuthorities = std::max(worstAuthorities, owners);
                }
            }
            a.handoff->update(now);
            b.handoff->update(now);
        }
    };

    // Refused by the destination: the entity stays, the source is told.
    b.acceptIncoming = false;
    CHECK(a.handoff->begin(e, 2, now).ok());
    CHECK(a.handoff->begin(e, 2, now).code() == ErrorCode::AlreadyExists);
    pump();
    CHECK(a.authoritative.count(e.value) == 1 && b.authoritative.count(e.value) == 0);
    CHECK(a.finishedAborted == 1 && !a.handoff->outgoing(e));
    CHECK(b.handoff->stats().refused == 1);

    // The destination never answers: aborted by the prepare timeout.
    b.acceptIncoming = true;
    CHECK(a.handoff->begin(e, 2, now).ok());
    a.outbox.clear(); // the Prepare is lost
    now += 3'000'000;
    pump();
    CHECK(a.finishedAborted == 2 && a.authoritative.count(e.value) == 1);

    // The durable step (database flush + lease transfer) is asynchronous: until it completes the
    // source still simulates the entity; if it fails the handoff is rolled back.
    a.deferPreCommit = true;
    CHECK(a.handoff->begin(e, 2, now).ok());
    pump();
    CHECK(a.handoff->outgoing(e) && a.authoritative.count(e.value) == 1 && b.authoritative.count(e.value) == 0);
    a.pendingPreCommit(Status{ErrorCode::LeaseLost}, {});
    pump();
    CHECK(a.finishedAborted == 3 && a.authoritative.count(e.value) == 1 && b.authoritative.count(e.value) == 0);

    // And when it succeeds: commit. Exactly one owner before, at most one during, exactly one after.
    CHECK(a.handoff->begin(e, 2, now).ok());
    pump();
    a.pendingPreCommit(Status{}, {0x11, 0x22, 0x33});
    pump();
    CHECK(a.authoritative.count(e.value) == 0 && b.authoritative.count(e.value) == 1);
    CHECK(a.finishedCommitted == 1 && !a.handoff->outgoing(e));
    CHECK(b.authoritative[e.value].state == data.state);
    CHECK(b.authoritative[e.value].authority == 2);
    CHECK((b.acquiredExtra == std::vector<std::uint8_t>{0x11, 0x22, 0x33}));
    CHECK(worstAuthorities == 1);
    CHECK(a.handoff->stats().completed == 1 && a.handoff->stats().aborted == 3 && b.handoff->stats().acquired == 1);

    // The source lost the entity while preparing (destroyed): nothing is committed.
    b.authoritative.clear();
    a.deferPreCommit = false;
    CHECK(a.handoff->begin(e, 2, now).ok());
    pump();
    CHECK(a.finishedAborted == 4 && b.authoritative.empty());

    // The destination dies after the source committed: the router returns the commit to its sender,
    // which takes the entity back. It is never lost.
    a.authoritative[e.value] = data;
    CHECK(a.handoff->begin(e, 2, now).ok());
    b.handoff->onMessage(a.outbox.back(), now); // Prepare
    a.outbox.clear();
    a.handoff->onMessage(b.outbox.back(), now); // PrepareAck
    b.outbox.clear();
    a.handoff->update(now);                     // the durable step completes: Commit is emitted
    REQUIRE(a.outbox.size() == 1);
    CHECK(a.authoritative.count(e.value) == 0 && a.handoff->outgoing(e));
    {
        ByteReader in(a.outbox.back());
        HandoffHeader header;
        REQUIRE(HandoffHeader::read(in, header));
        CHECK(header.type == HandoffMsg::Commit && header.recipient() == 2);
        ByteWriter bounced;
        HandoffHeader{HandoffMsg::Commit, header.handoffId, header.entity, header.to, header.from}.write(bounced);
        bounced.raw(in.rest());
        a.outbox.clear();
        a.handoff->onMessage(bounced.view(), now);
    }
    CHECK(a.authoritative.count(e.value) == 1 && !a.handoff->outgoing(e));
    CHECK(a.authoritative[e.value].state == data.state && a.authoritative[e.value].authority == 1);
    CHECK(a.finishedAborted == 5 && a.outbox.empty());

    // A destination lost before the commit: the refusal the router sends cancels the handoff even
    // after PrepareAck, while the durable step is still running.
    a.deferPreCommit = true;
    CHECK(a.handoff->begin(e, 2, now).ok());
    b.handoff->onMessage(a.outbox.back(), now);
    a.outbox.clear();
    a.handoff->onMessage(b.outbox.back(), now);
    {
        ByteReader in(b.outbox.back());
        HandoffHeader header;
        REQUIRE(HandoffHeader::read(in, header));
        ByteWriter nack;
        HandoffHeader{HandoffMsg::PrepareNack, header.handoffId, header.entity, header.from, header.to}.write(nack);
        a.handoff->onMessage(nack.view(), now);
    }
    CHECK(!a.handoff->outgoing(e) && a.authoritative.count(e.value) == 1 && a.finishedAborted == 6);
    a.pendingPreCommit(Status{}, {}); // the durable step ends afterwards: nothing is committed
    a.handoff->update(now);
    CHECK(a.authoritative.count(e.value) == 1 && a.handoff->stats().committed == 2);
}

CY_TEST(Splitter_CutsAtTheMedianOfThePopulation) {
    const cyskalyr::DAabb bounds{{0, 0, -50'000}, {100'000, 100'000, 50'000}};
    std::vector<cyskalyr::DVec3> positions;
    for (int i = 0; i < 100; ++i) {
        // Crowded on the left third, a few on the right: the median is far from the middle of the box.
        positions.push_back({i < 80 ? 1'000.0 + i * 300.0 : 60'000.0 + i * 100.0, 40'000.0 + (i % 7) * 100.0, 0.0});
    }
    int axis = -1;
    double cut = 0.0;
    REQUIRE(DynamicSplitter::medianCut(bounds, positions, 5'000.0, axis, cut));
    CHECK(axis == 0);
    int left = 0;
    for (const cyskalyr::DVec3 &p : positions) {
        left += p.x < cut ? 1 : 0;
    }
    CHECK(left == 50); // half of the population on each side
    CHECK(cut > 10'000.0 && cut < 30'000.0);

    std::vector<cyskalyr::DVec3> stacked(50, cyskalyr::DVec3{1'000.0, 1'000.0, 0.0});
    CHECK(!DynamicSplitter::medianCut(bounds, stacked, 5'000.0, axis, cut)); // nothing separates them
    std::vector<cyskalyr::DVec3> edge{{100.0, 100.0, 0}, {200.0, 100.0, 0}};
    REQUIRE(DynamicSplitter::medianCut(bounds, edge, 5'000.0, axis, cut));
    CHECK(cut == 5'000.0); // never a sliver thinner than minExtent
}

// ---------------------------------------------------------------------------------------------------
// The mesh
// ---------------------------------------------------------------------------------------------------

namespace {

constexpr RpcId kRpcSpawnAvatar = rpcId("Mesh.SpawnAvatar");
constexpr RpcId kRpcAvatarSpawned = rpcId("Mesh.AvatarSpawned");
constexpr RpcId kRpcShoot = rpcId("Weapon.Shoot");
constexpr RpcId kRpcApplyDamage = rpcId("Combat.ApplyDamage");
constexpr RpcId kRpcHit = rpcId("Combat.Hit");
constexpr TypeId kTypeAvatar = typeId("Avatar");
constexpr TypeId kTypeNpc = typeId("Npc");
constexpr double kStep = 400.0; // cm per input (4 m)

struct AvatarPayload {
    std::uint32_t health{100};
    std::uint32_t inputs{0};
};
AvatarPayload payloadOf(const EntityData &data) {
    AvatarPayload payload;
    if (data.state.payload.size() == sizeof payload) {
        std::memcpy(&payload, data.state.payload.data(), sizeof payload);
    }
    return payload;
}
void setPayload(EntityData &data, const AvatarPayload &payload) {
    data.state.payload.resize(sizeof payload);
    std::memcpy(data.state.payload.data(), &payload, sizeof payload);
}

/// The game code of a SimNode. Every node runs the same.
struct NodeSide {
    cytest::Endpoint end;
    std::unique_ptr<SimNode> node;
    int shotsValidated{0};
    int damageApplied{0};

    void install() {
        SimNode &n = *node;
        n.callbacks.onInput = [&n](NodeId, NetEntityId entity, Tick, std::span<const std::uint8_t> input) {
            if (input.empty()) {
                return;
            }
            n.world().mutate(entity, [&](EntityData &d) {
                d.state.position.x += kStep * static_cast<double>(static_cast<std::int8_t>(input[0]));
                AvatarPayload payload = payloadOf(d);
                ++payload.inputs;
                setPayload(d, payload);
            });
        };
        (void)n.rpc().bind(RpcKind::CrossNode, kRpcSpawnAvatar, [&n](const RpcContext &, ByteReader &args) {
            const NodeId client = args.u32();
            const cyskalyr::DVec3 position = args.vec3d();
            if (!args.ok()) {
                return Status{ErrorCode::Malformed};
            }
            EntityData data;
            data.typeId = kTypeAvatar;
            data.owner = client;
            data.state.position = position;
            setPayload(data, AvatarPayload{});
            const NetEntityId id = n.spawn(data).id;
            ByteWriter reply;
            reply.u32(client);
            reply.varU(id.value);
            return n.callCrossNode(kRpcAvatarSpawned, {}, reply.view()); // to the layer
        });
        RpcPolicy ownedOnly;
        ownedOnly.requireOwnership = true;
        (void)n.rpc().bind(RpcKind::Server, kRpcShoot, [this, &n](const RpcContext &context, ByteReader &args) {
            const NetEntityId targetId{args.varU()};
            const NetEntity *shooter = n.world().find(context.entity);
            const NetEntity *target = n.world().find(targetId); // simulated here, or a ghost
            if (!args.ok() || shooter == nullptr || target == nullptr) {
                return Status{ErrorCode::NotFound};
            }
            if (cyskalyr::distance(shooter->data.state.position, target->data.state.position) > 60'000.0) { // 600 m
                return Status{ErrorCode::OutOfRange};
            }
            ++shotsValidated;
            ByteWriter damage;
            damage.u32(10);
            // The target may be simulated by another node: the call goes to whoever has authority.
            return n.callCrossNode(kRpcApplyDamage, targetId, damage.view());
        }, ownedOnly);
        (void)n.rpc().bind(RpcKind::CrossNode, kRpcApplyDamage, [this, &n](const RpcContext &context, ByteReader &args) {
            const std::uint32_t amount = args.u32();
            if (!args.ok()) {
                return Status{ErrorCode::Malformed};
            }
            ++damageApplied;
            n.world().mutate(context.entity, [&](EntityData &d) {
                AvatarPayload payload = payloadOf(d);
                payload.health -= std::min(payload.health, amount);
                setPayload(d, payload);
            });
            return n.callMulticast(kRpcHit, context.entity, {});
        });
    }
};

struct ClientSide {
    cytest::Endpoint end;
    std::unique_ptr<GameClient> client;
    NetEntityId avatar{};
    bool disconnected{false};
    int hits{0};
    int despawns{0};
    int avatarDespawns{0};
    int versionRegressions{0};
    std::map<std::uint64_t, std::uint32_t> lastVersion;
    Tick inputTick{0};
    int walk{0}; // inputs left to send
};

} // namespace

CY_NET_TEST(Mesh_GhostsHandoffAndDynamicSplitMerge) {
    cytest::Network network(transport);
    const auto clientSim = cytest::makeSim(60.0, 20.0, 0.08); // the internet
    const cyskalyr::DVec3 origin{1.0e9, 1.0e9, 0.0}; // ten thousand kilometres out on the ground plane
    const auto at = [&](double x, double y = 50'000.0) { return origin + cyskalyr::DVec3{x, y, 0.0}; };

    // --- The layer, with one backend per network ---------------------------------------------------
    cytest::Endpoint layerClientEnd = network.make("layer-clients", clientSim);
    cytest::Endpoint layerMeshEnd = network.make("layer-mesh"); // the datacentre: a clean link
    ReplicationLayerConfig layerConfig;
    layerConfig.ghosts = {20'000.0, 25'000.0}; // 200 m / 250 m
    auto layerResult = ReplicationLayer::create(layerClientEnd.backend, layerMeshEnd.backend, layerConfig);
    REQUIRE(layerResult.ok());
    ReplicationLayer &layer = *layerResult.value();
    REQUIRE(layer.listenClients(layerClientEnd.listenSpec()).ok());
    REQUIRE(layer.listenMesh(layerMeshEnd.listenSpec()).ok());

    // --- Three SimNodes; the third starts idle -----------------------------------------------------
    std::vector<std::unique_ptr<NodeSide>> nodes;
    for (NodeId id = 1; id <= 3; ++id) {
        auto side = std::make_unique<NodeSide>();
        side->end = network.make("node" + std::to_string(id));
        SimNodeConfig config;
        config.nodeId = id;
        auto created = SimNode::create(side->end.backend, config);
        REQUIRE(created.ok());
        side->node = std::move(created).value();
        side->install();
        REQUIRE(side->node->connect(layerMeshEnd.id, layerMeshEnd.address()).ok());
        nodes.push_back(std::move(side));
    }
    SimNode &node1 = *nodes[0]->node;
    SimNode &node2 = *nodes[1]->node;
    SimNode &node3 = *nodes[2]->node;

    // --- Two clients ---------------------------------------------------------------------------------
    std::vector<std::unique_ptr<ClientSide>> clients;
    std::map<PeerId, std::size_t> clientIndex;
    for (int i = 0; i < 2; ++i) {
        auto side = std::make_unique<ClientSide>();
        side->end = network.make("client" + std::to_string(i + 1), clientSim);
        auto created = GameClient::create(side->end.backend);
        REQUIRE(created.ok());
        side->client = std::move(created).value();
        ClientSide *raw = side.get();
        ClientCore &core = side->client->core();
        core.callbacks.onDisconnected = [raw](ErrorCode) { raw->disconnected = true; };
        core.callbacks.onDespawn = [raw](NetEntityId id) {
            ++raw->despawns;
            raw->avatarDespawns += id == raw->avatar ? 1 : 0;
        };
        const auto onReplica = [raw](const Replica &replica) {
            std::uint32_t &last = raw->lastVersion[replica.id.value];
            raw->versionRegressions += replica.version <= last ? 1 : 0;
            last = replica.version;
        };
        core.callbacks.onSpawn = onReplica;
        core.callbacks.onUpdate = onReplica;
        (void)core.rpc().bind(RpcKind::Multicast, kRpcHit, [raw](const RpcContext &, ByteReader &) {
            ++raw->hits;
            return Status{};
        });
        clientIndex[side->end.id] = static_cast<std::size_t>(i);
        clients.push_back(std::move(side));
    }
    ClientSide &c1 = *clients[0];
    ClientSide &c2 = *clients[1];

    // When a client joins, the layer asks the node of its spawn point for an avatar.
    layer.callbacks.onClientJoined = [&](const PeerId &peer, NodeId client) {
        const std::size_t index = clientIndex.at(peer);
        const cyskalyr::DVec3 spawn = index == 0 ? at(70'000.0) : at(110'000.0);
        ByteWriter args;
        args.u32(client);
        args.vec3d(spawn);
        CHECK(layer.callNode(layer.zones().nodeAt(spawn), kRpcSpawnAvatar, args.view()).ok());
    };
    REQUIRE(layer.meshRpc().bind(RpcKind::CrossNode, kRpcAvatarSpawned, [&](const RpcContext &, ByteReader &args) {
        const NodeId client = args.u32();
        const NetEntityId avatar{args.varU()};
        const PeerId peer = layer.clients().peerOf(client);
        if (!args.ok() || peer.isNull()) {
            return Status{ErrorCode::NotFound};
        }
        layer.setControlledEntity(peer, avatar);
        clients[clientIndex.at(peer)]->avatar = avatar;
        return Status{};
    }).ok());

    // --- The invariant, checked on every tick of the whole test -------------------------------------
    int doubleAuthorities = 0;
    std::size_t worstTotal = 0;
    std::size_t expectedTotal = 0; // 0: not checked
    const auto step = [&](std::int64_t now) {
        for (auto &side : clients) {
            if (side->walk > 0 && side->avatar.valid()) {
                --side->walk;
                const std::uint8_t input[] = {1};
                side->client->core().pushInput(++side->inputTick, input);
            }
            side->client->tick(now);
        }
        layer.tick(now);
        for (auto &side : nodes) {
            if (side->node) {
                side->node->tick(now);
            }
        }
        std::size_t total = 0;
        for (const auto &side : nodes) {
            total += side->node ? side->node->authoritativeCount() : 0;
        }
        worstTotal = std::max(worstTotal, total);
        for (const auto &[id, entity] : layer.world().entities()) {
            int owners = 0;
            for (const auto &side : nodes) {
                owners += side->node && side->node->isAuthoritative(id) ? 1 : 0;
            }
            doubleAuthorities += owners > 1 ? 1 : 0;
        }
        if (expectedTotal != 0 && total > expectedTotal) {
            ++doubleAuthorities; // more simulated entities than exist: one is duplicated
        }
    };

    // --- Static layout: two adjacent zones -----------------------------------------------------------
    REQUIRE(cytest::pumpUntil(10'000, step, [&] { return layer.nodes().size() == 3; }));
    const cyskalyr::DAabb boundsA{at(0.0, 0.0) + cyskalyr::DVec3{0, 0, -50'000}, at(100'000.0, 100'000.0) + cyskalyr::DVec3{0, 0, 50'000}};
    const cyskalyr::DAabb boundsB{at(100'000.0, 0.0) + cyskalyr::DVec3{0, 0, -50'000}, at(200'000.0, 100'000.0) + cyskalyr::DVec3{0, 0, 50'000}};
    const ZoneId zoneA = layer.addZone(boundsA, 1).value();
    REQUIRE(layer.addZone(boundsB, 2).ok());
    CHECK(layer.idleNodes() == std::vector<NodeId>{3});
    for (auto &side : clients) {
        REQUIRE(side->client->connect(layerClientEnd.id, layerClientEnd.address()).ok());
    }
    REQUIRE(cytest::pumpUntil(20'000, step, [&] {
        return c1.avatar.valid() && c2.avatar.valid() && c1.client->core().find(c1.avatar) != nullptr &&
               c1.client->core().find(c2.avatar) != nullptr && c2.client->core().find(c1.avatar) != nullptr &&
               c2.client->core().find(c2.avatar) != nullptr;
    }));
    const NetEntityId p1 = c1.avatar;
    const NetEntityId p2 = c2.avatar;
    expectedTotal = 2;
    CHECK(node1.isAuthoritative(p1) && node2.isAuthoritative(p2));
    CHECK(layer.authorityOf(p1) == 1 && layer.authorityOf(p2) == 2);
    CHECK(!node2.world().contains(p1)); // 300 m from the border: node 2 has not heard of it
    CHECK(node3.world().size() == 0);
    // p2 stands 100 m inside zone B: node 1 already holds its ghost.
    REQUIRE(cytest::pumpUntil(5000, step, [&] { return node1.isGhost(p2); }));

    // --- 1. Approaching the border: the ghost ----------------------------------------------------------
    c1.walk = 40; // 700 -> 860 m
    REQUIRE(cytest::pumpUntil(10'000, step, [&] {
        const NetEntity *e = node1.world().find(p1);
        return e != nullptr && e->data.state.position.x == at(86'000.0).x && node2.isGhost(p1);
    }));
    REQUIRE(cytest::pumpUntil(5000, step, [&] {
        const NetEntity *ghost = node2.world().find(p1);
        return ghost != nullptr && ghost->data.state == node1.world().find(p1)->data.state;
    }));
    CHECK(node1.isAuthoritative(p1) && !node2.isAuthoritative(p1));
    CHECK(node2.world().find(p1)->data.authority == 1);
    CHECK(layer.ghosts().holds(p1, 2) && layer.ghosts().holds(p2, 1));
    CHECK(node2.ghostCount() == 1 && node1.ghostCount() == 1);

    // --- 2. Interaction across the border ----------------------------------------------------------
    ByteWriter aimAtP1;
    aimAtP1.varU(p1.value);
    ByteWriter aimAtP2;
    aimAtP2.varU(p2.value);
    CHECK(c2.client->core().sendServerRpc(kRpcShoot, p2, aimAtP1.view()).ok()); // node 2 -> ghost -> node 1
    CHECK(c1.client->core().sendServerRpc(kRpcShoot, p1, aimAtP2.view()).ok()); // node 1 -> ghost -> node 2
    CHECK(c1.client->core().sendServerRpc(kRpcShoot, p2, aimAtP1.view()).ok()); // not its avatar: refused
    REQUIRE(cytest::pumpUntil(10'000, step, [&] {
        const Replica *r1 = c1.client->core().find(p1);
        const Replica *r2 = c1.client->core().find(p2);
        return r1 != nullptr && r2 != nullptr && payloadOf(r1->data).health == 90 && payloadOf(r2->data).health == 90 &&
               c1.hits >= 2 && c2.hits >= 2 && node2.rpc().stats().rejectedPermission >= 1; // the third call arrived too
    }));
    CHECK(payloadOf(node1.world().find(p1)->data).health == 90);
    CHECK(payloadOf(node2.world().find(p2)->data).health == 90);
    CHECK(nodes[1]->shotsValidated == 1 && nodes[0]->damageApplied == 1); // validated on 2, applied on 1
    CHECK(nodes[0]->shotsValidated == 1 && nodes[1]->damageApplied == 1);
    CHECK(node2.rpc().stats().rejectedPermission == 1);
    CHECK(layer.stats().crossNodeRpcs >= 2);
    CHECK(c1.hits == 2 && c2.hits == 2);

    // --- 3. Crossing: authority handoff under fire ---------------------------------------------------
    CHECK(layer.stats().handoffsCommitted == 0);
    c1.walk = 110; // 860 -> 1300 m, across the border at 1000 m
    int shots = 0;
    int stepsSinceShot = 0;
    int ticksWithoutAuthority = 0;
    REQUIRE(cytest::pumpUntil(20'000,
        [&](std::int64_t now) {
            if (shots < 6 && ++stepsSinceShot >= 12) { // p2 keeps shooting while p1 crosses
                stepsSinceShot = 0;
                ++shots;
                (void)c2.client->core().sendServerRpc(kRpcShoot, p2, aimAtP1.view());
            }
            step(now);
            ticksWithoutAuthority += !node1.isAuthoritative(p1) && !node2.isAuthoritative(p1) ? 1 : 0;
        },
        [&] {
            const NetEntity *e = node2.world().find(p1);
            const Replica *r = c1.client->core().find(p1);
            return shots == 6 && e != nullptr && node2.isAuthoritative(p1) && e->data.state.position.x == at(130'000.0).x &&
                   payloadOf(e->data).health == 30 && r != nullptr && r->data == e->data && !node1.world().contains(p1);
        }));
    {
        const NetEntity *e = node2.world().find(p1);
        const AvatarPayload payload = payloadOf(e->data);
        const HandoffStats &handoff = node1.handoff().stats();
        std::printf("    handoff node 1 -> node 2 in %.1f ms; %llu message(s) held meanwhile; %d tick(s) in transit\n",
                    handoff.lastLatencyMs, static_cast<unsigned long long>(layer.stats().messagesHeld),
                    ticksWithoutAuthority);
        // Every input was applied exactly once, in order, across two nodes and a lossy client link.
        CHECK(payload.inputs == 150);
        CHECK(e->data.lastInputTick == 150);
        CHECK(e->data.state.position.x == origin.x + 130'000.0);
        // Every shot landed exactly once, wherever the target was simulated at that instant.
        CHECK(payload.health == 30);
        CHECK(nodes[0]->damageApplied + nodes[1]->damageApplied == 2 + 6);
        CHECK(handoff.completed == 1 && handoff.aborted == 0);
        CHECK(node2.handoff().stats().acquired == 1);
        CHECK(layer.stats().handoffsCommitted == 1 && layer.stats().handoffsAborted == 0);
        CHECK(layer.authorityOf(p1) == 2);
        CHECK(e->data.owner == c1.client->core().localNode());
        CHECK(node1.authoritativeCount() == 0 && node2.authoritativeCount() == 2);
        CHECK(layer.world().size() == 2);
    }
    // The client noticed nothing: same session, same entity, versions only ever growing.
    CHECK(!c1.disconnected && !c2.disconnected);
    CHECK(c1.despawns == 0 && c2.despawns == 0);
    CHECK(c1.versionRegressions == 0 && c2.versionRegressions == 0);
    CHECK(c1.client->core().find(p1)->data.authority == 2);
    CHECK(c1.client->core().ackedInputTick() == 150);
    CHECK(c1.hits == 8 && c2.hits == 8);
    CHECK_MSG(doubleAuthorities == 0, std::to_string(doubleAuthorities));
    CHECK(worstTotal == 2);

    // --- 4. Dynamic split under load, then merge -----------------------------------------------------
    std::vector<NetEntityId> npcs;
    for (int i = 0; i < 300; ++i) {
        EntityData data;
        data.typeId = kTypeNpc;
        // Spread over the zone, denser to the west: the balanced cut is not the middle of the box.
        const double x = i < 200 ? 4'000.0 + 200.0 * i : 45'000.0 + 500.0 * (i - 200);
        data.state.position = at(x, 10'000.0 + 250.0 * i);
        npcs.push_back(node1.spawn(data).id);
    }
    expectedTotal = 302;
    SplitConfig split;
    split.enabled = true;
    split.splitEntityThreshold = 150;
    split.mergeEntityThreshold = 80;
    split.sustainUs = 300'000;
    split.cooldownUs = 800'000;
    layer.splitter().setConfig(split);
    SplitDecision lastDecision;
    layer.callbacks.onZonesChanged = [&](const SplitDecision &decision) { lastDecision = decision; };

    REQUIRE(cytest::pumpUntil(20'000, step, [&] {
        return layer.stats().splits == 1 && node1.handoff().outgoingCount() == 0 &&
               node1.authoritativeCount() + node3.authoritativeCount() == 300 && node3.authoritativeCount() >= 100 &&
               layer.world().size() == 302;
    }));
    cytest::pumpFor(300, step);
    std::printf("    split: zone cut at x = +%.1f m, node 1 keeps %zu entities, node 3 takes %zu (worst handoff %.1f ms)\n",
                (lastDecision.coordinate - origin.x) / 100.0, node1.authoritativeCount(), node3.authoritativeCount(),
                node1.handoff().stats().worstLatencyMs);
    CHECK(lastDecision.kind == SplitDecision::Kind::Split && lastDecision.zone == zoneA && lastDecision.targetNode == 3);
    CHECK(layer.zones().zones().size() == 3);
    CHECK(layer.zones().zonesOf(3).size() == 1 && layer.zones().find(layer.zones().zonesOf(3)[0])->parent == zoneA);
    CHECK(layer.idleNodes().empty());
    // Balanced: the cut put half of the population on each side (an entity closer to the cut than
    // the handoff hysteresis stays where it is until it moves).
    const std::size_t movedBySplit = node3.authoritativeCount();
    CHECK(node1.authoritativeCount() + movedBySplit == 300);
    CHECK_MSG(movedBySplit >= 147 && movedBySplit <= 150, std::to_string(movedBySplit));
    CHECK(lastDecision.coordinate - origin.x > 30'000.0 && lastDecision.coordinate - origin.x < 40'000.0);
    for (const NetEntityId id : npcs) {
        const NetEntity *mirrored = layer.world().find(id);
        REQUIRE(mirrored != nullptr);
        const double beyondCut = mirrored->data.state.position.x - lastDecision.coordinate;
        if (beyondCut >= 0.0 && beyondCut < 200.0) { // SimNodeConfig::handoffHysteresis (2 m)
            continue; // inside the hysteresis band: either node is right
        }
        const NodeId expected = beyondCut < 0.0 ? 1 : 3;
        if (layer.authorityOf(id) != expected) {
            CHECK_MSG(false, "an entity is simulated by the wrong node after the split");
            break;
        }
    }
    CHECK_MSG(doubleAuthorities == 0, std::to_string(doubleAuthorities));
    CHECK(worstTotal == 302); // never more simulated entities than exist: none was duplicated
    // The clients kept their sessions and saw 150 entities change node without one despawn.
    REQUIRE(cytest::pumpUntil(15'000, step, [&] {
        return c1.client->core().replicas().size() == 302 && c2.client->core().replicas().size() == 302;
    }));
    CHECK(c1.despawns == 0 && c2.despawns == 0 && !c1.disconnected && !c2.disconnected);
    CHECK(c1.versionRegressions == 0 && c2.versionRegressions == 0);

    // The crowd leaves: 20 entities remain on each side, and the two halves are merged back.
    std::size_t kept1 = 0;
    std::size_t kept3 = 0;
    for (const NetEntityId id : npcs) {
        if (node1.isAuthoritative(id) && ++kept1 > 20) {
            CHECK(node1.destroy(id));
        } else if (node3.isAuthoritative(id) && ++kept3 > 20) {
            CHECK(node3.destroy(id));
        }
    }
    const std::size_t kept3Final = std::min<std::size_t>(kept3, 20);
    const std::size_t remaining = std::min<std::size_t>(kept1, 20) + kept3Final;
    CHECK(remaining == 40);
    expectedTotal = 42;
    worstTotal = 0;
    REQUIRE(cytest::pumpUntil(20'000, step, [&] {
        return layer.stats().merges == 1 && node3.authoritativeCount() == 0 && node3.handoff().outgoingCount() == 0 &&
               node1.authoritativeCount() == 40 && layer.world().size() == 42;
    }));
    cytest::pumpFor(300, step);
    CHECK(lastDecision.kind == SplitDecision::Kind::Merge && lastDecision.zone == zoneA);
    CHECK(layer.zones().zones().size() == 2 && layer.zones().find(zoneA)->bounds == boundsA);
    CHECK(layer.idleNodes() == std::vector<NodeId>{3}); // node 3 is free again
    CHECK(node3.handoff().stats().completed == kept3Final && node3.handoff().stats().aborted == 0);
    CHECK(layer.stats().splits == 1 && layer.stats().merges == 1 && layer.stats().handoffsAborted == 0);
    CHECK(layer.stats().handoffsCommitted == 1 + movedBySplit + kept3Final);
    CHECK_MSG(doubleAuthorities == 0, std::to_string(doubleAuthorities));
    CHECK(worstTotal == 42);
    REQUIRE(cytest::pumpUntil(15'000, step, [&] {
        return c1.client->core().replicas().size() == 42 && c2.client->core().replicas().size() == 42;
    }));
    CHECK(c1.despawns == 260 && c2.despawns == 260); // exactly the entities the game destroyed
    CHECK(c1.avatarDespawns == 0 && c2.avatarDespawns == 0);
    CHECK(!c1.disconnected && !c2.disconnected);
    CHECK(layer.stats().rejectedUpdates == 0 && layer.stats().unroutable == 0);
    for (const auto &side : nodes) {
        CHECK(side->node->stats().misrouted == 0);
    }

    // --- 5. A SimNode dies: its entities are handed to a survivor ---------------------------------------
    NodeId lostNode = kInvalidNode;
    layer.callbacks.onNodeLost = [&](NodeId node) { lostNode = node; };
    CHECK(node2.isAuthoritative(p1) && node2.isAuthoritative(p2));
    expectedTotal = 0; // two entities are simulated by nobody until they are adopted
    nodes[1]->node.reset();
    nodes[1]->end.shutdown();
    REQUIRE(cytest::pumpUntil(30'000, step, [&] { return lostNode == 2; }));
    CHECK(layer.nodes() == (std::vector<NodeId>{1, 3}));
    CHECK(layer.authorityOf(p1) == 2); // still recorded as node 2's: nothing was thrown away
    // The application's recovery policy, in two calls: node 1 takes over the zone and the entities.
    layer.editZones([](ZoneDirectory &zones) {
        for (const ZoneId zone : zones.zonesOf(2)) {
            zones.assign(zone, 1);
        }
    });
    CHECK(layer.adoptOrphans(2, 1) == 2);
    CHECK(layer.adoptOrphans(2, 1) == 0);
    REQUIRE(cytest::pumpUntil(10'000, step, [&] { return node1.isAuthoritative(p1) && node1.isAuthoritative(p2); }));
    expectedTotal = 42;
    CHECK(node1.authoritativeCount() == 42 && layer.authorityOf(p1) == 1 && layer.authorityOf(p2) == 1);
    CHECK(payloadOf(node1.world().find(p1)->data).inputs == 150); // resumed from the last uploaded state
    // The client plays on, with the same session, on the surviving node.
    c1.walk = 5;
    REQUIRE(cytest::pumpUntil(10'000, step, [&] {
        const NetEntity *e = node1.world().find(p1);
        const Replica *r = c1.client->core().find(p1);
        return e->data.state.position.x == origin.x + 132'000.0 && r != nullptr && r->data == e->data;
    }));
    CHECK(payloadOf(node1.world().find(p1)->data).inputs == 155);
    CHECK(!c1.disconnected && !c2.disconnected && c1.avatarDespawns == 0 && c2.avatarDespawns == 0);
    CHECK(c1.versionRegressions == 0 && c2.versionRegressions == 0);
    CHECK_MSG(doubleAuthorities == 0, std::to_string(doubleAuthorities));

    for (auto &side : clients) {
        side->client.reset();
        side->end.shutdown();
    }
    for (auto &side : nodes) {
        side->node.reset();
        side->end.shutdown();
    }
    layerResult.value().reset();
    layerClientEnd.shutdown();
    layerMeshEnd.shutdown();
}

CY_TEST_MAIN()
