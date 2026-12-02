---
id: replication
title: Replication and RPCs
description: Control relevance, bandwidth, snapshot baselines and remote calls.
section: Integration
parent: client-server
order: 30
revision: 1
previous: client-server
next: realtime
---

## Relevance and update rates {#interest}

`InterestGraph` uses a sparse grid in large world coordinates. `ServerCore::setViewEntity`
follows an entity; `setView` configures an observer explicitly. A shared `layerMask` bit makes
an entity visible to an observer. Use masks for teams or instances and
`EntityFlags::AlwaysRelevant` for global state.

| Distance from the observer | Default target rate |
| --- | --- |
| Up to 6,000 cm | 60 Hz |
| Up to 20,000 cm | 30 Hz |
| Up to 60,000 cm | 10 Hz |
| Up to 150,000 cm | 4 Hz |
| Up to 400,000 cm | 1 Hz |

The observer's `rangeScale` scales the distances. `leaveHysteresis` defaults to 1.10 to
avoid flickering at the boundary. Interest refreshes are staggered across clients;
`interestRefreshTicks` defaults to 4. Rates are targets constrained by the session's
bandwidth and datagram size. Dense worlds may need shorter ranges or more SimNodes.

## Snapshots and baselines {#snapshots}

The sender computes a delta against the last entity version that this receiver acknowledged,
rather than against the previous simulation tick. The built-in `XorDeltaSerializer` encodes
opaque payload differences. The transform is encoded separately and losslessly. When a
receiver loses a baseline it requests a full state; acknowledgements must never imply that an
undecodable version was applied.

`BandwidthBudget` uses CyTransport `LinkMetrics`. `maxSnapshotBytes` defaults to 1,200 and
`maxPacketsPerTick` to 2. An entity update must fit in one datagram: there is no fragmentation.
A 4,096-byte payload limit does not mean a payload of that size fits into the default packet.
Reduce the state or use an application-level bulk transfer for larger data.

## Remote calls {#rpcs}

`RpcRouter` binds stable `rpcId("Name")` identifiers. Choose `ServerRpc`, `ClientRpc`,
interest-filtered `MulticastRpc` or `CrossNodeRpc` according to the destination.
Use a `RpcPolicy` to enforce ownership, argument bounds and rate cost. Arguments are still
untrusted: handlers validate their fields and return `Status` on failure.

The wire argument blob is bounded at 64 KiB; the default binding limit is 1,024 bytes.
Unreliable calls must also fit into their datagram. Reliable calls use an ordered stream;
ordering between different streams is not guaranteed. Give repeated unreliable actions an
application-level identifier if they must execute only once.

`ServerCore` and `ClientCore` accept a custom `INetSerializer`. The ready-made wrappers
currently use the default codec; custom codec integration requires driving the cores directly.
The CyKive bridge is not shipped. See the [transport contract](doc:transport) and
[public API map](doc:architecture#api).
