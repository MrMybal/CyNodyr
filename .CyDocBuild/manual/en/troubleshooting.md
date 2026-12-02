---
id: troubleshooting
title: Troubleshooting and limits
description: Diagnose package discovery, missing replicas, movement corrections and recovery constraints.
section: Manual
parent: overview
order: 100
revision: 1
previous: architecture
next: licenses
---

## The consumer cannot find a dependency {#packages}

Put the installed CyNodyr, CySkalyr and CySokl prefixes in `CMAKE_PREFIX_PATH`, not their source
directories. Run `python scripts/build.py --install` to include CyTransport in CyNodyr's prefix.
An older 0.2.1 install did not include that dependency; rebuild the 0.2.2 package. If a build
directory cached another package location, configure a new build directory or explicitly pass
the corresponding `*_DIR`. Match Debug dependencies to an MSVC Debug consumer.

## An entity never appears or updates too slowly {#replicas}

Check that the client joined, its view was assigned, the entity shares a relevance layer, and
its position uses centimetres. Check the distance tier, `rangeScale`, bandwidth budget and
transport metrics. Make sure a full entity update fits into one datagram. An oversized entity
is not split automatically. Update through `mutate` or `setState` so the version advances.

## Movement keeps correcting or a rewind misses {#movement}

Use the same fixed-step simulation, input bytes and state encoding on both sides. Reconcile
against the entity's `lastInputTick`, updated atomically with its state. Keep a fixed server
timestep that catches up after stalls; let `ClockSync` converge and account for interpolation
delay when reporting the tick of a shot. Validate and clamp the requested rewind time.
If the simulation is intentionally not bit-exact, define a suitable `statesMatch` tolerance.

## Operational constraints {#limits}

- P2P has a recorded intermittent election failure under substantial CPU load: a survivor can
  also report itself as host. Its cause is unresolved; exercise recovery with your workload.
- A mesh has one replication layer with no built-in layer failover. SimNode loss requires
  application-driven zone changes and orphan adoption; adopted state can be stale.
- Lease time is supplied by the caller. Nodes need comparable clocks and a deliberate expiry
  policy. Reacquire ownership after orphan adoption or late handoff failure before saving.
- P2P sends every entity to every peer. Interest queries and ghost work grow with the world;
  tune ranges, update pacing and zone allocation for the actual game.
- `RewindHistory` uses spheres. Visual correction smoothing, hit boxes, account authentication,
  matchmaking, NAT traversal and application schema evolution remain integration work.
- CyKive and SQL/Redis bridges are unshipped. TLS and non-Windows platforms are unvalidated for
  this release. Long-running production sessions and replication-layer failure are outside the
  recorded validation scope.

Use the [issue tracker](https://github.com/MrMybal/CyNodyr/issues) to report a reproducible
problem with version, topology, backend and a minimal scenario. Do not include private keys,
credentials or account data in a reproduction.
