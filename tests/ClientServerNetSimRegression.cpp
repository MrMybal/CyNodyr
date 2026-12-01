// Milestone 1: authoritative client-server replication under a hostile network.
//
// One server and eight clients, on CyTransport::Loopback and CyTransport::Udp, with 120 ms of ping,
// 8 % of loss and 20 ms of jitter. Checks exact convergence, interest filtering at 10^9 cm (10^4 km),
// adaptive rates, the bandwidth budget, RPC authorisation and the anti-flood limiter.

#include "TestHarness.h"
#include "TestNet.h"

#include <cynodyr/core/Hash.h>
#include <cynodyr/topology/ClientServer.h>

#include <cyskalyr/core/Math.h>
#include <cyskalyr/core/Scalar.h>

#include <map>
#include <set>
#include <string>

using namespace cynodyr;
using cytest::Transport;

namespace {

constexpr RpcId kRpcSpam = rpcId("Test.Spam");
constexpr RpcId kRpcJump = rpcId("Avatar.Jump");
constexpr RpcId kRpcEmote = rpcId("Avatar.Emote");
constexpr RpcId kRpcNotify = rpcId("Client.Notify");
constexpr RpcId kRpcExplosion = rpcId("World.Explosion");
constexpr TypeId kTypeAvatar = typeId("Avatar");
constexpr TypeId kTypeNpc = typeId("Npc");
constexpr TypeId kTypeGameState = typeId("GameState");

constexpr int kClientCount = 8;
constexpr std::size_t kClientCountZ = 8;
constexpr double kRange = 100'000.0; // 1 km
const cyskalyr::DVec3 kClusterA{0.0, 0.0, 0.0};
const cyskalyr::DVec3 kClusterB{1.0e9, -1.0e9, 1.0e9}; // ten thousand kilometres away on every axis

struct Npc {
    NetEntityId id;
    cyskalyr::DVec3 base;
    double amplitude;
    double phase;
    bool atB;
};

struct ClientSide {
    cytest::Endpoint end;
    std::unique_ptr<GameClient> client;
    bool joined{false};
    bool disconnected{false};
    ErrorCode disconnectReason{ErrorCode::Ok};
    int notifications{0};
    int explosions{0};
    std::map<std::uint64_t, int> updates; // entity -> onUpdate count
};

std::vector<std::uint8_t> bytesOf(std::string_view text) { return {text.begin(), text.end()}; }

} // namespace

CY_TEST(Snapshot_RecoversWhenTheReceiverLostItsBaseline) {
    EntityWorld world(1);
    EntityData data;
    data.state.position = {1.0e9, 200.0, 100.0}; // 10^4 km away
    data.state.payload = {1, 2, 3, 4};
    const NetEntityId id = world.spawn(data).id;
    SnapshotLimits limits;
    limits.maxHistory = 2; // a receiver that remembers very little
    SnapshotSender sender(defaultNetSerializer(), limits);
    SnapshotReceiver receiver(defaultNetSerializer(), limits);
    const Relevance relevant{id, 0.0, 60.0};
    sender.setRelevant(std::span<const Relevance>(&relevant, 1), 1.0);

    TimeUs now = 0;
    ByteWriter packet;
    const auto send = [&] {
        sender.beginTick(1.0);
        now += 1'000'000; // past any resend delay
        REQUIRE(sender.buildPacket(world, 1, 0, now, 1200, 1200, packet));
        SnapshotHeader header;
        SnapshotReceiver::Changes changes;
        CHECK(receiver.onPacket(packet.view(), header, changes).ok());
    };
    const auto acknowledge = [&](bool delivered) {
        ByteWriter ack;
        receiver.writeAck(ack);
        if (delivered) {
            ByteReader reader(ack.view());
            CHECK(sender.onAck(reader));
        }
    };
    const auto move = [&] { world.mutate(id, [](EntityData &d) { d.state.position.x += 25.0; }); };

    send();
    acknowledge(true); // version 1 is the confirmed baseline
    for (int i = 0; i < 2; ++i) {
        move();
        send();
        acknowledge(false); // every acknowledgement is lost: the sender keeps diffing against version 1...
    }
    CHECK(receiver.find(id)->version == world.find(id)->version);
    move();
    send(); // ...which the receiver has forgotten by now: it cannot decode this one
    CHECK(receiver.find(id)->version < world.find(id)->version);
    acknowledge(false); // and its request for a full state is lost too
    move();
    send();
    acknowledge(true); // repeated here, together with acknowledgements of packets it could not apply
    CHECK(!sender.synchronized(world)); // the sender must not believe those were applied
    send(); // a full state
    acknowledge(true);
    const Replica *replica = receiver.find(id);
    REQUIRE(replica != nullptr);
    CHECK(replica->version == world.find(id)->version && replica->data == world.find(id)->data);
    CHECK(sender.synchronized(world));
    CHECK(sender.stats().fullUpdates == 2);
    // And the stream goes on with deltas.
    move();
    send();
    acknowledge(true);
    CHECK(receiver.find(id)->data == world.find(id)->data && sender.synchronized(world));
    CHECK(sender.stats().fullUpdates == 2);
}

CY_NET_TEST(ClientServer_ConvergesFiltersAndResistsFlood) {
    const auto sim = cytest::makeSim(60.0, 20.0, 0.08);
    cytest::Network network(transport);

    // --- Server ------------------------------------------------------------------------------------
    cytest::Endpoint serverEnd = network.make("server", sim);
    REQUIRE(serverEnd.backend != nullptr);
    ServerConfig config;
    config.tickRate = 60;
    // 50 m, 150 m, 400 m, 1 km.
    config.interest.tiers = {{5'000.0, 60.0}, {15'000.0, 20.0}, {40'000.0, 5.0}, {kRange, 1.0}};
    config.bandwidth.maxBps = 96'000; // 12 kB/s per client: less than "everything, every tick" needs
    config.bandwidth.minBps = 96'000;
    config.rpcLimit = {30.0, 60.0};
    config.maxViolations = 1500;
    auto serverResult = GameServer::create(serverEnd.backend, config);
    REQUIRE(serverResult.ok());
    GameServer &server = *serverResult.value();
    EntityWorld &world = server.world();
    REQUIRE(server.listen(serverEnd.listenSpec()).ok());

    std::map<PeerId, int> indexOf;
    std::vector<NetEntityId> avatars(kClientCount);
    int rejectedJoins = 0;
    server.core().callbacks.onJoinRequest = [&](const PeerId &, std::span<const std::uint8_t> payload) {
        const bool ok = std::string_view(reinterpret_cast<const char *>(payload.data()), payload.size()) == "letmein";
        rejectedJoins += ok ? 0 : 1;
        return ok;
    };
    server.core().callbacks.onClientJoined = [&](const PeerId &peer, NodeId node) {
        const int index = indexOf.at(peer);
        const cyskalyr::DVec3 &cluster = index < kClientCount / 2 ? kClusterA : kClusterB;
        EntityData data;
        data.typeId = kTypeAvatar;
        data.owner = node;
        data.authority = config.nodeId;
        data.state.position = cluster + cyskalyr::DVec3{200.0 * index, 100.0, 0.0};
        avatars[static_cast<std::size_t>(index)] = world.spawn(data).id;
        // Client 0 also sees the "admin" layer.
        server.core().setViewEntity(peer, avatars[static_cast<std::size_t>(index)], index == 0 ? 3u : 1u);
    };

    int spamExecuted = 0;
    int jumps = 0;
    int emotes = 0;
    REQUIRE(server.rpc().bind(RpcKind::Server, kRpcSpam, [&](const RpcContext &, ByteReader &) {
        ++spamExecuted;
        return Status{};
    }).ok());
    RpcPolicy ownedOnly;
    ownedOnly.requireOwnership = true;
    REQUIRE(server.rpc().bind(RpcKind::Server, kRpcJump, [&](const RpcContext &context, ByteReader &args) {
        const double height = args.f64();
        if (!args.ok() || height <= 0.0 || height > 300.0) { // 3 m
            return Status{ErrorCode::InvalidArgument}; // the server validates what a client asks for
        }
        ++jumps;
        world.mutate(context.entity, [&](EntityData &d) { d.state.position.z += height; });
        return Status{};
    }, ownedOnly).ok());
    REQUIRE(server.rpc().bind(RpcKind::Server, kRpcEmote, [&](const RpcContext &, ByteReader &) {
        ++emotes;
        return Status{};
    }).ok());

    // --- World -------------------------------------------------------------------------------------
    std::vector<Npc> npcs;
    const auto spawnNpc = [&](const cyskalyr::DVec3 &cluster, bool atB, double dist, double angle, std::uint32_t layer) {
        EntityData data;
        data.typeId = kTypeNpc;
        data.authority = config.nodeId;
        data.layerMask = layer;
        const cyskalyr::DVec3 base =
            cluster + cyskalyr::DVec3{dist * cyskalyr::cos(angle), dist * cyskalyr::sin(angle), 0.0};
        data.state.position = base;
        data.state.payload = {0, 0, 0, 0, 7, 7, 7, 7};
        const NetEntityId id = world.spawn(data).id;
        npcs.push_back({id, base, 500.0 + cyskalyr::fmod(dist, 1'100.0), angle, atB});
        return id;
    };
    for (int i = 0; i < 40; ++i) {
        // Distances from 10 m to 880 m: every rate tier is populated, nothing in the hysteresis band.
        const double dist = 1'000.0 + 2'200.0 * i + 37.0 * i;
        spawnNpc(kClusterA, false, dist, 0.7 * i, 1);
        spawnNpc(kClusterB, true, dist, 1.3 * i, 1);
    }
    std::vector<NetEntityId> nowhere;
    for (int i = 0; i < 10; ++i) {
        nowhere.push_back(spawnNpc({5.0e8 + 1'000.0 * i, 0.0, 0.0}, false, 500.0, 0.3 * i, 1));
    }
    std::vector<NetEntityId> adminOnly;
    for (int i = 0; i < 5; ++i) {
        adminOnly.push_back(spawnNpc(kClusterA, false, 3'000.0 + 100.0 * i, 2.0 + i, 2));
    }
    EntityData gameState;
    gameState.typeId = kTypeGameState;
    gameState.authority = config.nodeId;
    gameState.flags = EntityFlags::AlwaysRelevant;
    gameState.state.position = {12'300.0, 78'900.0, 45'600.0};
    gameState.state.payload = bytesOf("round=1");
    const NetEntityId gameStateId = world.spawn(gameState).id;

    // --- Clients -----------------------------------------------------------------------------------
    std::vector<ClientSide> clients(kClientCount);
    for (int i = 0; i < kClientCount; ++i) {
        ClientSide &c = clients[static_cast<std::size_t>(i)];
        c.end = network.make("client" + std::to_string(i), sim);
        REQUIRE(c.end.backend != nullptr);
        indexOf[c.end.id] = i;
        auto created = GameClient::create(c.end.backend);
        REQUIRE(created.ok());
        c.client = std::move(created).value();
        ClientCore &core = c.client->core();
        core.callbacks.onJoined = [&c](NodeId) { c.joined = true; };
        core.callbacks.onDisconnected = [&c](ErrorCode reason) {
            c.disconnected = true;
            c.disconnectReason = reason;
        };
        core.callbacks.onUpdate = [&c](const Replica &replica) { ++c.updates[replica.id.value]; };
        (void)core.rpc().bind(RpcKind::Client, kRpcNotify, [&c](const RpcContext &, ByteReader &args) {
            c.notifications += args.str(32) == "hello" ? 1 : 100;
            return Status{};
        });
        (void)core.rpc().bind(RpcKind::Multicast, kRpcExplosion, [&c](const RpcContext &, ByteReader &) {
            ++c.explosions;
            return Status{};
        });
        REQUIRE(c.client->connect(serverEnd.id, serverEnd.address(), bytesOf("letmein")).ok());
    }
    // A ninth client with the wrong token is refused at the door.
    ClientSide intruder;
    intruder.end = network.make("intruder", sim);
    indexOf[intruder.end.id] = 99;
    {
        auto created = GameClient::create(intruder.end.backend);
        REQUIRE(created.ok());
        intruder.client = std::move(created).value();
        intruder.client->core().callbacks.onJoined = [&](NodeId) { intruder.joined = true; };
        intruder.client->core().callbacks.onDisconnected = [&](ErrorCode reason) {
            intruder.disconnected = true;
            intruder.disconnectReason = reason;
        };
        REQUIRE(intruder.client->connect(serverEnd.id, serverEnd.address(), bytesOf("guess")).ok());
    }

    const NetEntityId nearA = npcs[0].id;  // cluster A, 10 m: the 60 Hz tier
    const NetEntityId farA = npcs[70].id;  // cluster A, ~790 m: the 1 Hz tier
    const Npc nearB = npcs[1];             // cluster B, 10 m
    bool moving = false;
    double simTime = 0.0;
    const auto simulate = [&](Tick) {
        if (!moving) {
            return;
        }
        simTime += 1.0 / 60.0;
        for (const Npc &npc : npcs) {
            world.mutate(npc.id, [&](EntityData &d) {
                // Cluster B moves by millimetres around 10^9 cm (10^4 km): only doubles hold that.
                const double scale = npc.atB ? 0.0004 : 1.0;
                d.state.position.x = npc.base.x + scale * npc.amplitude * cyskalyr::sin(simTime * 1.7 + npc.phase);
                d.state.position.y = npc.base.y + scale * npc.amplitude * cyskalyr::cos(simTime * 1.3 + npc.phase);
                d.state.velocity = {static_cast<float>(100.0 * cyskalyr::cos(simTime)),
                                    static_cast<float>(100.0 * simTime), 0.0f};
                d.state.payload[0] = static_cast<std::uint8_t>(d.state.payload[0] + 1);
            });
        }
    };
    const auto step = [&](std::int64_t now) {
        server.tick(now, simulate);
        for (auto &c : clients) {
            c.client->tick(now);
        }
        intruder.client->tick(now);
    };

    // --- Join --------------------------------------------------------------------------------------
    REQUIRE(cytest::pumpUntil(15'000, step, [&] {
        for (const auto &c : clients) {
            if (!c.joined) {
                return false;
            }
        }
        return intruder.disconnected;
    }));
    CHECK(server.core().clientCount() == kClientCountZ);
    CHECK(!intruder.joined);
    CHECK(intruder.disconnectReason == ErrorCode::PermissionDenied);
    CHECK(rejectedJoins == 1);
    std::set<NodeId> nodes;
    for (const auto &c : clients) {
        nodes.insert(c.client->core().localNode());
        CHECK(c.client->core().localNode() == server.core().nodeOf(c.end.id));
    }
    CHECK(nodes.size() == kClientCountZ && nodes.count(kInvalidNode) == 0 && nodes.count(config.nodeId) == 0);

    // --- Four seconds of movement, under the bandwidth budget ----------------------------------------
    std::vector<ClientStats> before(kClientCount);
    for (int i = 0; i < kClientCount; ++i) {
        before[static_cast<std::size_t>(i)] = *server.core().statsOf(clients[static_cast<std::size_t>(i)].end.id);
        clients[static_cast<std::size_t>(i)].updates.clear();
    }
    const std::int64_t movingSince = cytest::nowUs();
    moving = true;
    cytest::pumpFor(2000, step);
    // Mid-run events: a despawn, an entity leaving every interest set, an owner-only RPC, a
    // forbidden one, an unreliable one, a ClientRpc and an interest-filtered multicast.
    const NetEntityId removed = npcs[2].id; // cluster A, second closest
    CHECK(world.destroy(removed));
    const NetEntityId exiled = npcs[4].id;  // cluster A, third closest
    npcs[4].base = {-3.0e8, 0.0, 0.0}; // 3000 km away
    npcs.erase(npcs.begin() + 2);
    ByteWriter jump;
    jump.f64(150.0); // 1.5 m
    CHECK(clients[1].client->core().sendServerRpc(kRpcJump, avatars[1], jump.view()).ok());
    CHECK(clients[1].client->core().sendServerRpc(kRpcJump, avatars[2], jump.view()).ok()); // not its avatar
    ByteWriter cheat;
    cheat.f64(500'000.0);
    CHECK(clients[2].client->core().sendServerRpc(kRpcJump, avatars[2], cheat.view()).ok()); // refused by the handler
    for (int i = 0; i < 20; ++i) {
        (void)clients[1].client->core().sendServerRpc(kRpcEmote, avatars[1], {}, false);
    }
    ByteWriter hello;
    hello.str("hello");
    CHECK(server.core().sendClientRpc(clients[0].end.id, kRpcNotify, {}, hello.view()).ok());
    const std::size_t explosionRecipients = server.core().sendMulticastRpc(kRpcExplosion, nearA, {});
    cytest::pumpFor(2000, step);
    moving = false;
    const double movedSeconds = static_cast<double>(cytest::nowUs() - movingSince) / 1e6;

    double worstKbps = 0.0;
    for (int i = 0; i < kClientCount; ++i) {
        const ClientStats &after = *server.core().statsOf(clients[static_cast<std::size_t>(i)].end.id);
        const ClientStats &b = before[static_cast<std::size_t>(i)];
        const double wireBytes = static_cast<double>(after.snapshotBytes - b.snapshotBytes) +
                                 static_cast<double>(after.snapshotPackets - b.snapshotPackets) *
                                     static_cast<double>(config.packetOverheadBytes);
        // The budget: the configured rate over the period, plus one bucket and one packet of slack.
        const double allowed = 96'000.0 / 8.0 * movedSeconds + 1400.0 + 1300.0;
        CHECK_MSG(wireBytes <= allowed, std::to_string(wireBytes) + " > " + std::to_string(allowed));
        CHECK(wireBytes > allowed * 0.5); // and the budget is the binding constraint here, not idleness
        worstKbps = std::max(worstKbps, wireBytes * 8.0 / movedSeconds / 1000.0);
        CHECK(after.currentBps == 96'000);
    }
    std::printf("    %.1f s of movement, worst client %.1f kbit/s of a 96 kbit/s budget\n", movedSeconds, worstKbps);

    // Adaptive rates: the closest NPC was refreshed far more often than the farthest, which was not starved.
    {
        const auto &updates = clients[1].updates;
        const int nearCount = updates.count(nearA.value) ? updates.at(nearA.value) : 0;
        const int farCount = updates.count(farA.value) ? updates.at(farA.value) : 0;
        std::printf("    updates in %.1f s: near NPC %d, far NPC %d\n", movedSeconds, nearCount, farCount);
        CHECK_MSG(nearCount >= 40, std::to_string(nearCount));
        CHECK_MSG(farCount >= 1 && farCount <= 10, std::to_string(farCount));
        CHECK(nearCount > farCount * 5);
    }

    // --- Exact convergence once the world rests --------------------------------------------------------
    const bool synced = cytest::pumpUntil(15'000, step, [&] {
        for (const auto &c : clients) {
            if (!server.core().synchronized(c.end.id)) {
                return false;
            }
        }
        return true;
    });
    CHECK(synced);
    cytest::pumpFor(400, step); // let the last acknowledged packets be what the clients hold

    for (int i = 0; i < kClientCount; ++i) {
        const ClientSide &c = clients[static_cast<std::size_t>(i)];
        const ClientCore &core = c.client->core();
        const NetEntity *avatar = world.find(avatars[static_cast<std::size_t>(i)]);
        REQUIRE(avatar != nullptr);
        const std::uint32_t viewMask = i == 0 ? 3u : 1u;
        std::size_t expected = 0;
        std::size_t mismatched = 0;
        for (const auto &[id, entity] : world.entities()) {
            const bool always = (entity.data.flags & EntityFlags::AlwaysRelevant) != 0;
            const double d = distance(entity.data.state.position, avatar->data.state.position);
            const bool relevant = (entity.data.layerMask & viewMask) != 0 && (always || d <= kRange);
            const Replica *replica = core.find(id);
            if (!relevant) {
                CHECK_MSG(replica == nullptr, "client " + std::to_string(i) + " holds an irrelevant entity");
                continue;
            }
            ++expected;
            if (replica == nullptr || replica->version != entity.version || !(replica->data == entity.data)) {
                ++mismatched;
            }
        }
        CHECK_MSG(mismatched == 0, "client " + std::to_string(i) + ": " + std::to_string(mismatched) + " mismatches");
        CHECK_MSG(core.replicas().size() == expected,
                  std::to_string(core.replicas().size()) + " replicas, expected " + std::to_string(expected));
        CHECK(core.find(removed) == nullptr);
        CHECK(core.find(exiled) == nullptr);
        CHECK(core.find(gameStateId) != nullptr);
        for (const NetEntityId id : nowhere) {
            CHECK(core.find(id) == nullptr);
        }
        for (const NetEntityId id : adminOnly) {
            CHECK((core.find(id) != nullptr) == (i == 0)); // relevance layers
        }
        // Interest filtering at 10^9 cm: a client holds its own cluster only.
        // 40 NPCs + 4 avatars + the game state, minus the despawned and the exiled for cluster A.
        const std::size_t clusterExpected = i < kClientCount / 2 ? (40 - 2 + 4 + 1 + (i == 0 ? 5 : 0)) : (40 + 4 + 1);
        CHECK_MSG(expected == clusterExpected, std::to_string(expected) + " vs " + std::to_string(clusterExpected));
        // Millimetre motion at 10^9 cm survived the wire bit for bit (checked by == above); show one.
        if (i == kClientCount - 1) {
            const Replica *replica = core.find(nearB.id);
            REQUIRE(replica != nullptr);
            const double offset = replica->data.state.position.x - nearB.base.x;
            CHECK(cyskalyr::abs(replica->data.state.position.x) > 9.9e8);
            CHECK(offset != 0.0 && cyskalyr::abs(offset) < 1.0); // under 1 cm
        }
    }

    // --- RPC authorisation -------------------------------------------------------------------------
    CHECK(jumps == 1);                                         // its own avatar, valid argument
    CHECK(server.rpc().stats().rejectedPermission == 1);       // someone else's avatar
    CHECK(server.rpc().stats().handlerErrors == 1);            // a jump of 5 km
    CHECK_MSG(emotes >= 10 && emotes <= 20, std::to_string(emotes)); // unreliable: most arrive
    CHECK(clients[0].notifications == 1);
    CHECK(explosionRecipients == 4);
    for (int i = 0; i < kClientCount; ++i) {
        CHECK(clients[static_cast<std::size_t>(i)].explosions == (i < kClientCount / 2 ? 1 : 0));
        if (i != 0) {
            CHECK(clients[static_cast<std::size_t>(i)].notifications == 0);
        }
    }
    const NetEntity *jumper = world.find(avatars[1]);
    REQUIRE(jumper != nullptr);
    CHECK(jumper->data.state.position.z == 150.0);

    // --- Anti-flood --------------------------------------------------------------------------------
    ClientSide &flooder = clients[7];
    const std::int64_t floodStart = cytest::nowUs();
    for (int i = 0; i < 3000; ++i) {
        (void)flooder.client->core().sendServerRpc(kRpcSpam, {}, {});
    }
    const std::uint8_t junk[] = {0xFF, 0xEE, 0xDD};
    for (int i = 0; i < 200; ++i) {
        (void)flooder.client->bridge().sendDatagram(serverEnd.id, DatagramChannel::Input, junk);
    }
    CHECK(cytest::pumpUntil(15'000, step, [&] { return flooder.disconnected; }));
    const double floodSeconds = static_cast<double>(cytest::nowUs() - floodStart) / 1e6;
    CHECK(flooder.disconnectReason == ErrorCode::RateLimited);
    CHECK_MSG(spamExecuted >= 1 && spamExecuted <= 60 + static_cast<int>(30.0 * (floodSeconds + 1.0)),
              std::to_string(spamExecuted));
    CHECK(server.rpc().stats().rejectedRateLimited >= 1000);
    std::printf("    flood: %d of 3000 RPCs executed in %.1f s, flooder kicked\n", spamExecuted, floodSeconds);
    // The others are untouched: still connected, and their own RPC budget is intact.
    CHECK(cytest::pumpUntil(5000, step, [&] { return server.core().clientCount() == kClientCountZ - 1; }));
    CHECK(clients[1].client->core().sendServerRpc(kRpcJump, avatars[1], jump.view()).ok());
    CHECK(cytest::pumpUntil(5000, step, [&] { return jumps == 2; }));
    for (int i = 0; i < kClientCount - 1; ++i) {
        CHECK(!clients[static_cast<std::size_t>(i)].disconnected);
        CHECK(server.core().statsOf(clients[static_cast<std::size_t>(i)].end.id)->violations <= 2);
    }

    for (auto &c : clients) {
        c.client.reset();
        c.end.shutdown();
    }
    intruder.client.reset();
    intruder.end.shutdown();
    serverResult.value().reset();
    serverEnd.shutdown();
}

CY_TEST_MAIN()
