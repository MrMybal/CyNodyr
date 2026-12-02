---
id: realtime
title: Prediction, interpolation and rewind
description: Predict local inputs, reconcile authoritative state and evaluate bounded server rewind.
section: Integration
parent: client-server
order: 40
revision: 1
previous: replication
next: p2p
---

## Predict a controlled entity {#prediction}

Implement `ISimulationAdapter`: `applyInput` advances one fixed step; `saveState` and
`restoreState` encode the exact state replicated in the payload. The same simulation runs
on the server. `statesMatch` defaults to byte equality; override it with an appropriate
tolerance when the simulation is not bit-exact across machines.

```cpp
PredictionBuffer prediction(adapter);
Status predicted = prediction.predict(inputTick, input);
if (predicted) core.pushInput(inputTick, input);
// When the owned replica arrives:
auto result = prediction.reconcile(replica.data.lastInputTick,
                                   replica.data.state.payload);
```

The adapter must already hold the initial authoritative state. Reset the buffer on respawn
or when replacing that state. Ticks passed to `predict` must strictly increase. Its default
capacity is 256 pending inputs; `BufferFull` pauses prediction without applying the input.

On a mismatch, reconciliation restores the authoritative state and replays every newer
input. Always use **the entity's `lastInputTick`**, stamped in the same mutation as its
state. The snapshot header's input acknowledgement describes reception, not necessarily
application to that entity. Sending inputs redundantly (12 by default) absorbs short losses;
bursts longer than the redundancy window can still lose an input.

## Display remote entities {#interpolation}

Keep an `InterpolationBuffer` for each remote entity. Push transform samples at
`Replica::serverTick`; sample at `ClientCore::serverTickNow(now) - delayTicks` after the
clock has converged. Positions interpolate in double precision; rotations use normalized
lerp on the shortest arc. `recommendedDelay(interval, jitter)` returns `2 * interval + jitter`.
Far entities have longer snapshot intervals.

The default capacity is 64 samples. Extrapolation follows the last velocity for up to 6
time units, with `secondsPerUnit` defaulting to 1/60. Inspect `valid`, `extrapolated` and
`clamped` in the sampled result. Smooth a corrected local entity visually in game code.

## Evaluate a shot on the server {#rewind}

Record hittable entity positions and sphere radii with `RewindHistory::record` each server
tick and call `prune`. A firing request can include the tick the client was rendering.
Clamp that untrusted tick using `clampTime(requested, now)` before `raycast`.
The default rewind horizon is 30 ticks, or 500 ms at 60 Hz.

Validate shooter ownership, origin, direction and rate of fire in the RPC handler.
Rewind stores bounding spheres, not full physics scenes or hit boxes. A precise physics
query can use `positionAt` as input to an application-owned query.

`ClockSync` assumes roughly symmetric latency. Keep the fixed catch-up loop described in
[client-server integration](doc:client-server#timestep); a server that drops ticks puts its
clock behind real time. See `examples/ClientServerPredictionDemo.cpp` for a complete program.
