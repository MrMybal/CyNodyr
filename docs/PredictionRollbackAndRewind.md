# Prediction, rollback, interpolation and server rewind

This document covers the real-time toolkit of `include/cynodyr/realtime/` and the pieces of
`ClientCore` and `core/ClockSync.h` it relies on: client-side prediction with exact reconciliation
(`ISimulationAdapter`, `PredictionBuffer`), redundant input delivery (`ClientCore::pushInput`),
smooth display of remote entities (`InterpolationBuffer`), lag compensation (`RewindHistory`) and
clock estimation (`ClockSync`). These classes are independent value-like tools: the cores do not
call them, the game wires them to the callbacks of `ClientCore` and `ServerCore`. The end of the
document shows that wiring, following `tests/PredictionRollbackRewindRegression.cpp`. Related:
[Architecture.md](Architecture.md), [WireProtocolOnCyTransport.md](WireProtocolOnCyTransport.md).

## Overview

| Problem | Tool | Runs on |
|---------|------|---------|
| The player's own entity must react at once, not after a round trip | `PredictionBuffer` + `ISimulationAdapter` | client |
| Inputs must survive packet loss without a reliable stream | `ClientCore::pushInput` (redundancy) | client → server |
| Remote entities arrive irregularly | `InterpolationBuffer` | client |
| The client aims at the past; the server must judge the shot there | `RewindHistory` | server |
| Client and server need a common time base | `ClockSync`, `ClientCore::serverTickNow` | client |

## ISimulationAdapter

CyNodyr never simulates. `ISimulationAdapter` (`realtime/SimulationAdapter.h`) is the seam through
which `PredictionBuffer` drives the game's own simulation of one predicted entity:

```cpp
class ISimulationAdapter {
public:
    virtual void applyInput(std::span<const std::uint8_t> input, double dtSeconds) = 0;
    virtual void saveState(std::vector<std::uint8_t> &out) const = 0;
    virtual void restoreState(std::span<const std::uint8_t> state) = 0;
    [[nodiscard]] virtual bool statesMatch(std::span<const std::uint8_t> predicted,
                                           std::span<const std::uint8_t> authoritative) const;
};
```

- `applyInput` advances the state by one input. It must be deterministic: the same state and input
  give the same result on the client and on the server.
- `saveState` / `restoreState` serialise the state in the format the server replicates for the
  entity (typically `EntityState::payload`), so that the two can be compared.
- `statesMatch` defaults to byte equality, which a deterministic simulation achieves. A simulation
  that is not bit-exact across machines overrides it with a tolerance.

## PredictionBuffer

```cpp
PredictionBuffer prediction(adapter);            // the adapter already holds the initial state
Status s = prediction.predict(tick, input);      // apply now, remember the input and the result
ReconcileResult r = prediction.reconcile(ackedTick, authoritativeState);
```

`predict(tick, input)` applies the input to the adapter immediately and stores the input together
with the state it produced. Ticks must strictly increase (`InvalidArgument` otherwise). When
`PredictionConfig::capacity` (default 256) unacknowledged inputs are stored, `predict` returns
`BufferFull` and applies nothing: prediction pauses instead of growing while the server is silent.

`reconcile(ackedTick, state)` confronts the prediction with an authoritative state that the server
reached *after applying the input of `ackedTick`*:

1. A state older than the current anchor is ignored (`ReconcileResult::stale`).
2. Entries up to `ackedTick` are dropped; the state predicted after the newest of them becomes the
   anchor state.
3. If `statesMatch(anchor, authoritative)`, nothing else happens.
4. Otherwise (`ReconcileResult::corrected`): the adapter is restored to the authoritative state and
   every remaining input is applied again, refreshing the stored result of each
   (`ReconcileResult::replayed` inputs).

### The anchor travels with the state

The tick passed to `reconcile` must be the last input that was applied *to that very state*.
CyNodyr carries it inside the entity: `EntityData::lastInputTick` is replicated with the state in
the same delta, so they can never be mismatched by pacing, loss or reordering.

- On a dedicated server the game sets it when it applies an input:
  `world.mutate(avatar, [&](EntityData &d) { ...; d.lastInputTick = inputTick; })`.
- On a server mesh the `SimNode` stamps the entity after its `onInput` callback returns.

Do not reconcile against `SnapshotHeader::lastInputTick`. That field is the newest input the server
*received* from the client; it acknowledges inputs for the redundancy window, and may be ahead of
the state of a given entity in the same packet.

### One correction per divergence

Because step 4 recomputes every pending prediction from the corrected state, the following
authoritative states agree with the predictions again. A server-side event the client could not
predict (a knock-back, a teleport) therefore costs exactly one rollback, not a correction on every
snapshot until the buffer drains. The same server state may arrive several times for the same input
tick (the entity changed for a reason other than an input): `reconcile` accepts
`ackedTick == anchorTick()` and compares again.

An input the server never received leaves a gap: the server state after the next input differs
from the prediction and is corrected once, when it arrives.

`reset(anchorTick)` restarts from the adapter's current state (respawn, teleport, new host).
`pending()`, `anchorTick()`, `lastPredictedTick()` and `stats()` (`PredictionStats`: predicted,
reconciled, corrections, replayedInputs, refused) expose the state; `forEachPending` visits the
unacknowledged inputs for an application that carries inputs itself.

## Redundant inputs

Inputs travel in unreliable datagrams. `ClientCore::pushInput(inputTick, input)` queues an input;
`ClientCore::update()` then sends, every tick, one client frame containing the snapshot
acknowledgement and the newest unacknowledged inputs, oldest first:

- at most `ClientConfig::inputRedundancy` inputs per frame (default 12), fewer if they do not fit
  in the datagram;
- an input is dropped from the queue once a snapshot reports it received
  (`ClientCore::ackedInputTick()`);
- `pushInput` ignores an input larger than `ClientConfig::maxInputSize` (default 256 bytes) or
  whose tick is not greater than the previous one; the queue keeps at most 128 inputs.

On the server, `ServerCore` delivers each input to `ServerCallbacks::onInput` exactly once and in
increasing tick order; a tick not greater than the last one delivered is a redundant copy and is
ignored. An input is lost only if every frame that carried it was lost (with one input pushed per
tick, `inputRedundancy` consecutive frames); the reconciliation above then corrects the prediction.

The server applies an input when it arrives, not at a scheduled tick: there is no server-side input
buffer or tick alignment in the library. A game that needs one builds it in its `onInput` handler.

## InterpolationBuffer

Remote entities are displayed slightly in the past, between two received states.

```cpp
InterpolationBuffer buffer;                                  // InterpolationConfig
buffer.push({time, position, rotation, velocity});           // TransformSample
InterpolatedTransform t = buffer.sample(renderTime);
```

- Time is in any monotonic unit; CyNodyr uses server ticks. `Replica::serverTick` is the tick of
  the packet that carried the replica's current version, and the state in it is the entity's state
  at that tick.
- `push` keeps samples sorted; an out-of-order sample is inserted in place and one with an existing
  time replaces it. At most `InterpolationConfig::capacity` samples are kept (default 64).
- `sample(time)` interpolates between the two samples around `time`: positions linearly in
  `double` (exact in large world coordinates), rotations by normalised lerp along the shortest arc,
  velocities linearly.
- Past the newest sample it extrapolates along the last velocity, for at most
  `InterpolationConfig::maxExtrapolation` time units (default 6.0); `secondsPerUnit` (default
  1/60) converts time units to seconds for that. The rotation is held.
- `InterpolatedTransform::valid` is false for an empty buffer, `extrapolated` is true past the
  newest sample, `clamped` is true when the extrapolation limit was reached or `time` is before the
  oldest sample.

`InterpolationBuffer::recommendedDelay(snapshotInterval, jitter)` returns
`2 × snapshotInterval + jitter`, in the unit of its arguments. Remember that far entities are
refreshed at a lower rate (see [InterestManagementLwc.md](InterestManagementLwc.md)): their
snapshot interval is longer.

## ClockSync

`ClientCore` owns a `ClockSync` and drives it: while joined it sends a ping on the `Unreliable`
channel when `wantsPing()` says so, and feeds the pongs to `onPong()`.

- Each pong yields a sample: the round-trip time and the offset
  `serverTime + rtt / 2 − localNow` (a symmetric path is assumed).
- The estimate `offsetUs()` is the mean offset of the lowest-RTT sixth of a sliding window of
  `ClockSyncConfig::window` samples (default 48): those samples met the least queueing.
- `converged()` becomes true after `minSamples` samples (default 8). Pings are sent every
  `fastPingIntervalUs` (50 ms) until then, every `steadyPingIntervalUs` (500 ms) afterwards.
- A pong that is malformed, duplicated, reordered, or older than `maxRttUs` (5 s) is rejected.
- `rttMs()` and `jitterMs()` are a smoothed round-trip time and its mean deviation; `minRttMs()`
  is the lowest RTT of the window.

`ClientCore::serverTimeUs(now)` is the estimated server time, and `ClientCore::serverTickNow(now)`
the same in fractional ticks (using the tick rate announced at join). On the server,
`ServerCore::serverTimeUs(now)` is `tick × tick period` plus the time elapsed since the tick began,
so the two are in the same time base. The estimate is reset when the client leaves or changes host.

The server's clock is therefore its tick count: drive `GameServer::tick` with a fixed timestep
that catches up after a stall (several ticks in a row when the loop was late). A loop that drops
the ticks it missed lets the server clock fall behind real time while clients keep estimating it
from real time: they then interpolate past the newest snapshot and the rewind of their shots is
underestimated (measured in `PredictionRollbackRewindRegression` on a loaded machine).

## RewindHistory

A client aims at what it sees: remote entities as they were roughly one latency plus one
interpolation delay ago. `RewindHistory` lets the server evaluate a shot against the world as the
shooter saw it.

```cpp
RewindHistory history;                                        // RewindConfig
history.record(tick, entity, position, radius);               // every tick, per hittable entity
history.prune(tick);
const double evaluatedAt = history.clampTime(claimedTick, nowTick);
std::optional<RayHit> hit = history.raycast(origin, direction, maxDistance, evaluatedAt, shooter);
```

- `record` appends where an entity is at a time, with the radius of its bounding sphere. Times must
  increase per entity (a call whose time is not greater than the newest sample overwrites that
  sample's position instead of adding one); at most `RewindConfig::capacityPerEntity` samples are
  kept (default 128).
- `positionAt(entity, time)` interpolates between the two samples around `time`, clamped to the
  recorded span.
- `raycast` returns the closest entity whose bounding sphere the ray enters, every entity being
  placed where it was at `time`. `ignore` excludes one entity (the shooter). The direction need not
  be normalised; a null direction or a non-positive `maxDistance` hits nothing. `RayHit` gives the
  entity, the distance along the ray, the entry point and the entity position used. The test is CySkalyr's
  `intersect(DRay, DSphere)` on the normalised direction (entry 0 when the origin is inside the
  sphere), so a server and a replay compute the same bits on every machine.
- `prune(now)` drops samples older than `now − maxRewind`, keeping one at or before that horizon;
  `forget(entity)` drops an entity's track.

**`clampTime` is the anti-cheat bound.** The time a client claims is never trusted as is:
`clampTime(requested, now)` clamps it to `[now − maxRewind, now]`. A client cannot claim a world
older than `RewindConfig::maxRewind` (default 30.0 time units: 500 ms at 60 ticks per second) nor
one from the future. Always pass the clamped value to `raycast`.

`RewindHistory` validates nothing else. The shot origin and direction the client sends, the rate of
fire and the ownership of the shooter are the game's to check (bind the RPC with
`RpcPolicy::requireOwnership`, compare the claimed origin with the shooter's rewound position).
Hit shapes are bounding spheres only.

## Integration sketch

The pattern of `tests/PredictionRollbackRewindRegression.cpp`, reduced to its skeleton. `MoverSim`
is the game's `ISimulationAdapter`; the same class runs on both sides.

**Server**

```cpp
GameServer &server = *serverResult.value();
EntityWorld &world = server.world();
MoverSim serverSim;                      // authoritative simulation of the avatar
NetEntityId avatar{};
RewindHistory history;

server.core().callbacks.onClientJoined = [&](const PeerId &peer, NodeId node) {
    EntityData data;
    data.typeId = typeId("Avatar");
    data.owner = node;                   // the client controls it
    data.authority = config.nodeId;      // the server simulates it
    data.state.position = serverSim.position;
    serverSim.saveState(data.state.payload);
    avatar = world.spawn(data).id;
    server.core().setViewEntity(peer, avatar);
};
server.core().callbacks.onInput = [&](const PeerId &, NodeId, Tick inputTick,
                                      std::span<const std::uint8_t> input) {
    serverSim.applyInput(input, 1.0 / 60.0);
    world.mutate(avatar, [&](EntityData &d) {
        d.state.position = serverSim.position;
        serverSim.saveState(d.state.payload);
        d.lastInputTick = inputTick;     // the reconciliation anchor travels with the state
    });
};
(void)server.rpc().bind(RpcKind::Server, rpcId("Weapon.Fire"),
                        [&](const RpcContext &, ByteReader &args) {
    const cyskalyr::DVec3 origin = args.vec3d();        // centimetres
    const cyskalyr::DVec3 direction = args.vec3d();
    const double renderTick = args.f64();        // what the client says it was looking at
    if (!args.ok() || !cyskalyr::isFinite(renderTick)) {
        return Status{ErrorCode::Malformed};
    }
    const double nowTick = static_cast<double>(server.core().tick() - 1);   // newest recorded tick
    const double evaluatedAt = history.clampTime(renderTick, nowTick);      // bounded rewind
    const auto hit = history.raycast(origin, direction, 200'000.0, evaluatedAt, avatar); // 2 km
    /* apply the hit */
    return Status{};
});

// every tick: server.tick(now, simulate)
const auto simulate = [&](Tick tick) {
    /* move the world, then record every hittable entity */
    for (const auto &[id, entity] : world.entities()) {
        history.record(static_cast<double>(tick), id, entity.data.state.position, 0.5);
    }
    history.prune(static_cast<double>(tick));
};
```

**Client**

```cpp
ClientCore &core = client.core();
MoverSim clientSim;
std::optional<PredictionBuffer> prediction;
InterpolationBuffer targetView;
const double interpolationDelayTicks = 12.0;

const auto onReplica = [&](const Replica &replica) {
    if (replica.data.owner != core.localNode()) {            // a remote entity: display it late
        targetView.push({static_cast<double>(replica.serverTick), replica.data.state.position,
                         replica.data.state.rotation, replica.data.state.velocity});
        return;
    }
    if (!prediction) {                                       // first state of our avatar
        clientSim.restoreState(replica.data.state.payload);
        prediction.emplace(clientSim);
        prediction->reset(replica.data.lastInputTick);
        return;
    }
    (void)prediction->reconcile(replica.data.lastInputTick, replica.data.state.payload);
};
core.callbacks.onSpawn = onReplica;
core.callbacks.onUpdate = onReplica;

// every tick, before client.tick(now)  (Tick inputTick starts at 0 and only grows):
if (prediction) {
    ++inputTick;
    const std::vector<std::uint8_t> input = sampleInput();   // game code: the player's controls
    if (prediction->predict(inputTick, input).ok()) {        // apply locally at once...
        core.pushInput(inputTick, input);                    // ...and send it, redundantly
    }
}
if (core.clock().converged()) {
    const double renderTick = core.serverTickNow(now) - interpolationDelayTicks;
    const InterpolatedTransform view = targetView.sample(renderTick);
    /* draw the remote entity at view.position; when firing, send renderTick with the shot */
}
client.tick(now);
```

The test sends the fire RPC unreliably and several times (`sendServerRpc(id, entity, args, false)`),
with a shot number so that the server judges each shot once. In a real game one `InterpolationBuffer`
is kept per remote entity.

## Limits

- Prediction is per entity and per adapter; the library does not predict entity spawns, nor
  interactions between a predicted entity and remote ones.
- Exact reconciliation requires a deterministic `applyInput`. With a non-deterministic simulation
  and the default `statesMatch`, every state is a correction; override `statesMatch`.
- `PredictionBuffer` assumes one fixed step (`PredictionConfig::dtSeconds`) per input.
- A replayed correction is applied in one step; smoothing the visual error is left to the game.
- `RewindHistory` stores positions and a sphere radius only (no rotation, no hit boxes), and
  interpolates linearly between recorded samples.
- `ClockSync` assumes a symmetric path; a persistent asymmetry shifts the estimate by half of it.
