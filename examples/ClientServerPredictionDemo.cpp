// An authoritative server and one client on a 100 ms, 5 % loss link.
// The client predicts its own avatar; the server knocks it back twice; the client reconciles.
//
//   CyNodyrClientServerPredictionDemo [--udp]

#include "ExampleCommon.h"

#include <cstring>
#include <optional>

using namespace cynodyr;

namespace {

/// The character controller both sides run: the client to predict, the server as the authority.
struct Mover final : ISimulationAdapter {
    cyskalyr::DVec3 position{};
    cyskalyr::DVec3 velocity{};
    void applyInput(std::span<const std::uint8_t> input, double dt) override {
        const double stick = input.empty() ? 0.0 : static_cast<double>(static_cast<std::int8_t>(input[0]));
        velocity.x = velocity.x * 0.9 + stick * 5.0; // cm/s per stick step
        position += velocity * dt;
    }
    void saveState(std::vector<std::uint8_t> &out) const override {
        const double values[4] = {position.x, position.z, velocity.x, velocity.z}; // forward and up
        out.resize(sizeof values);
        std::memcpy(out.data(), values, sizeof values);
    }
    void restoreState(std::span<const std::uint8_t> state) override {
        double values[4] = {};
        if (state.size() == sizeof values) {
            std::memcpy(values, state.data(), sizeof values);
        }
        position = {values[0], 0.0, values[1]};
        velocity = {values[2], 0.0, values[3]};
    }
    [[nodiscard]] std::vector<std::uint8_t> saved() const {
        std::vector<std::uint8_t> out;
        saveState(out);
        return out;
    }
};

} // namespace

int main(int argc, char **argv) {
    cynodyr::support::TraceSession trace;
    example::Network network(argc, argv);
    const auto wan = example::link(50.0, 5.0, 0.05);
    example::Endpoint serverEnd = network.make("server", wan);
    example::Endpoint clientEnd = network.make("client", wan);

    auto server = GameServer::create(serverEnd.backend).value();
    (void)server->listen(serverEnd.listenSpec());
    Mover authority;
    NetEntityId avatar{};
    server->core().callbacks.onClientJoined = [&](const PeerId &peer, NodeId node) {
        EntityData data;
        data.owner = node;
        data.authority = server->core().config().nodeId;
        data.state.payload = authority.saved();
        avatar = server->world().spawn(data).id;
        server->core().setViewEntity(peer, avatar);
        std::printf("server: client joined as node %u, avatar spawned\n", node);
    };
    server->core().callbacks.onInput = [&](const PeerId &, NodeId, Tick tick, std::span<const std::uint8_t> input) {
        authority.applyInput(input, 1.0 / 60.0);
        server->world().mutate(avatar, [&](EntityData &d) {
            d.state.position = authority.position;
            d.state.payload = authority.saved();
            d.lastInputTick = tick; // what the client reconciles against
        });
    };

    auto client = GameClient::create(clientEnd.backend).value();
    Mover predicted;
    std::optional<PredictionBuffer> prediction;
    const auto onAvatar = [&](const Replica &replica) {
        if (replica.data.owner != client->core().localNode()) {
            return;
        }
        if (!prediction) {
            predicted.restoreState(replica.data.state.payload);
            prediction.emplace(predicted);
            return;
        }
        const ReconcileResult result = prediction->reconcile(replica.data.lastInputTick, replica.data.state.payload);
        if (result.corrected) {
            std::printf("client: misprediction at input %u, rolled back and replayed %zu inputs\n",
                        replica.data.lastInputTick, result.replayed);
        }
    };
    client->core().callbacks.onSpawn = onAvatar;
    client->core().callbacks.onUpdate = onAvatar;
    (void)client->connect(serverEnd.id, serverEnd.address());

    Tick inputTick = 0;
    int knockbacks = 0;
    bool playing = true;
    const auto step = [&](TimeUs now) {
        if (prediction && playing) {
            const std::uint8_t input[] = {static_cast<std::uint8_t>(inputTick % 120 < 60 ? 40 : -40)};
            if (prediction->predict(++inputTick, input)) {
                client->core().pushInput(inputTick, input); // sent redundantly until acknowledged
            }
        }
        server->tick(now, [&](Tick) {
            if (avatar.valid() && knockbacks < 2 && inputTick == static_cast<Tick>(90 + 90 * knockbacks)) {
                ++knockbacks;
                authority.velocity.x -= 600.0; // 6 m/s: something the client could not predict
                authority.position.z += 100.0;  // 1 m up
                server->world().mutate(avatar, [&](EntityData &d) { d.state.payload = authority.saved(); });
                std::printf("server: knock-back #%d\n", knockbacks);
            }
        });
        client->tick(now);
    };
    example::runUntil(15'000, step, [&] { return inputTick >= 300; });
    playing = false;
    example::runUntil(5000, step, [&] { return prediction && prediction->pending() == 0; });

    const PredictionStats stats = prediction ? prediction->stats() : PredictionStats{};
    std::printf("\n%u inputs, %llu corrections for %d knock-backs; ping %.0f ms\n", inputTick,
                static_cast<unsigned long long>(stats.corrections), knockbacks, client->core().clock().rttMs());
    std::printf("server x = %.6f cm   client x = %.6f cm   %s\n", authority.position.x, predicted.position.x,
                authority.saved() == predicted.saved() ? "identical" : "DIFFERENT");
    const bool ok = authority.saved() == predicted.saved() && stats.corrections == 2;
    client.reset();
    server.reset();
    clientEnd.shutdown();
    serverEnd.shutdown();
    return ok ? 0 : 1;
}
