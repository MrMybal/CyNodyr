// Milestone 2: client-side prediction, reconciliation/rollback, LWC interpolation and server rewind.
//
// The networked scenario runs on CyTransport::Loopback and CyTransport::Udp under 150 ms of ping,
// 10 % of loss and jitter: the server forces divergences the client cannot predict, and every
// hitscan shot is evaluated by server rewind against the target exactly as the client saw it.

#include "TestHarness.h"
#include "TestNet.h"

#include <cynodyr/core/Hash.h>
#include <cynodyr/realtime/InterpolationBuffer.h>
#include <cynodyr/realtime/PredictionBuffer.h>
#include <cynodyr/realtime/RewindHistory.h>
#include <cynodyr/topology/ClientServer.h>

#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <set>

using namespace cynodyr;
using cytest::Transport;

namespace {

/// A small deterministic character controller: damped velocity driven by a 2-axis input.
/// The same code runs on the client (prediction) and on the server (authority).
struct MoverSim final : ISimulationAdapter {
    Vec3d position{};
    Vec3d velocity{};

    void applyInput(std::span<const std::uint8_t> input, double dt) override {
        const double ax = input.size() > 0 ? static_cast<double>(static_cast<std::int8_t>(input[0])) : 0.0;
        const double az = input.size() > 1 ? static_cast<double>(static_cast<std::int8_t>(input[1])) : 0.0;
        velocity.x = velocity.x * 0.90 + ax * 0.03; // about 12 m/s at full stick
        velocity.z = velocity.z * 0.90 + az * 0.03;
        velocity.y = velocity.y * 0.90;
        position += velocity * dt;
    }
    void saveState(std::vector<std::uint8_t> &out) const override {
        out.resize(6 * sizeof(double));
        const double values[6] = {position.x, position.y, position.z, velocity.x, velocity.y, velocity.z};
        std::memcpy(out.data(), values, sizeof values);
    }
    void restoreState(std::span<const std::uint8_t> state) override {
        double values[6] = {};
        if (state.size() == sizeof values) {
            std::memcpy(values, state.data(), sizeof values);
        }
        position = {values[0], values[1], values[2]};
        velocity = {values[3], values[4], values[5]};
    }
    [[nodiscard]] std::vector<std::uint8_t> saved() const {
        std::vector<std::uint8_t> out;
        saveState(out);
        return out;
    }
};

std::vector<std::uint8_t> inputFor(Tick tick) {
    // A wandering but fully reproducible stick.
    const auto ax = static_cast<std::int8_t>(std::lround(40.0 * std::sin(tick * 0.05)));
    const auto az = static_cast<std::int8_t>(std::lround(30.0 * std::cos(tick * 0.031)));
    return {static_cast<std::uint8_t>(ax), static_cast<std::uint8_t>(az)};
}

} // namespace

// ---------------------------------------------------------------------------------------------------
// Unit contracts
// ---------------------------------------------------------------------------------------------------

CY_TEST(Prediction_AgreesThenCorrectsExactlyOnce) {
    MoverSim client;
    MoverSim server;
    client.position = server.position = {1.0e7, 0.0, -1.0e7};
    PredictionBuffer prediction(client);
    const double dt = 1.0 / 60.0;

    // The client runs 20 inputs ahead of the server.
    for (Tick tick = 1; tick <= 20; ++tick) {
        CHECK(prediction.predict(tick, inputFor(tick)).ok());
    }
    CHECK(prediction.predict(20, inputFor(20)).code() == ErrorCode::InvalidArgument);
    CHECK(prediction.pending() == 20);

    // The server confirms inputs 1..10 as predicted: no correction, ever.
    for (Tick tick = 1; tick <= 10; ++tick) {
        server.applyInput(inputFor(tick), dt);
        const ReconcileResult r = prediction.reconcile(tick, server.saved());
        CHECK(!r.corrected && !r.stale);
    }
    CHECK(prediction.pending() == 10);
    CHECK(prediction.stats().corrections == 0);
    CHECK(prediction.reconcile(5, server.saved()).stale); // an old state is ignored

    // The server knocks the entity back between inputs 10 and 11: the client could not know.
    server.velocity.x += 9.0;
    server.position.y += 2.0;
    const ReconcileResult knock = prediction.reconcile(10, server.saved()); // same input tick, new state
    CHECK(knock.corrected);
    CHECK(knock.replayed == 10);

    // After that single correction the client is exactly where the server will be.
    for (Tick tick = 11; tick <= 20; ++tick) {
        server.applyInput(inputFor(tick), dt);
        CHECK(!prediction.reconcile(tick, server.saved()).corrected);
    }
    CHECK(prediction.stats().corrections == 1);
    CHECK(prediction.pending() == 0);
    CHECK(client.saved() == server.saved());
    CHECK(client.position.y == 2.0);

    // An input the server never received (lost beyond redundancy): corrected when the next arrives.
    for (Tick tick = 21; tick <= 25; ++tick) {
        CHECK(prediction.predict(tick, inputFor(tick)).ok());
    }
    for (Tick tick = 21; tick <= 25; ++tick) {
        if (tick == 23) {
            continue;
        }
        server.applyInput(inputFor(tick), dt);
        const ReconcileResult r = prediction.reconcile(tick, server.saved());
        CHECK(r.corrected == (tick == 24));
    }
    CHECK(client.saved() == server.saved());
    CHECK(prediction.stats().corrections == 2);

    // A server that stops answering fills the buffer; prediction then pauses instead of growing.
    PredictionConfig small;
    small.capacity = 8;
    MoverSim other;
    PredictionBuffer bounded(other, small);
    for (Tick tick = 1; tick <= 8; ++tick) {
        CHECK(bounded.predict(tick, inputFor(tick)).ok());
    }
    CHECK(bounded.predict(9, inputFor(9)).code() == ErrorCode::BufferFull);
    std::size_t visited = 0;
    bounded.forEachPending([&](Tick tick, std::span<const std::uint8_t> input) {
        ++visited;
        CHECK(tick == visited && input.size() == 2);
    });
    CHECK(visited == 8);
}

CY_TEST(Interpolation_IsExactInLargeWorldCoordinates) {
    InterpolationBuffer buffer;
    const WorldPos base{1.0e7, 250.0, -1.0e7};
    const Vec3f velocity{6.0f, 0.0f, -3.0f}; // metres per second; one time unit is a 60 Hz tick
    const auto at = [&](double tick) {
        return base + Vec3d{6.0, 0.0, -3.0} * (tick / 60.0);
    };
    // Snapshots arrive irregularly and out of order.
    for (const double tick : {100.0, 103.0, 101.0, 110.0, 107.0}) {
        buffer.push({tick, at(tick), Quat{}, velocity});
    }
    CHECK(buffer.size() == 5);
    CHECK(buffer.oldestTime() == 100.0 && buffer.newestTime() == 110.0);

    for (const double tick : {100.0, 100.5, 102.25, 105.0, 108.999, 110.0}) {
        const InterpolatedTransform s = buffer.sample(tick);
        CHECK(s.valid && !s.extrapolated && !s.clamped);
        CHECK_MSG(distance(s.position, at(tick)) < 1e-8, std::to_string(distance(s.position, at(tick))));
    }
    // A float could not even represent these positions: its step at 10^7 is one metre.
    CHECK(static_cast<double>(static_cast<float>(at(102.25).x)) != at(102.25).x);

    // Late snapshot: extrapolated along the velocity, but only for maxExtrapolation (6 ticks).
    const InterpolatedTransform ahead = buffer.sample(113.0);
    CHECK(ahead.valid && ahead.extrapolated && !ahead.clamped);
    CHECK(distance(ahead.position, at(113.0)) < 1e-6);
    const InterpolatedTransform tooFar = buffer.sample(200.0);
    CHECK(tooFar.extrapolated && tooFar.clamped);
    CHECK(distance(tooFar.position, at(116.0)) < 1e-6);
    const InterpolatedTransform early = buffer.sample(50.0);
    CHECK(early.valid && early.clamped && early.position == at(100.0));
    CHECK(!InterpolationBuffer{}.sample(1.0).valid);

    // Rotations follow the shortest arc and stay normalised.
    InterpolationBuffer spin;
    const float h = std::sqrt(0.5f);
    spin.push({0.0, {}, Quat{0, 0, 0, 1}, {}});
    spin.push({10.0, {}, Quat{0, -h, 0, -h}, {}}); // 90 degrees about Y, written with the opposite sign
    const Quat mid = spin.sample(5.0).rotation;
    CHECK(std::abs(mid.x * mid.x + mid.y * mid.y + mid.z * mid.z + mid.w * mid.w - 1.0f) < 1e-5f);
    CHECK(std::abs(std::abs(mid.y) - std::sin(3.14159265f / 8.0f)) < 1e-3f); // 45 degrees
    CHECK(InterpolationBuffer::recommendedDelay(1.0, 1.5) == 3.5);
}

CY_TEST(Rewind_RaycastsThePastAndBoundsTheRewind) {
    RewindConfig config;
    config.maxRewind = 30.0;
    RewindHistory history(config);
    const NetEntityId runner = NetEntityId::make(1, 1);
    const NetEntityId wall = NetEntityId::make(1, 2);
    const NetEntityId shooter = NetEntityId::make(1, 3);
    const WorldPos origin{1.0e7, 0.0, 1.0e7};
    for (int tick = 0; tick <= 100; ++tick) {
        history.record(tick, runner, origin + Vec3d{0.2 * tick, 0.0, 50.0}, 0.5); // crosses the line of fire
        history.record(tick, wall, origin + Vec3d{9.6, 0.0, 80.0}, 2.0);          // static, behind, on the same line
        history.record(tick, shooter, origin, 0.5);
    }
    CHECK(history.entityCount() == 3);

    // At tick 30 the runner was at x = +6: a shot along that line hits it, and it shields the wall.
    const Vec3d aim{6.0, 0.0, 50.0};
    const auto past = history.raycast(origin, aim, 500.0, 30.0, shooter);
    REQUIRE(past.has_value());
    CHECK(past->entity == runner);
    CHECK(distance(past->entityPosition, origin + Vec3d{6.0, 0.0, 50.0}) < 1e-9);
    CHECK(std::abs(past->distance - (length(aim) - 0.5)) < 1e-6);
    // Now (tick 100) the runner is 14 m further: the same shot passes behind it and hits the wall.
    const auto present = history.raycast(origin, aim, 500.0, 100.0, shooter);
    REQUIRE(present.has_value());
    CHECK(present->entity == wall);
    // Between two recorded ticks the position is interpolated.
    const auto between = history.positionAt(runner, 30.5);
    REQUIRE(between.has_value());
    CHECK(std::abs(between->x - (origin.x + 6.1)) < 1e-8);

    CHECK(!history.raycast(origin, {0.0, 0.0, -1.0}, 500.0, 30.0, shooter).has_value()); // nothing behind
    CHECK(!history.raycast(origin, aim, 10.0, 30.0, shooter).has_value());                // out of range
    CHECK(!history.raycast(origin, {0.0, 0.0, 0.0}, 500.0, 30.0, shooter).has_value());   // no direction
    CHECK(history.raycast(origin, aim, 500.0, 30.0).value().entity == shooter);           // not ignored: self hit

    // Anti-cheat: a client may not claim a world older than maxRewind, nor one from the future.
    CHECK(history.clampTime(10.0, 100.0) == 70.0);
    CHECK(history.clampTime(95.0, 100.0) == 95.0);
    CHECK(history.clampTime(500.0, 100.0) == 100.0);
    history.prune(100.0);
    CHECK(distance(*history.positionAt(runner, 70.0), origin + Vec3d{14.0, 0.0, 50.0}) < 1e-9); // still reachable
    CHECK(distance(*history.positionAt(runner, 0.0), origin + Vec3d{14.0, 0.0, 50.0}) < 1e-9);  // older: clamped
    history.forget(runner);
    CHECK(!history.positionAt(runner, 80.0).has_value());
}

// ---------------------------------------------------------------------------------------------------
// Networked scenario
// ---------------------------------------------------------------------------------------------------

namespace {

constexpr RpcId kRpcFire = rpcId("Weapon.Fire");
constexpr TypeId kTypeAvatar = typeId("Avatar");
constexpr TypeId kTypeTarget = typeId("Target");
constexpr double kInterpolationDelayTicks = 12.0; // 200 ms
constexpr int kShotCount = 6;

struct ShotSeen { // what the client saw when it fired
    WorldPos targetPosition;
    double renderTick;
};
struct ShotJudged { // what the server concluded
    WorldPos rewoundTarget;
    bool hitWithRewind;
    bool hitWithoutRewind;
    double rewindTicks;
};

} // namespace

CY_NET_TEST(Prediction_ReconcilesForcedDivergence_And_RewindHitsWhatTheClientSaw) {
    const auto sim = cytest::makeSim(75.0, 10.0, 0.10); // 150 ms ping, 10 % loss
    cytest::Network network(transport);
    cytest::Endpoint serverEnd = network.make("server", sim);
    cytest::Endpoint clientEnd = network.make("client", sim);
    REQUIRE(serverEnd.backend != nullptr && clientEnd.backend != nullptr);

    ServerConfig config;
    config.tickRate = 60;
    auto serverResult = GameServer::create(serverEnd.backend, config);
    REQUIRE(serverResult.ok());
    GameServer &server = *serverResult.value();
    EntityWorld &world = server.world();
    REQUIRE(server.listen(serverEnd.listenSpec()).ok());

    const WorldPos arena{1.0e7, 0.0, 1.0e7};
    const double dt = 1.0 / 60.0;

    // --- Server side: the authoritative mover, the moving target, the rewind history ------------------
    MoverSim serverSim;
    serverSim.position = arena;
    NetEntityId avatar{};
    Tick serverInputsApplied = 0;
    server.core().callbacks.onClientJoined = [&](const PeerId &peer, NodeId node) {
        EntityData data;
        data.typeId = kTypeAvatar;
        data.owner = node;
        data.authority = config.nodeId;
        data.state.position = serverSim.position;
        data.state.payload = serverSim.saved();
        avatar = world.spawn(data).id;
        server.core().setViewEntity(peer, avatar);
    };
    server.core().callbacks.onInput = [&](const PeerId &, NodeId, Tick inputTick, std::span<const std::uint8_t> input) {
        serverSim.applyInput(input, dt);
        ++serverInputsApplied;
        world.mutate(avatar, [&](EntityData &d) {
            d.state.position = serverSim.position;
            d.state.payload = serverSim.saved();
            d.lastInputTick = inputTick; // the reconciliation anchor travels with the state
        });
    };

    EntityData targetData;
    targetData.typeId = kTypeTarget;
    targetData.authority = config.nodeId;
    const WorldPos targetBase = arena + Vec3d{-30.0, 0.0, 40.0};
    const Vec3d targetVelocity{12.0, 0.0, 0.0}; // 12 m/s across the line of fire
    targetData.state.position = targetBase;
    targetData.state.velocity = {12.0f, 0.0f, 0.0f};
    const NetEntityId target = world.spawn(targetData).id;
    Tick targetStartTick = 0;

    RewindHistory history; // 30 ticks = 500 ms
    std::map<std::uint32_t, ShotJudged> judged;
    REQUIRE(server.rpc().bind(RpcKind::Server, kRpcFire, [&](const RpcContext &, ByteReader &args) {
        const std::uint32_t shot = args.u32();
        const WorldPos origin = args.vec3d();
        const Vec3d direction = args.vec3d();
        const double renderTick = args.f64();
        if (!args.ok() || !std::isfinite(renderTick)) {
            return Status{ErrorCode::Malformed};
        }
        if (judged.count(shot) != 0) {
            return Status{}; // a redundant copy of a shot already judged
        }
        const double nowTick = static_cast<double>(server.core().tick() - 1); // newest recorded tick
        const double evaluatedAt = history.clampTime(renderTick, nowTick);
        const auto rewound = history.raycast(origin, direction, 2000.0, evaluatedAt, avatar);
        const auto present = history.raycast(origin, direction, 2000.0, nowTick, avatar);
        ShotJudged result{};
        result.rewoundTarget = history.positionAt(target, evaluatedAt).value_or(WorldPos{});
        result.hitWithRewind = rewound.has_value() && rewound->entity == target;
        result.hitWithoutRewind = present.has_value() && present->entity == target;
        result.rewindTicks = nowTick - evaluatedAt;
        judged[shot] = result;
        return Status{};
    }).ok());

    int impulsesRequested = 0;
    int impulsesApplied = 0;
    const auto simulate = [&](Tick tick) {
        if (targetStartTick == 0) {
            targetStartTick = tick;
        }
        const double elapsed = static_cast<double>(tick - targetStartTick) * dt;
        world.mutate(target, [&](EntityData &d) { d.state.position = targetBase + targetVelocity * elapsed; });
        if (avatar.valid() && impulsesApplied < impulsesRequested) {
            // Forced divergence: a knock-back the client has no way to predict.
            ++impulsesApplied;
            serverSim.velocity.x += 9.0;
            serverSim.velocity.z -= 4.0;
            serverSim.position.y += 1.25;
            world.mutate(avatar, [&](EntityData &d) {
                d.state.position = serverSim.position;
                d.state.payload = serverSim.saved();
            });
        }
        history.record(static_cast<double>(tick), target, world.find(target)->data.state.position, 0.5);
        if (const NetEntity *self = world.find(avatar)) {
            history.record(static_cast<double>(tick), avatar, self->data.state.position, 0.5);
        }
        history.prune(static_cast<double>(tick));
    };

    // --- Client side ---------------------------------------------------------------------------------
    auto clientResult = GameClient::create(clientEnd.backend);
    REQUIRE(clientResult.ok());
    GameClient &client = *clientResult.value();
    ClientCore &core = client.core();
    MoverSim clientSim;
    std::optional<PredictionBuffer> prediction;
    InterpolationBuffer targetView;
    NetEntityId myAvatar{};
    double worstCorrection = 0.0;
    const auto onReplica = [&](const Replica &replica) {
        if (replica.data.typeId == kTypeTarget) {
            targetView.push({static_cast<double>(replica.serverTick), replica.data.state.position,
                             replica.data.state.rotation, replica.data.state.velocity});
            return;
        }
        if (replica.data.owner != core.localNode()) {
            return;
        }
        if (!prediction) {
            myAvatar = replica.id;
            clientSim.restoreState(replica.data.state.payload);
            prediction.emplace(clientSim);
            prediction->reset(replica.data.lastInputTick);
            return;
        }
        const WorldPos before = clientSim.position;
        const ReconcileResult r = prediction->reconcile(replica.data.lastInputTick, replica.data.state.payload);
        if (r.corrected) {
            worstCorrection = std::max(worstCorrection, distance(before, clientSim.position));
        }
    };
    core.callbacks.onSpawn = onReplica;
    core.callbacks.onUpdate = onReplica;
    REQUIRE(client.connect(serverEnd.id, serverEnd.address()).ok());

    // The server runs a fixed 60 Hz timestep and catches up after a stall, like a real server loop.
    // Its clock is its tick count (ServerCore::serverTimeUs): a server that dropped the ticks a
    // loaded machine misses would fall behind real time, and the client, which estimates the
    // server tick from real time, would aim at snapshots that do not exist yet (shots skipped) and
    // the rewind would be underestimated.
    constexpr std::int64_t kServerTickUs = 1'000'000 / 60;
    constexpr int kMaxCatchUpTicks = 30;
    std::int64_t serverStartUs = 0;
    std::int64_t serverTicksRun = 0;
    const auto tickServer = [&](std::int64_t now) {
        if (serverTicksRun == 0) {
            serverStartUs = now;
        }
        const std::int64_t due = (now - serverStartUs) / kServerTickUs + 1;
        for (int burst = 0; serverTicksRun < due && burst < kMaxCatchUpTicks; ++burst) {
            server.tick(now, simulate);
            ++serverTicksRun;
        }
    };

    Tick inputTick = 0;
    bool sendInputs = false;
    std::map<std::uint32_t, ShotSeen> seen;
    std::int64_t nextShotAtUs = 0;
    int extrapolatedSkips = 0;
    const auto step = [&](std::int64_t now) {
        if (sendInputs && prediction) {
            ++inputTick;
            const auto input = inputFor(inputTick);
            if (prediction->predict(inputTick, input).ok()) {
                core.pushInput(inputTick, input);
            }
            // Fire at the target as displayed: interpolated, 200 ms in the past.
            if (static_cast<int>(seen.size()) < kShotCount && now >= nextShotAtUs && core.clock().converged()) {
                const double renderTick = core.serverTickNow(now) - kInterpolationDelayTicks;
                const InterpolatedTransform view = targetView.sample(renderTick);
                if (view.valid && !view.extrapolated && !view.clamped) {
                    const auto shot = static_cast<std::uint32_t>(seen.size() + 1);
                    seen[shot] = {view.position, renderTick};
                    ByteWriter args;
                    args.u32(shot);
                    args.vec3d(clientSim.position);
                    args.vec3d(view.position - clientSim.position);
                    args.f64(renderTick);
                    for (int copy = 0; copy < 5; ++copy) { // unreliable and redundant, like inputs
                        (void)core.sendServerRpc(kRpcFire, myAvatar, args.view(), false);
                    }
                    nextShotAtUs = now + 500'000;
                } else {
                    ++extrapolatedSkips;
                }
            }
        }
        tickServer(now);
        client.tick(now);
    };

    REQUIRE(cytest::pumpUntil(15'000, step, [&] { return prediction.has_value() && core.clock().converged(); }));
    CHECK(clientSim.position == arena);

    // --- Five seconds of play with three forced divergences -----------------------------------------
    sendInputs = true;
    nextShotAtUs = cytest::nowUs() + 400'000;
    for (int phase = 0; phase < 3; ++phase) {
        cytest::pumpFor(1300, step);
        ++impulsesRequested;
    }
    cytest::pumpFor(1300, step);
    // A shot is fired only from an interpolated view (never extrapolated): when a late snapshot
    // made the client skip aim frames, play on until every shot has been fired.
    CHECK(cytest::pumpUntil(10'000, step, [&] { return static_cast<int>(seen.size()) == kShotCount; }));
    sendInputs = false;

    // Drain: every input reaches the server, every state comes back.
    const bool drained = cytest::pumpUntil(10'000, step, [&] {
        const Replica *replica = core.find(myAvatar);
        return serverInputsApplied == inputTick && prediction->pending() == 0 && replica != nullptr &&
               replica->data.state.payload == serverSim.saved();
    });
    CHECK(drained);
    cytest::pumpFor(300, step);

    const PredictionStats &stats = prediction->stats();
    std::printf("    %u inputs, %llu reconciliations, %llu corrections (%llu inputs replayed), worst snap %.2f m\n",
                inputTick, static_cast<unsigned long long>(stats.reconciled),
                static_cast<unsigned long long>(stats.corrections),
                static_cast<unsigned long long>(stats.replayedInputs), worstCorrection);
    CHECK(inputTick > 200);
    CHECK(serverInputsApplied == inputTick); // redundancy: no input was lost despite 10 % packet loss
    CHECK(impulsesApplied == 3);
    // Exact reconciliation without oscillation: one correction per divergence, and never another.
    CHECK_MSG(stats.corrections == 3, std::to_string(stats.corrections));
    CHECK(stats.replayedInputs >= 3 * 5); // each rollback replayed the inputs in flight (150 ms and more)
    CHECK(worstCorrection > 0.1);
    CHECK(stats.refused == 0);
    // The predicted state is bit for bit the authoritative one.
    CHECK(clientSim.saved() == serverSim.saved());
    const Replica *mine = core.find(myAvatar);
    REQUIRE(mine != nullptr);
    CHECK(mine->data.state.payload == serverSim.saved());
    CHECK(clientSim.position.y == 3.75);
    CHECK(std::abs(clientSim.position.x) > 9.9e6); // all of it ten thousand kilometres from the origin

    // --- Lag compensation --------------------------------------------------------------------------
    CHECK(static_cast<int>(seen.size()) == kShotCount);
    CHECK_MSG(static_cast<int>(judged.size()) >= kShotCount - 1, std::to_string(judged.size()));
    double worstMiss = 0.0;
    double minRewind = 1e9;
    double maxRewind = 0.0;
    for (const auto &[shot, verdict] : judged) {
        REQUIRE(seen.count(shot) == 1);
        const double miss = distance(verdict.rewoundTarget, seen.at(shot).targetPosition);
        worstMiss = std::max(worstMiss, miss);
        minRewind = std::min(minRewind, verdict.rewindTicks);
        maxRewind = std::max(maxRewind, verdict.rewindTicks);
        // The server rewound the target to exactly where the client saw it, and the shot hits...
        CHECK_MSG(miss < 1e-6, std::to_string(miss));
        CHECK(verdict.hitWithRewind);
        // ...whereas judged against the present, the target has moved metres away: a miss.
        CHECK(!verdict.hitWithoutRewind);
    }
    std::printf("    %zu shots judged: rewind %.1f..%.1f ticks, target rewound within %.2e m of what the client saw "
                "(%d aim frames skipped)\n",
                judged.size(), minRewind, maxRewind, worstMiss, extrapolatedSkips);
    CHECK(minRewind > 12.0 && maxRewind < 30.0); // interpolation delay + latency, inside the 500 ms window

    clientResult.value().reset();
    serverResult.value().reset();
    clientEnd.shutdown();
    serverEnd.shutdown();
}

CY_TEST_MAIN()
