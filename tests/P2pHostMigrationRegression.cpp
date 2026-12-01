// Milestone 3: peer-to-peer listen-server, per-entity authority and host migration.
//
// Four peers play on CyTransport::Loopback and CyTransport::Udp under 120 ms of ping, 8 % of loss
// and jitter. The host is killed abruptly, twice in a row: each time the survivors elect the same
// successor in under a second and the world continues with every entity, none duplicated.

#include "TestHarness.h"
#include "TestNet.h"

#include <cynodyr/core/Hash.h>
#include <cynodyr/topology/HostSession.h>
#include <cynodyr/topology/PeerToPeer.h>

#include <cstring>
#include <map>
#include <set>
#include <string>

using namespace cynodyr;
using cytest::Transport;

namespace {

constexpr TypeId kTypeAvatar = typeId("Avatar");
constexpr TypeId kTypeWorld = typeId("WorldObject");
constexpr TypeId kTypeCrate = typeId("Crate");
constexpr int kWorldObjects = 20;

std::uint32_t counterOf(const EntityData &data) {
    std::uint32_t counter = 0;
    if (data.state.payload.size() >= sizeof counter) {
        std::memcpy(&counter, data.state.payload.data(), sizeof counter);
    }
    return counter;
}
void setCounter(EntityState &state, std::uint32_t counter) {
    state.payload.resize(sizeof counter);
    std::memcpy(state.payload.data(), &counter, sizeof counter);
}

struct PeerSide {
    std::string name;
    cytest::Endpoint end;
    std::unique_ptr<PeerNode> node;
    bool alive{true};
    std::uint32_t avatarRequest{0};
    bool awaitingAvatar{false};
    NetEntityId avatar{};
    EntityState avatarState{};
    EntityState crateState{};
    int migrations{0};
    int migrationsExpected{0};
    bool becameHost{false};
    bool sessionLost{false};
    ErrorCode lostReason{ErrorCode::Ok};
    std::int64_t lostAtUs{0};
    NodeId nodeBefore{kInvalidNode};
};

using View = std::map<std::uint64_t, EntityData>;

View viewOf(const PeerNode &node) {
    View view;
    node.forEachEntity([&](NetEntityId id, const EntityData &data) { view[id.value] = data; });
    return view;
}

} // namespace

CY_NET_TEST(P2p_HostCrashElectsSuccessorAndKeepsTheWorld) {
    const auto sim = cytest::makeSim(60.0, 20.0, 0.08);
    cytest::Network network(transport);
    P2pConfig config;
    config.bridge.keepAliveIntervalUs = 50'000;
    config.bridge.peerTimeoutUs = 400'000; // host loss is noticed within 0.4 s of silence

    std::vector<std::unique_ptr<PeerSide>> peers;
    const auto addPeer = [&](const std::string &name) -> PeerSide & {
        auto side = std::make_unique<PeerSide>();
        side->name = name;
        side->end = network.make(name, sim);
        auto created = PeerNode::create(side->end.backend, config);
        if (created.ok()) {
            side->node = std::move(created).value();
            (void)side->node->listen(side->end.listenSpec());
            side->node->setAdvertisedAddress(side->end.address());
            PeerSide *raw = side.get();
            side->node->callbacks.onSpawnResult = [raw](std::uint32_t, NetEntityId id) {
                if (raw->awaitingAvatar) {
                    raw->awaitingAvatar = false;
                    raw->avatar = id;
                }
            };
            side->node->callbacks.onHostMigrated = [raw](NodeId, NodeId, bool localIsHost) {
                ++raw->migrations;
                raw->becameHost = raw->becameHost || localIsHost;
            };
            side->node->callbacks.onSessionLost = [raw](ErrorCode reason) {
                raw->sessionLost = true;
                raw->lostReason = reason;
                raw->lostAtUs = cytest::nowUs();
            };
        }
        peers.push_back(std::move(side));
        return *peers.back();
    };
    for (const char *name : {"alice", "bob", "carol", "dave"}) {
        REQUIRE(addPeer(name).node != nullptr);
    }
    REQUIRE(peers[0]->node->host().ok());
    for (std::size_t i = 1; i < peers.size(); ++i) {
        REQUIRE(peers[i]->node->join(peers[0]->end.id, peers[0]->end.address()).ok());
    }

    // The world (centimetres, Z up): objects the host simulates, 100 m apart, and a crate whose
    // authority can move.
    for (int i = 0; i < kWorldObjects; ++i) {
        EntityData data;
        data.typeId = kTypeWorld;
        data.state.position = {10'000.0 * i, 0.0, 0.0};
        setCounter(data.state, 0);
        (void)peers[0]->node->spawn(data);
    }
    NetEntityId crate{};
    {
        EntityData data;
        data.typeId = kTypeCrate;
        data.flags = EntityFlags::TransferableAuthority;
        data.state.position = {500.0, 500.0, 100.0}; // 1 m above the ground
        peers[0]->node->callbacks.onSpawnResult = [&](std::uint32_t, NetEntityId id) { crate = id; };
        (void)peers[0]->node->spawn(data);
        PeerSide *raw = peers[0].get();
        raw->node->callbacks.onSpawnResult = [raw](std::uint32_t, NetEntityId id) {
            if (raw->awaitingAvatar) {
                raw->awaitingAvatar = false;
                raw->avatar = id;
            }
        };
    }
    REQUIRE(crate.valid());

    // --- The "game": every peer runs the same code, whatever its role ---------------------------------
    bool moving = false;
    PeerSide *crateHolder = nullptr;
    const auto step = [&](std::int64_t now) {
        for (auto &side : peers) {
            if (!side->alive) {
                continue;
            }
            PeerNode &node = *side->node;
            if (node.ready()) {
                if (side->avatarRequest == 0) {
                    EntityData data;
                    data.typeId = kTypeAvatar;
                    data.state.position = {0.0, 1'000.0 * static_cast<double>(peers.size()), 0.0};
                    side->avatarState = data.state;
                    side->awaitingAvatar = true; // set before spawn(): the host answers synchronously
                    side->avatarRequest = node.spawn(data);
                }
                if (moving && side->avatar.valid() && node.hasAuthority(side->avatar)) {
                    side->avatarState.position.x += 5.0; // 5 cm forward per step
                    setCounter(side->avatarState, counterOf(EntityData{.state = side->avatarState}) + 1);
                    (void)node.setState(side->avatar, side->avatarState);
                }
                if (moving && side.get() == crateHolder && node.hasAuthority(crate)) {
                    side->crateState.position.z += 1.0; // lifted 1 cm per step
                    (void)node.setState(crate, side->crateState);
                }
                if (moving && node.isHost()) {
                    // Whoever hosts simulates the world objects.
                    std::vector<std::pair<NetEntityId, EntityState>> updates;
                    node.forEachEntity([&](NetEntityId id, const EntityData &data) {
                        if (data.typeId == kTypeWorld && data.authority == node.localNode()) {
                            EntityState state = data.state;
                            setCounter(state, counterOf(data) + 1);
                            state.position.y += 1.0;
                            updates.emplace_back(id, std::move(state));
                        }
                    });
                    for (const auto &[id, state] : updates) {
                        (void)node.setState(id, state);
                    }
                }
            }
            node.tick(now);
        }
    };
    const auto host = [&]() -> PeerSide * {
        for (auto &side : peers) {
            if (side->alive && side->node->isHost()) {
                return side.get();
            }
        }
        return nullptr;
    };
    const auto converged = [&]() {
        const PeerSide *h = host();
        if (h == nullptr) {
            return false;
        }
        const View reference = viewOf(*h->node);
        for (const auto &side : peers) {
            if (side->alive && (!side->node->ready() || viewOf(*side->node) != reference)) {
                return false;
            }
        }
        return true;
    };

    // --- Everybody joins, spawns an avatar; carol takes the crate --------------------------------------
    REQUIRE(cytest::pumpUntil(20'000, step, [&] {
        for (const auto &side : peers) {
            if (!side->node->ready() || !side->avatar.valid() || !side->node->hasAuthority(side->avatar)) {
                return false;
            }
        }
        return true;
    }));
    crateHolder = peers[2].get();
    {
        EntityData data;
        REQUIRE(cytest::pumpUntil(5000, step, [&] { return crateHolder->node->getEntity(crate, data); }));
        crateHolder->crateState = data.state;
        CHECK(!crateHolder->node->hasAuthority(crate));
        CHECK(crateHolder->node->setState(crate, data.state).code() == ErrorCode::PermissionDenied);
        CHECK(crateHolder->node->requestAuthority(crate).ok());
        // A world object is not transferable: the host refuses, and nothing changes.
        NetEntityId someWorldObject{};
        crateHolder->node->forEachEntity([&](NetEntityId id, const EntityData &d) {
            if (d.typeId == kTypeWorld) {
                someWorldObject = id;
            }
        });
        CHECK(crateHolder->node->requestAuthority(someWorldObject).ok());
        REQUIRE(cytest::pumpUntil(5000, step, [&] { return crateHolder->node->hasAuthority(crate); }));
        cytest::pumpFor(500, step);
        CHECK(!crateHolder->node->hasAuthority(someWorldObject));
    }
    moving = true;
    cytest::pumpFor(2000, step);
    moving = false;
    REQUIRE(cytest::pumpUntil(15'000, step, converged));

    const std::size_t entityTotal = static_cast<std::size_t>(kWorldObjects) + 1 + peers.size();
    CHECK(peers[0]->node->entityCount() == entityTotal);
    std::set<NodeId> nodeIds;
    for (auto &side : peers) {
        side->nodeBefore = side->node->localNode();
        nodeIds.insert(side->nodeBefore);
        CHECK(side->node->directory().size() == peers.size());
        CHECK(side->node->epoch() == 0);
    }
    CHECK(nodeIds.size() == peers.size());
    {
        EntityData data;
        CHECK(peers[1]->node->getEntity(crate, data) && data.authority == crateHolder->node->localNode());
        CHECK(data.state.position.z > 150.0); // carol lifted it and everybody saw it
        CHECK(peers[1]->node->getEntity(peers[3]->avatar, data) && data.state.position.x > 300.0);
    }

    // --- Kill the host, twice --------------------------------------------------------------------
    const auto killHostAndVerify = [&](std::uint32_t epoch) {
        REQUIRE(host() != nullptr);
        PeerSide &victim = *host();
        // The successor every survivor must elect: the earliest joiner still present. The join order
        // is the order in which the host admitted the peers, which a real network does not make
        // the order in which they were created.
        PeerSide *expected = nullptr;
        std::uint32_t lowestOrder = 0xFFFFFFFFu;
        for (const PeerInfo &info : victim.node->directory()) {
            for (auto &side : peers) {
                if (side->alive && side.get() != &victim && side->end.id == info.peer && info.joinOrder < lowestOrder) {
                    lowestOrder = info.joinOrder;
                    expected = side.get();
                }
            }
        }
        REQUIRE(expected != nullptr);
        PeerSide &successor = *expected;

        // Under live traffic, so that the survivors do not all hold the same last snapshot.
        moving = true;
        cytest::pumpFor(700, step);
        const View before = viewOf(*victim.node);
        std::map<std::uint64_t, std::uint32_t> freshestSeen; // per world object, among the survivors
        for (const auto &side : peers) {
            if (!side->alive || side.get() == &victim) {
                continue;
            }
            side->node->forEachEntity([&](NetEntityId id, const EntityData &data) {
                if (data.typeId == kTypeWorld) {
                    freshestSeen[id.value] = std::max(freshestSeen[id.value], counterOf(data));
                }
            });
        }
        const std::uint32_t successorSaw = [&] {
            std::uint32_t lowest = 0xFFFFFFFFu;
            successor.node->forEachEntity([&](NetEntityId, const EntityData &data) {
                if (data.typeId == kTypeWorld) {
                    lowest = std::min(lowest, counterOf(data));
                }
            });
            return lowest;
        }();

        // Abrupt stop: no goodbye. The Udp host also goes silent (every packet it sends is dropped).
        victim.alive = false;
        if (transport == Transport::Udp) {
            victim.end.setSim(cytest::makeSim(0.0, 0.0, 1.0));
        } else {
            victim.end.shutdown();
        }
        const std::int64_t killedAt = cytest::nowUs();
        std::int64_t electedAt = 0;
        const bool recovered = cytest::pumpUntil(10'000, step, [&] {
            if (electedAt == 0 && host() != nullptr) {
                electedAt = cytest::nowUs();
            }
            for (const auto &side : peers) {
                if (side->alive && (!side->node->ready() || side->node->epoch() != epoch)) {
                    return false;
                }
            }
            return electedAt != 0;
        });
        const std::int64_t recoveredAt = cytest::nowUs();
        REQUIRE(recovered);
        const double electMs = static_cast<double>(electedAt - killedAt) / 1000.0;
        const double recoverMs = static_cast<double>(recoveredAt - killedAt) / 1000.0;
        std::printf("    host %s killed: %s elected after %.0f ms, every survivor back in the session after %.0f ms\n",
                    victim.name.c_str(), successor.name.c_str(), electMs, recoverMs);
        CHECK_MSG(electMs < 1000.0, std::to_string(electMs));
        CHECK_MSG(recoverMs < 3000.0, std::to_string(recoverMs));

        // Deterministic election: the earliest joiner still present, and everyone agrees.
        CHECK(successor.node->isHost());
        CHECK(successor.becameHost);
        std::size_t survivors = 0;
        for (const auto &side : peers) {
            if (!side->alive) {
                continue;
            }
            ++survivors;
            CHECK(side->node->hostNode() == successor.node->localNode());
            CHECK(side->node->localNode() == side->nodeBefore); // identities survive the migration
            CHECK(!side->sessionLost);
            CHECK(side->node->isHost() == (side.get() == &successor));
        }

        for (const auto &side : peers) {
            if (side->alive) {
                ++side->migrationsExpected;
                CHECK(side->migrations == side->migrationsExpected);
            }
        }

        // The game goes on, then rests so that views can be compared.
        cytest::pumpFor(1500, step);
        moving = false;
        REQUIRE(cytest::pumpUntil(15'000, step, converged));
        const View after = viewOf(*successor.node);

        // No entity lost, none duplicated, none invented.
        CHECK_MSG(after.size() == before.size(), std::to_string(after.size()) + " vs " + std::to_string(before.size()));
        std::uint32_t worstRollback = 0;
        for (const auto &[id, was] : before) {
            const auto it = after.find(id);
            if (it == after.end()) {
                CHECK_MSG(false, "an entity was lost in the migration");
                continue;
            }
            const EntityData &now = it->second;
            CHECK(now.typeId == was.typeId);
            if (was.typeId == kTypeWorld) {
                CHECK(now.authority == successor.node->localNode()); // taken over by the new host
                // Continuity: the object resumed from a state the survivors had validated, and went on.
                CHECK(counterOf(now) > successorSaw);
                CHECK(counterOf(now) > counterOf(was) - 60);
                const std::uint32_t fresh = freshestSeen[id];
                worstRollback = std::max(worstRollback, fresh > successorSaw ? fresh - successorSaw : 0u);
            }
        }
        std::printf("    %zu entities before and after; freshest survivor was at most %u tick(s) ahead of the new host\n",
                    after.size(), worstRollback);
        // Entities simulated by the survivors never left their hands.
        for (const auto &side : peers) {
            if (!side->alive) {
                continue;
            }
            CHECK(side->node->directory().size() == survivors);
            CHECK(side->node->hasAuthority(side->avatar));
            const auto it = after.find(side->avatar.value);
            REQUIRE(it != after.end());
            CHECK(it->second.state == side->avatarState); // bit for bit what its owner simulates
            CHECK(it->second.authority == side->node->localNode());
        }
        // The dead host's avatar is still there, now simulated by the new host: the game decides its fate.
        const auto orphan = after.find(victim.avatar.value);
        REQUIRE(orphan != after.end());
        CHECK(orphan->second.authority == successor.node->localNode());
        if (crateHolder->alive) {
            const auto it = after.find(crate.value);
            REQUIRE(it != after.end());
            CHECK(it->second.authority == crateHolder->node->localNode());
            CHECK(it->second.state == crateHolder->crateState);
        }
    };

    killHostAndVerify(1);
    REQUIRE(host() != nullptr);

    // A newcomer joins the migrated session and receives the whole world.
    PeerSide &erin = addPeer("erin");
    REQUIRE(erin.node != nullptr);
    const BridgeStats hostBefore = host()->node->bridge().stats();
    const std::int64_t erinJoinAt = cytest::nowUs();
    REQUIRE(erin.node->join(host()->end.id, host()->end.address()).ok());
    if (!cytest::pumpUntil(15'000, step, [&] { return erin.node->ready() && erin.avatar.valid(); })) {
        const BridgeStats bs = erin.node->bridge().stats();
        std::printf("    erin: role %d, lost %d, avatar %d, awaiting %d, entities %zu, host clients %zu, host dir %zu, "
                    "msgs sent %llu recv %llu, violations %llu, timeouts %llu\n",
                    static_cast<int>(erin.node->role()), erin.sessionLost ? 1 : 0, erin.avatar.valid() ? 1 : 0,
                    erin.awaitingAvatar ? 1 : 0, erin.node->entityCount(), host()->node->server()->clientCount(),
                    host()->node->directory().size(), static_cast<unsigned long long>(bs.messagesSent),
                    static_cast<unsigned long long>(bs.messagesReceived),
                    static_cast<unsigned long long>(bs.protocolViolations), static_cast<unsigned long long>(bs.timeouts));
        const BridgeStats hostAfter = host()->node->bridge().stats();
        std::printf("    erin lost: %s after %.0f ms; host %s timeouts +%llu violations +%llu\n",
                    std::string(toString(erin.lostReason)).c_str(), static_cast<double>(erin.lostAtUs - erinJoinAt) / 1000.0,
                    host()->name.c_str(), static_cast<unsigned long long>(hostAfter.timeouts - hostBefore.timeouts),
                    static_cast<unsigned long long>(hostAfter.protocolViolations - hostBefore.protocolViolations));
        REQUIRE(false);
    }
    REQUIRE(cytest::pumpUntil(15'000, step, converged));
    erin.nodeBefore = erin.node->localNode();
    CHECK(erin.node->entityCount() == entityTotal + 1);
    CHECK(nodeIds.count(erin.nodeBefore) == 0); // a fresh id, not the dead host's
    CHECK(erin.node->epoch() == 1);

    // The second host dies in turn: the next earliest joiner takes over.
    killHostAndVerify(2);
    REQUIRE(host() != nullptr);
    CHECK(erin.alive && erin.migrations == 1 && erin.node->role() == PeerNode::Role::Peer);
    CHECK(host()->migrations == 2);
    CHECK(host()->node->entityCount() == entityTotal + 1);
    std::size_t alive = 0;
    for (const auto &side : peers) {
        alive += side->alive ? 1 : 0;
    }
    CHECK(alive == 3);

    for (auto &side : peers) {
        side->node.reset();
        side->end.shutdown();
    }
}

CY_NET_TEST(HostSession_SameGameCodeOnEveryTopology) {
    cytest::Network network(transport);
    const auto sim = cytest::makeSim(20.0, 5.0, 0.02);

    // Dedicated server + client.
    cytest::Endpoint serverEnd = network.make("server", sim);
    cytest::Endpoint clientEnd = network.make("client", sim);
    auto server = HostSession::startServer(serverEnd.backend, {}, serverEnd.listenSpec());
    REQUIRE(server.ok());
    auto client = HostSession::connectClient(clientEnd.backend, serverEnd.id, serverEnd.address());
    REQUIRE(client.ok());
    // P2P host + peer.
    cytest::Endpoint hostEnd = network.make("host", sim);
    cytest::Endpoint peerEnd = network.make("peer", sim);
    auto p2pHost = HostSession::hostPeerSession(hostEnd.backend, {}, hostEnd.listenSpec());
    REQUIRE(p2pHost.ok());
    auto p2pPeer = HostSession::joinPeerSession(peerEnd.backend, hostEnd.id, hostEnd.address(), {}, peerEnd.listenSpec());
    REQUIRE(p2pPeer.ok());

    HostSession &s = *server.value();
    HostSession &c = *client.value();
    HostSession &h = *p2pHost.value();
    HostSession &p = *p2pPeer.value();
    CHECK(s.topology() == Topology::DedicatedServer && c.topology() == Topology::Client);
    CHECK(h.topology() == Topology::PeerToPeer && p.topology() == Topology::PeerToPeer);
    CHECK(s.isSessionAuthority() && h.isSessionAuthority() && !c.isSessionAuthority() && !p.isSessionAuthority());

    // The same "game" function, given any authority session and any observer session.
    EntityData data;
    data.typeId = kTypeWorld;
    data.flags = EntityFlags::AlwaysRelevant;
    data.authority = s.localNode();
    data.state.position = {100.0, 300.0, 200.0};
    const NetEntityId serverEntity = s.server()->world().spawn(data).id;
    NetEntityId hostEntity{};
    h.peer()->callbacks.onSpawnResult = [&](std::uint32_t, NetEntityId id) { hostEntity = id; };
    (void)h.peer()->spawn(data);
    REQUIRE(hostEntity.valid());

    const auto play = [&](HostSession &authority, HostSession &observer, NetEntityId id, std::int64_t now) {
        EntityData current;
        if (authority.getEntity(id, current) && authority.hasAuthority(id)) {
            current.state.position.x += 100.0;
            CHECK(authority.setState(id, current.state).ok());
        }
        authority.tick(now);
        observer.tick(now);
    };
    int steps = 0;
    const auto step = [&](std::int64_t now) {
        if (steps < 30) {
            ++steps;
            play(s, c, serverEntity, now);
            play(h, p, hostEntity, now);
        } else {
            s.tick(now);
            c.tick(now);
            h.tick(now);
            p.tick(now);
        }
    };
    const auto sees = [&](HostSession &observer, NetEntityId id) {
        EntityData seen;
        return observer.ready() && observer.getEntity(id, seen) && seen.state.position.x == 3'100.0;
    };
    CHECK(cytest::pumpUntil(15'000, step, [&] { return steps == 30 && sees(c, serverEntity) && sees(p, hostEntity); }));
    CHECK(c.entityCount() == 1 && p.entityCount() == 1);
    CHECK(!c.hasAuthority(serverEntity) && !p.hasAuthority(hostEntity));
    CHECK(c.setState(serverEntity, {}).code() == ErrorCode::PermissionDenied);
    CHECK(p.setState(hostEntity, {}).code() == ErrorCode::PermissionDenied);
    CHECK(c.localNode() != kInvalidNode && p.localNode() != kInvalidNode);
    CHECK(c.sessionTick() > 0 && p.sessionTick() > 0);
    std::size_t visited = 0;
    p.forEachEntity([&](NetEntityId id, const EntityData &d) {
        ++visited;
        CHECK(id == hostEntity && d.typeId == kTypeWorld);
    });
    CHECK(visited == 1);

    server.value().reset();
    client.value().reset();
    p2pHost.value().reset();
    p2pPeer.value().reset();
    for (const auto *end : {&serverEnd, &clientEnd, &hostEnd, &peerEnd}) {
        end->shutdown();
    }
}

CY_TEST_MAIN()
