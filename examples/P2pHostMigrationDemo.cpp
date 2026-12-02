// Three peers in a listen-server session. The host is killed; the earliest remaining joiner takes
// over and the world goes on with every entity.
//
//   CyNodyrP2pHostMigrationDemo [--udp]

#include "ExampleCommon.h"

#include <vector>

using namespace cynodyr;

namespace {

struct Player {
    std::string name;
    example::Endpoint end;
    std::unique_ptr<PeerNode> node;
    NetEntityId avatar{};
    bool spawning{false};
    EntityState state{};
    bool alive{true};
};

} // namespace

int main(int argc, char **argv) {
    cynodyr::support::TraceSession trace;
    example::Network network(argc, argv);
    P2pConfig config;
    config.bridge.peerTimeoutUs = 400'000; // a silent host is declared lost after 0.4 s

    std::vector<std::unique_ptr<Player>> players;
    for (const char *name : {"alice", "bob", "carol"}) {
        auto player = std::make_unique<Player>();
        player->name = name;
        player->end = network.make(name, example::link(20.0, 3.0, 0.02));
        player->node = PeerNode::create(player->end.backend, config).value();
        (void)player->node->listen(player->end.listenSpec()); // every peer listens: any may host
        player->node->setAdvertisedAddress(player->end.address());
        Player *raw = player.get();
        raw->node->callbacks.onSpawnResult = [raw](std::uint32_t, NetEntityId id) { raw->avatar = id; };
        raw->node->callbacks.onHostMigrated = [raw](NodeId oldHost, NodeId newHost, bool localIsHost) {
            std::printf("%s: host %u is gone, host is now %u%s\n", raw->name.c_str(), oldHost, newHost,
                        localIsHost ? " (me)" : "");
        };
        players.push_back(std::move(player));
    }
    (void)players[0]->node->host();
    for (std::size_t i = 1; i < players.size(); ++i) {
        (void)players[i]->node->join(players[0]->end.id, players[0]->end.address());
    }
    for (int i = 0; i < 5; ++i) { // world objects, simulated by whoever hosts
        EntityData crate;
        crate.typeId = typeId("Crate");
        crate.state.position = {1'000.0 * i, 0.0, 0.0}; // centimetres: 10 m apart
        (void)players[0]->node->spawn(crate);
    }

    const auto step = [&](TimeUs now) {
        for (auto &player : players) {
            if (!player->alive) {
                continue;
            }
            PeerNode &node = *player->node;
            if (node.ready() && !player->spawning) {
                player->spawning = true;
                EntityData avatar;
                avatar.typeId = typeId("Avatar");
                (void)node.spawn(avatar); // owned and simulated by this peer
            }
            if (player->avatar.valid() && node.hasAuthority(player->avatar)) {
                player->state.position.x += 10.0; // 10 cm forward per step
                (void)node.setState(player->avatar, player->state);
            }
            if (node.isHost()) {
                std::vector<std::pair<NetEntityId, EntityState>> moved;
                node.forEachEntity([&](NetEntityId id, const EntityData &data) {
                    if (data.typeId == typeId("Crate")) {
                        EntityState state = data.state;
                        state.position.z += 1.0; // rises 1 cm per step (Z up)
                        moved.emplace_back(id, state);
                    }
                });
                for (const auto &[id, state] : moved) {
                    (void)node.setState(id, state);
                }
            }
            node.tick(now);
        }
    };
    const auto everyoneSees = [&](std::size_t count) {
        for (const auto &player : players) {
            if (player->alive && (!player->node->ready() || player->node->entityCount() != count)) {
                return false;
            }
        }
        return true;
    };

    if (!example::runUntil(15'000, step, [&] { return everyoneSees(8); })) {
        std::printf("the session did not form\n");
        return 1;
    }
    example::runFor(1000, step);
    std::printf("session formed: 3 peers, %zu entities, host is %s\n", players[0]->node->entityCount(),
                players[0]->name.c_str());

    std::printf("\n*** killing the host ***\n");
    players[0]->alive = false;
    players[0]->end.shutdown();
    const TimeUs killedAt = monotonicNowUs();
    const bool recovered = example::runUntil(10'000, step, [&] {
        bool hosted = false;
        for (const auto &player : players) {
            if (player->alive) {
                hosted = hosted || player->node->isHost();
                if (!player->node->ready() || player->node->epoch() != 1) {
                    return false;
                }
            }
        }
        return hosted;
    });
    std::printf("recovered in %.0f ms\n", static_cast<double>(monotonicNowUs() - killedAt) / 1000.0);
    example::runFor(1500, step);
    for (const auto &player : players) {
        if (player->alive) {
            std::printf("%s: %s, sees %zu entities, still drives its avatar: %s\n", player->name.c_str(),
                        player->node->isHost() ? "host" : "peer", player->node->entityCount(),
                        player->node->hasAuthority(player->avatar) ? "yes" : "no");
        }
    }
    const bool ok = recovered && everyoneSees(8);
    for (auto &player : players) {
        player->node.reset();
        player->end.shutdown();
    }
    return ok ? 0 : 1;
}
