# CyNodyr architecture

CyNodyr is a C++20 game networking library built exclusively on the CyTransport contract
(`cytransport::ITransportBackend`, `IPeerSession`, `IStream`). It never opens a socket itself. This
document describes how the code is layered, what each directory holds, which thread runs what, how
the three topologies (client-server, peer-to-peer, server mesh) are composed from the same two
cores, how participants and entities are identified, how errors are reported, and how the library
is built. The other documents go into each subsystem:

- [WireProtocolOnCyTransport.md](WireProtocolOnCyTransport.md) — byte-level formats and the mapping onto CyTransport
- [InterestManagementLwc.md](InterestManagementLwc.md) — large world coordinates, relevance, pacing, bandwidth
- [PredictionRollbackAndRewind.md](PredictionRollbackAndRewind.md) — prediction, interpolation, lag compensation, clock
- [P2pAndHostMigration.md](P2pAndHostMigration.md) — listen-server, per-entity authority, host migration
- [ServerMeshing.md](ServerMeshing.md) — replication layer, simulation nodes, ghosts, handoff, dynamic split
- [ServerDatabasePersistence.md](ServerDatabasePersistence.md) — database contract, WAL store, async service, leases

Two companion documents are maintained separately: [ConsumerHandoff.md](ConsumerHandoff.md) (what
the consuming libraries can rely on and what each has to provide) and
[Validation.md](Validation.md) (what is tested, how to run it, and a reference run with the
measured results).

## Layers

Each layer only includes headers of the layers above it in this table. Everything lives in
namespace `cynodyr`; public headers are under `include/cynodyr/<layer>/`, implementations under
`src/<layer>/`. CyTransport value types (`PeerId`, `TransportError`, `StreamPriority`,
`LinkMetrics`) appear in several layers, and the factory functions take a
`std::shared_ptr<cytransport::ITransportBackend>`, but only `SessionBridge` calls CyTransport.

| Layer | Directory | Role |
|-------|-----------|------|
| core | `core/` | Vocabulary types, error reporting, hashing, binary codec, rate limiting, clock estimation |
| transport | `transport/` | `SessionBridge` (the only code that calls into a CyTransport backend, session or stream), the channel map, the bandwidth budget |
| replication | `replication/` | Entities, interest management, delta snapshots, RPC frames and bindings |
| realtime | `realtime/` | Client prediction, interpolation, server rewind |
| topology | `topology/` | `ServerCore` / `ClientCore`, the ready-made endpoints, the P2P node, the `HostSession` facade |
| meshing | `meshing/` | Server mesh: `ReplicationLayer`, `SimNode`, zones, ghosts, authority handoff, dynamic split |
| database | `database/` | Backend contract, in-memory and WAL file stores, async service, leases |

```
                 CyTransport (ITransportBackend / IPeerSession / IStream)
                                      │
 core ──► transport (SessionBridge) ──► replication ──► topology ──► meshing
   │                                        │              ▲            │
   │                                        └─► realtime   │            │
   └────────────────────────────────────────────────────► database ◄───┘ (leases plug into handoff)
```

`realtime/` depends only on `core/`; it is used by game code next to a `ClientCore`, not by the
cores themselves. `database/` depends on `core/` and on `replication/NetEntity.h` (the lease keeper
serialises entities); nothing in the networking layers depends on it. The link between a mesh
handoff and the database is made by the application through two callbacks (see
[ServerDatabasePersistence.md](ServerDatabasePersistence.md)).

### What each directory holds

**`core/`**
- `Types.h` — `PeerId` (alias of `cytransport::PeerId`), `Tick`, `TimeUs`, `NodeId`, `ZoneId`, `TypeId`, `RpcId`, `NetEntityId`, `monotonicNowUs()`. Positions, rotations, velocities, boxes and sectors are CySkalyr's types (`cyskalyr::DVec3`, `Quat`, `Vec3`, `DAabb`, `SectorCoord`), in centimetres, +Z up; `Types.h` includes them.
- `Version.h` — `kVersionString`, `kWireProtocolVersion` (2), `kWireMagic`, `libraryFloatEnvironmentIsStrict()`.
- `Status.h` — `ErrorCode`, `Status`, `Result<T>`, `fromTransport()`.
- `Hash.h` — constexpr `xxh64`, `nameId32`, `rpcId("Name")`, `typeId("Name")`.
- `NetSerializer.h` — `ByteWriter`, `ByteReader`, the `INetSerializer` interface and the built-in `XorDeltaSerializer` (`defaultNetSerializer()`).
- `RateLimiter.h` — `TokenBucket`, `RateLimiter` (one bucket per `PeerId`).
- `ClockSync.h` — client-side estimate of the server clock.
- `Version.h` — `kVersionString`, `kWireProtocolVersion`, `kWireMagic`.

**`transport/`**
- `ChannelMap.h` — `DatagramChannel`, `StreamKind`, `protocolIdOf()`, `priorityOf()`, and the message type enums (`UnreliableMsg`, `ControlMsg`, `MeshMsg`, `BulkMsg`).
- `SessionBridge.h` — session management, hello, liveness, datagrams, framed reliable messages, thread hand-off.
- `BandwidthBudget.h` — per-session byte bucket driven by `cytransport::LinkMetrics`.

**`replication/`**
- `NetEntity.h` — `EntityState`, `EntityData`, `EntityFlags`, `NetEntity`, `EntityWorld`.
- `InterestGraph.h` — sparse-grid relevance with rate tiers and layers.
- `SnapshotCodec.h` — `SnapshotSender`, `SnapshotReceiver`, `Replica`, entity delta encoding.
- `RpcRouter.h` — `RpcKind`, `RpcPolicy`, bindings, frame encode/decode, dispatch.

**`realtime/`** — `SimulationAdapter.h` (`ISimulationAdapter`), `PredictionBuffer.h`, `InterpolationBuffer.h`, `RewindHistory.h`.

**`topology/`**
- `ClientServer.h` — `ServerCore`, `ClientCore`, and the wrappers `GameServer` / `GameClient` (one core plus its bridge).
- `PeerToPeer.h` — `PeerNode`.
- `HostSession.h` — one facade over dedicated server, client and P2P peer.

**`meshing/`** — `ReplicationLayer.h`, `SimNode.h`, `ZoneDirectory.h`, `GhostManager.h`, `AuthorityHandoff.h`, `DynamicSplitter.h`.

**`database/`** — `DatabaseBackend.h` (`IDatabaseBackend`, `DbOp`, `MemoryStore`), `InMemoryDb.h`, `WalFileDb.h`, `AsyncDbService.h`, `DistributedLease.h` (`DistributedLease`, `EntityLeaseKeeper`).

## Threading model

There are three kinds of threads; only the first two are created by someone other than the game.

1. **CyTransport backend threads.** Session observers, datagram handlers and stream `onData` /
   `onClosed` callbacks run there. `SessionBridge` is the only CyNodyr code they enter. It copies
   what arrives into an event queue under an internal mutex, and never calls game code.
2. **The AsyncDbService worker.** Each `AsyncDbService` owns exactly one worker thread, which
   executes the queued requests against the `IDatabaseBackend` (the backend must therefore be
   thread-safe: several services may share one backend). Results are queued as completions.
3. **The tick thread** — the thread that calls `tick()`. Everything else runs here:
   `SessionBridge::poll()` hands the queued `BridgeEvent`s to its handler on the calling thread,
   and `AsyncDbService::pump()` runs the database callbacks on the calling thread.

Consequences:

- Nothing above the bridge takes a lock. `EntityWorld`, `InterestGraph`, `SnapshotSender`,
  `RpcRouter`, `ServerCore`, `ClientCore`, `PeerNode`, `SimNode`, `ReplicationLayer`,
  `AuthorityHandoff` and `EntityLeaseKeeper` are single-threaded objects owned by the tick thread.
- `SessionBridge::connect/disconnect/send*/poll` must be called from one thread at a time. `poll()`
  never blocks on the network; the handler it invokes may call any bridge method.
- RPC handlers (`RpcHandler`), server and client callbacks, handoff hooks and database callbacks
  all run on the tick thread.
- `INetSerializer` implementations must be deterministic and thread-safe (header contract);
  `ISimulationAdapter` is only ever called from the thread that owns the `PredictionBuffer`.
- A tick never waits for storage: database calls return at once and their callbacks are delivered
  by a later `pump()`.

### What one tick does

| Endpoint | `tick(now)` runs, in order |
|----------|----------------------------|
| `GameServer::tick(now, simulate)` | `ServerCore::beginTick` → `SessionBridge::poll` → `ServerCore::handleEvent` per event → `simulate(tick)` → `ServerCore::replicate` |
| `GameClient::tick(now)` | `SessionBridge::poll` → `ClientCore::handleEvent` per event → `ClientCore::update` (clock ping, client frame, authority state) |
| `PeerNode::tick(now)` | `beginTick` when hosting → `poll` → host-loss handling and migration timers → `replicate` (host) or `update` (peer) |
| `SimNode::tick(now, simulate)` | `poll` → node hello if needed → `simulate(tick)` → border scan → handoff timers → state upload → periodic load report |
| `ReplicationLayer::tick(now)` | client `beginTick` → client-side `poll` → mesh-side `poll` → ghosts → splitter (periodically) → client `replicate` |

`now` is a `TimeUs` on the clock of `monotonicNowUs()` (microseconds of `std::chrono::steady_clock`).
The caller chooses the tick period; `ServerConfig::tickRate` (default 60) tells the library what
that period is supposed to be (pacing, server time, snapshot timestamps).

## One pair of cores, three topologies

`ServerCore` is "the authority side of a session": it owns the `EntityWorld`, admits clients,
validates and rate-limits everything they send, and replicates to each client the entities its
interest set holds, as delta snapshots paced by a bandwidth budget. `ClientCore` is the other side:
it joins, keeps `Replica`s, acknowledges snapshots, sends redundant inputs and RPCs and synchronises
its clock. Both are driven by bridge events and never block.

| Topology | Authority side | Client side | What is added around the cores |
|----------|----------------|-------------|--------------------------------|
| Client-server | `GameServer` = `ServerCore` + bridge | `GameClient` = `ClientCore` + bridge | nothing |
| Peer-to-peer | the host's `PeerNode` creates a `ServerCore` with `fullRelevance` and `allowClientAuthority` | every other `PeerNode` creates a `ClientCore` | peer directory, spawn/authority requests, election, promotion of replicas, migration state merge |
| Server mesh | `ReplicationLayer` embeds a `ServerCore` facing the clients | plain `GameClient`s | a second bridge facing the `SimNode`s, routing of inputs and RPCs, ghosts, handoff coordination, splitter |

The topologies extend the cores through explicit extension points rather than subclassing:

- `ServerCallbacks::onControl` / `ClientCallbacks::onControl` receive the `ControlMsg` values the
  cores do not handle themselves (the P2P messages, numbered from 10).
- `ServerCallbacks::onBulk` / `ClientCallbacks::onBulk` receive messages of `StreamKind::Bulk`.
- `ServerCallbacks::onInput` and `ServerCallbacks::onUnboundServerRpc` let the `ReplicationLayer`
  forward a client's inputs and unbound `ServerRpc`s to the node that simulates its entity.
- `ServerCore::reserveNode()` / `reserveNodesUpTo()` and the `requestedNode` argument of
  `ClientCore::connect()` keep node ids stable across a host migration.
- `P2pCallbacks::onServerCreated` / `onClientCreated` hand the game each core a `PeerNode` creates
  (at the start and again at a host migration), which is where it binds its RPC handlers.

A client cannot tell a dedicated server from a `ReplicationLayer`: it speaks the same protocol to
both. `HostSession` (`topology/HostSession.h`) wraps `GameServer`, `GameClient` or `PeerNode` behind
one interface (`tick`, `ready`, `isSessionAuthority`, `forEachEntity`, `getEntity`, `hasAuthority`,
`setState`) for game code that does not care which one it runs on; `server()`, `client()` and
`peer()` give access to the underlying object.

### Limitations that cut across the layers

- **Codec.** `ServerCore` and `ClientCore` accept a custom `INetSerializer` in their constructors,
  but `GameServer`, `GameClient`, `PeerNode`, `SimNode` and `ReplicationLayer` always use
  `defaultNetSerializer()`. A schema-aware codec currently requires driving the cores directly.
- **No fragmentation.** An entity update must fit in one snapshot datagram; a larger entity is
  never sent to clients (see [InterestManagementLwc.md](InterestManagementLwc.md)).
- **Two clocks in a few places.** Almost everything uses the `now` passed to `tick()`, but
  `ServerCore::kick()`, the handoff retry delay of `SimNode` and the context of a local
  `SimNode::callCrossNode` read `monotonicNowUs()` directly. Drive the library with
  `monotonicNowUs()` rather than with a simulated clock.
- **Lease time is the caller's.** `DistributedLease` compares expiry against the time the caller
  passes in; nodes on different machines need a shared time source
  (see [ServerDatabasePersistence.md](ServerDatabasePersistence.md)).
- **One replication layer.** A mesh has a single `ReplicationLayer` process and no redundancy for
  it (see [ServerMeshing.md](ServerMeshing.md)).

## Identities

| Type | What it names | Who assigns it |
|------|---------------|----------------|
| `PeerId` | A transport endpoint (32 bytes, authenticated by CyTransport) | The transport backend |
| `NodeId` (`uint32`) | A participant of a session: server, client, P2P peer, `SimNode`, replication layer. `kInvalidNode` (0) is never valid | The session authority |
| `NetEntityId` (`uint64`) | A replicated entity | The node that spawns it, without coordination |
| `ZoneId` (`uint32`) | A zone of a mesh; `kInvalidZone` is 0 | `ZoneDirectory` |
| `TypeId`, `RpcId` (`uint32`) | An entity type, an RPC: `typeId("Avatar")`, `rpcId("Weapon.Fire")` — the folded XXH64 of the name, never 0, identical on every platform | Compile time |

**NodeId assignment.**
- Client-server: the server is `ServerConfig::nodeId` (default 1). Clients receive increasing ids
  starting at `ServerConfig::firstClientNode`, or `nodeId + 1` when that field is 0.
- Peer-to-peer: the first host is node 1; peers get the following ids in join order. Ids survive a
  host migration (the new host reserves them) and the dead host's id is not handed out again.
- Mesh: each `SimNode` is configured with a unique `SimNodeConfig::nodeId` of at most `0xFFFF`; the
  layer is `ReplicationLayerConfig::nodeId` (default `0xFFFF`); clients start at
  `ReplicationLayerConfig::firstClientNode` (default `0x10000`).

**NetEntityId.** `NetEntityId::make(allocator, serial)` packs the allocating node in the low 16
bits and a per-node serial counter in the upper 48 bits, so two nodes can spawn at the same time
without ever colliding. Only nodes whose id fits in 16 bits may allocate entity ids — which is why
mesh clients, whose ids start above `0xFFFF`, never do. An id keeps its value for the life of the
entity, across handoffs between `SimNode`s and across host migrations. `EntityWorld::spawn()`
allocates; `EntityWorld::adopt()` inserts an entity under an id allocated elsewhere.

**Owner and authority.** Every `EntityData` names two nodes: `owner`, the participant whose inputs
and owner-only RPCs are accepted for it (0 = nobody), and `authority`, the participant that
simulates it and whose state is the truth. On a dedicated server the authority is always the
server; in P2P it can be any peer; on a mesh it is the `SimNode` whose zone holds the entity.

**Versions.** Every change of an entity bumps `NetEntity::version` (never 0). Replication does not
diff against "the previous tick" but against the last version a given receiver acknowledged.

## Error handling

CyNodyr does not throw. (Standard containers can still throw `std::bad_alloc`.)

- `ErrorCode` (`core/Status.h`) is the single error vocabulary; `toString(ErrorCode)` names it.
- `Status` is the outcome of an operation without a value; default-constructed means success, and
  it converts to `bool` explicitly (`if (!status) ...`).
- `Result<T>` holds a `T` or an `ErrorCode` other than `Ok`. `ok()`, `code()`, `status()`,
  `value()`, `operator*`, `operator->`. Calling `value()` on an error is a precondition violation
  (`assert`). On a temporary, `value()` returns the value itself rather than a reference, so
  `auto &v = f().value()` and `for (auto &x : f().value())` do not dangle.
- `fromTransport()` maps every `cytransport::TransportError` to an `ErrorCode`
  (for example `PeerUnreachable` → `Unavailable`, `MessageTooLarge` → `TooLarge`).
- Asynchronous outcomes arrive through callbacks carrying a `Status`, a `Result<T>` or an
  `ErrorCode` (`BridgeEvent::reason`, `ClientCallbacks::onDisconnected`, database callbacks).

Decoding untrusted bytes follows one pattern: `ByteReader` never reads out of bounds; a read past
the end returns zero and sets a sticky failure flag that is checked once with `ok()` after the
frame was decoded. Length-prefixed fields are read with an explicit maximum (`bytes(max)`,
`str(max)`, `varUBounded(max)`).

What a server does with a bad frame from a client: it is counted as a violation of that client
(`ClientStats::violations`, `ServerCallbacks::onViolation`), the frame is dropped, and when
`ServerConfig::maxViolations` is non-zero the client is kicked once it reaches that count. Four
`RateLimiter`s charge a client's traffic: `datagramLimit` every datagram, `controlLimit` every
message on the `Control` stream, `bulkLimit` every message on the `Bulk` stream, `rpcLimit` every
RPC (by the `RpcPolicy::cost` of its binding). A client that receives a malformed snapshot disconnects with `Malformed`.

## Build

Requirements: CMake 3.24 or newer, a C++20 compiler, and an installed CyTransport package. CyTransport is
never downloaded: `find_package(CyTransport CONFIG)` must find it through `CMAKE_PREFIX_PATH` or
`CyTransport_DIR`; as a convenience the environment variable `CYTRANSPORT_PREFIX` and sibling
checkouts (`../CyTransport/build/install`, `../../CyTransport/build/install`) are tried as hints.

### Targets

| Target | Kind | Contents |
|--------|------|----------|
| `CyNodyr::Core` (`CyNodyrCore`) | static library | Every layer described above. Links `CyTransport::CyTransport` and `CySkalyr::CySkalyr` publicly, `Threads::Threads` privately |
| `CyNodyr::CyNodyr` (`CyNodyr`) | interface library | Links `CyNodyr::Core`; the target consumers normally use |
| `CyNodyr::CyKiveCodec` | static library, opt-in | `INetSerializer` on CyKive. Only with `CYNODYR_ENABLE_CYKIVE` |
| `CyNodyr::DbSql` | static library, opt-in | `IDatabaseBackend` on SQL/Redis. Only with `CYNODYR_ENABLE_DB_SQL` |

The two opt-in bridges are not part of this release: their sources (`src/bridges/CyKiveCodec.cpp`,
`src/bridges/DbSql.cpp`) do not exist, and enabling either option stops the configuration with a
fatal error that says so. The interfaces they implement are in `CyNodyr::Core` and are complete.

### Options (all `OFF` by default)

| Option | Effect |
|--------|--------|
| `CYNODYR_BUILD_TESTS` | Builds the regression tests and registers them with CTest |
| `CYNODYR_BUILD_EXAMPLES` | Builds the four programs under `examples/` |
| `CYNODYR_BUILD_MEASUREMENTS` | Builds `CyNodyrMeasurements` from `tests/Measurements.cpp` |
| `CYNODYR_SANITIZE_ADDRESS` | Compiles and links with AddressSanitizer |
| `CYNODYR_WARNINGS_AS_ERRORS` | `/WX` or `-Werror` (warnings are always `/W4` or `-Wall -Wextra -Wpedantic`) |
| `CYNODYR_ENABLE_CYKIVE` | Builds `CyNodyr::CyKiveCodec` (needs CyKive and the bridge source) |
| `CYNODYR_ENABLE_DB_SQL` | Builds `CyNodyr::DbSql` (needs the bridge source) |

Tests, measurements and examples additionally require the `CyTransport::Loopback` and
`CyTransport::Udp` backends. The test executables are `CyNodyrContracts`,
`CyNodyrClientServerNetSimRegression`, `CyNodyrPredictionRollbackRewindRegression`,
`CyNodyrP2pHostMigrationRegression`, `CyNodyrServerMeshingRegression` and
`CyNodyrDatabasePersistenceRegression`.

`CMakePresets.json` defines the configure presets `dev` (tests, examples, measurements, warnings
as errors), `release` (libraries only), `asan` and `android-arm64`.

### Consuming the installed package

```cmake
find_package(CyNodyr CONFIG REQUIRED)   # also finds CyTransport and Threads
target_link_libraries(my_game PRIVATE CyNodyr::CyNodyr)
```

The package version file uses `SameMinorVersion` compatibility. Headers install under
`include/cynodyr/`. The application chooses and links the CyTransport backend it runs on; CyNodyr
only depends on the contract.

### Minimal endpoints

```cpp
#include <cynodyr/topology/ClientServer.h>
using namespace cynodyr;

// Server: `backend` is any std::shared_ptr<cytransport::ITransportBackend>.
ServerConfig config;
auto server = GameServer::create(backend, config);        // Result<std::unique_ptr<GameServer>>
if (!server || !server.value()->listen(listenAddress)) { /* report server.code() */ }
server.value()->core().callbacks.onClientJoined = [&](const PeerId &peer, NodeId node) {
    EntityData avatar;
    avatar.typeId = typeId("Avatar");
    avatar.owner = node;
    avatar.authority = config.nodeId;
    const NetEntityId id = server.value()->world().spawn(avatar).id;
    server.value()->core().setViewEntity(peer, id);
};
// every tick:
server.value()->tick(monotonicNowUs(), [&](Tick tick) { /* simulate, mutate the world */ });

// Client:
auto client = GameClient::create(clientBackend);
client.value()->core().callbacks.onSpawn = [](const Replica &replica) { /* create the visual */ };
(void)client.value()->connect(serverPeerId, serverAddress);
// every tick:
client.value()->tick(monotonicNowUs());
```
