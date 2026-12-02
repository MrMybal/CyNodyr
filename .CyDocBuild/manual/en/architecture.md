---
id: architecture
title: Architecture and public APIs
description: Find the public headers and understand identities, threading and error handling.
section: Reference
parent: overview
order: 90
revision: 1
previous: transport
next: troubleshooting
---

## Public API map {#api}

Include `<cynodyr/CyNodyr.h>` for the umbrella API, or the relevant header under
`<cynodyr/...>`. All library declarations are in `cynodyr`.

| Header group | Main public types | Integration role |
| --- | --- | --- |
| `core/` | `Status`, `Result<T>`, `NetEntityId`, `ByteReader`, `ByteWriter`, `INetSerializer`, `ClockSync` | IDs, errors, payload encoding and time estimation |
| `transport/` | `SessionBridge`, `BandwidthBudget`, `DatagramChannel`, `StreamKind` | Transport events and traffic classes |
| `replication/` | `EntityWorld`, `EntityData`, `InterestGraph`, `SnapshotSender`, `SnapshotReceiver`, `RpcRouter` | Replicated state, relevance and remote calls |
| `realtime/` | `ISimulationAdapter`, `PredictionBuffer`, `InterpolationBuffer`, `RewindHistory` | Predicted movement and delayed remote views |
| `topology/` | `ServerCore`, `ClientCore`, `GameServer`, `GameClient`, `PeerNode`, `HostSession` | Session composition |
| `meshing/` | `ReplicationLayer`, `SimNode`, `ZoneDirectory`, `GhostManager`, `AuthorityHandoff`, `DynamicSplitter` | Distributed simulation |
| `database/` | `IDatabaseBackend`, `InMemoryDb`, `WalFileDb`, `AsyncDbService`, `DistributedLease`, `EntityLeaseKeeper` | Persistence and fenced ownership |

`HostSession` supplies `tick`, `ready`, `isSessionAuthority`, `forEachEntity`, `getEntity`,
`hasAuthority` and `setState`; role-specific objects remain reachable via `server()`,
`client()` and `peer()`. A codec replacement uses the `INetSerializer` accepted by the cores.
An ECS integration maps network IDs to local handles and serializes replicated components
into the opaque payload. A physics integration implements `ISimulationAdapter` for the
small predicted island rather than asking CyNodyr to simulate physics.

## Identities {#identities}

`PeerId` is the transport identity. `NodeId` identifies a session participant; zero is invalid.
`NetEntityId::make(allocator, serial)` packs a 16-bit allocating node and a 48-bit serial.
The ID remains stable when authority changes. Only nodes whose IDs fit in 16 bits allocate
entities. `typeId("Avatar")` and `rpcId("Weapon.Fire")` provide stable name-derived IDs;
use the same names at both endpoints.

`owner` controls input and owner-only RPC eligibility. `authority` controls simulation.
`NetEntity::version` increases when state changes; each receiver has its own acknowledged
baseline. A local mutation must go through the world API so replication sees the version.

## Threads and errors {#contracts}

Keep world, cores, RPC bindings, P2P and mesh objects on their tick thread. Transport callbacks
only enqueue bridge events. Each `AsyncDbService` has one worker; callbacks run where `pump()`
is called. A custom serializer must be deterministic and thread-safe.

Operations report `Status` or `Result<T>` using `ErrorCode`. A default `Status` is success.
Check it before reading `Result::value()`; reading a failed result violates its precondition.
Transport failures are mapped through `fromTransport`. Standard container allocation can still
throw even though CyNodyr reports its own failures without exceptions.

At startup, `libraryFloatEnvironmentIsStrict()` can check CyNodyr's compiled float environment,
alongside the CySkalyr probes. Keep all peers on compatible units, wire revision, type names
and application payload schemas.
