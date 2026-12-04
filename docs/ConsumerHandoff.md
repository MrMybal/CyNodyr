# CyNodyr — consumer handoff

What **Cyngine**, **CyOrbe**, **Cyphys**, **CyPylor** and **CyKive** can rely on, what each has to
provide, and what is deliberately left to them. CyNodyr 0.2.4, wire protocol revision 2, built
against CyTransport 0.1.2 and CySkalyr 0.12.0 (CySokl 0.3.1); it requires CySkalyr 0.7 or later
within 0.x.

CyNodyr compiles and passes all of its tests without any of these libraries. Every integration
point below is an interface CyNodyr already calls; nothing has to change inside CyNodyr to plug a
consumer in.

## 1. Linking

```cmake
# CMAKE_PREFIX_PATH: CyNodyr's prefix (it holds CyTransport too), CySkalyr's and CySokl's.
find_package(CyNodyr CONFIG REQUIRED)       # brings CyTransport::CyTransport and CySkalyr::CySkalyr
find_package(CyTransport CONFIG REQUIRED COMPONENTS Udp)    # the application picks a backend
target_link_libraries(app PRIVATE CyNodyr::CyNodyr CyTransport::Udp)
```

| Target | Contents |
| --- | --- |
| `CyNodyr::Core` | Everything: protocol, replication, real-time, the three topologies, meshing, database. Static library, depends on `CyTransport::CyTransport` (header-only contract), `CySkalyr::CySkalyr` (public: its types are in CyNodyr's API; it brings CySokl and the `-ffp-contract=off` option) and threads. CyTransport is installed in CyNodyr's own prefix (built from source with it, Loopback, Udp and Channels, no Tls); `CyNodyrConfig.cmake` looks there after the consumer's own paths. The CySkalyr and CySokl install prefixes must be in `CMAKE_PREFIX_PATH`. |
| `CyNodyr::CyNodyr` | Alias of `Core`; link this one. |
| `CyNodyr::CyKiveCodec` | **Not shipped yet.** Reserved for the CyKive bridge (§6). |
| `CyNodyr::DbSql` | **Not shipped yet.** Reserved for SQL/Redis backends (§7). |

- Headers: `#include <cynodyr/CyNodyr.h>` or the individual headers under `cynodyr/`.
- C++20. No exception is thrown or required; RTTI is not used. Errors are `cynodyr::Status` /
  `cynodyr::Result<T>` (`core/Status.h`).
- Configurations: a CyTransport install normally ships `Release` only. With MSVC, link a `Debug`
  application against a `Debug` CyTransport install (and a `Debug` CyNodyr) (the standard library's debug iterators make
  the two ABIs incompatible); `RelWithDebInfo` and `MinSizeRel` map to `Release` automatically.
- CyNodyr never names a transport backend. The application creates a
  `cytransport::ITransportBackend` (Udp, Tls, Loopback) and hands it over.

## 2. Rules every consumer can rely on

| | |
| --- | --- |
| **One thread** | Everything above `SessionBridge` runs on the thread that calls `tick()` / `poll()`. CyTransport's threads never reach consumer code: callbacks (`ServerCallbacks`, `ClientCallbacks`, `SimNodeCallbacks`, RPC handlers, database callbacks) all run inside `tick()` or `AsyncDbService::pump()`. No lock is needed in game code. |
| **Never blocks** | No `tick()` waits for the network or for storage. The database is reached only through `AsyncDbService`. |
| **Never trusts** | Every inbound frame is bounded, parsed with a reader that cannot read out of bounds, rate limited per `PeerId`, and checked for ownership or authority before it has an effect. |
| **Time** | Components take `TimeUs now` from `cynodyr::monotonicNowUs()`. Pass the same clock everywhere. |
| **Identity** | `NodeId` names a participant of a session (server, SimNode, layer, client, peer); `NetEntityId` is 64-bit, allocated without coordination (low 16 bits: allocating node). Only nodes with an id ≤ 0xFFFF allocate entities. |
| **Positions** | CySkalyr's types and convention: `cyskalyr::DVec3` (f64) world positions in **centimetres**, **+X forward, +Y right, +Z up**, left-handed; `cyskalyr::Quat` rotations and `cyskalyr::Vec3` velocities (cm/s) in f32. Bit-exact on the wire. Sectors (`cyskalyr::SectorCoord`, `lwc/Sectors.h`) and boxes (`cyskalyr::DAabb`) are CySkalyr's too. Convert at the game's boundaries, never inside CyNodyr. |
| **Determinism** | Same rules as CySkalyr: never `-ffast-math`, `/fp:fast`, `-march=native`; keep the propagated `-ffp-contract=off`. Check `cynodyr::libraryFloatEnvironmentIsStrict()`, `cyskalyr::libraryFloatEnvironmentIsStrict()` and `cyskalyr::linkedVersion() == cyskalyr::kCySkalyrVersion` once at start-up. |

## 3. Cyngine (engine integration)

Cyngine owns the main loop and decides the topology. It should talk to one of:

| Need | Type | Header |
| --- | --- | --- |
| Dedicated server | `GameServer` (or `ServerCore` on its own bridge) | `topology/ClientServer.h` |
| Client of a server or of a mesh | `GameClient` | `topology/ClientServer.h` |
| Co-op / listen-server | `PeerNode` | `topology/PeerToPeer.h` |
| Topology-agnostic game code | `HostSession` | `topology/HostSession.h` |
| Mesh gateway process | `ReplicationLayer` | `meshing/ReplicationLayer.h` |
| Mesh simulation process (DGS) | `SimNode` | `meshing/SimNode.h` |

Per frame, in this order: `tick(now, simulate)` on the endpoint; on a server, `simulate(tick)` is
where the world is stepped (between network intake and replication). A client calls
`pushInput(tick, bytes)` before `tick()` so that the input leaves in the same frame.

What Cyngine must decide (CyNodyr gives the mechanism, not the policy):

- **Spawn policy**: which entity a client controls. Client–server: spawn in
  `ServerCallbacks::onClientJoined` and call `ServerCore::setViewEntity`. Mesh: the layer asks a
  node (`ReplicationLayer::callNode`), the node answers (`SimNode::callCrossNode` with an invalid
  entity), the layer calls `setControlledEntity`. `tests/ServerMeshingRegression.cpp` shows it.
- **Admission**: `onJoinRequest(peer, payload)` receives the client's join payload (a token).
- **Zone layout** of a mesh (`ReplicationLayer::addZone`), the split/merge thresholds
  (`SplitConfig`), and what to do when a SimNode dies. `ReplicationLayerCallbacks::onNodeLost`
  reports it; the recovery is two calls: `editZones` to give its zones to a survivor, then
  `adoptOrphans(lostNode, newNode)`, which hands its entities over from the last state the dead
  node uploaded. Clients stay connected. Whatever the node simulated after its last upload is lost;
  reload persistent entities from the database when that matters.
- **What happens to a departed host's or peer's entities** in P2P (`P2pCallbacks::onPeerLeft`;
  their authority has already moved to the host).
- **RPC handlers in P2P**: a host migration replaces the `ServerCore` / `ClientCore` of a
  `PeerNode`. Bind RPC handlers in `P2pCallbacks::onServerCreated` / `onClientCreated`, which run
  for every core created, not once after `host()` / `join()`.
- **Tick rate** (`ServerConfig::tickRate`, default 60) and per-client bandwidth
  (`BandwidthConfig`).

Hard limits to design around: one entity update must fit in one datagram (the session's
`maxDatagramSize()`, 1200 bytes by default); an RPC argument blob is at most 64 KiB and
`RpcPolicy::maxArgsSize` by default 1024; a framed stream message at most
`SessionBridgeOptions::maxMessageSize` (1 MiB).

## 4. CyOrbe (ECS)

CyNodyr does not know about components. An entity is: replicated metadata (`EntityData`: `typeId`,
`owner`, `authority`, `flags`, `layerMask`, `lastInputTick`), a transform (`EntityState`:
`position`, `rotation`, `velocity`) and an opaque `payload` byte blob.

The bridge CyOrbe writes is a pair of systems; CyNodyr needs no change:

- **Server / authority side — a "replicate out" system**, run inside `simulate(tick)`: for each
  networked ECS entity whose replicated components changed, `EntityWorld::mutate(id, fn)` (or
  `setState`, which only bumps the version when something changed). Serialise the replicated
  components into `EntityState::payload`. Keep a map ECS entity ↔ `NetEntityId`.
- **Client side — a "replicate in" system**, from `ClientCallbacks::onSpawn` / `onUpdate` /
  `onDespawn`: create, update or destroy the ECS entity; deserialise the payload.
- `EntityData::typeId` (`typeId("Name")`, a stable 32-bit hash) selects the archetype/prefab.
- `EntityFlags::AlwaysRelevant` for global state; `layerMask` for teams/instances
  (`ServerCore::setView(..., layerMask)`).
- On a SimNode, entities whose `data.authority != nodeId()` are **ghosts**: mirror them into the ECS
  as read-only. To act on one, `SimNode::callCrossNode(rpc, entity, args)`.
- Do not store an ECS-local handle in the payload: it is replicated to other machines.

Cost model: replication never diffs "against last tick". It diffs the current version against the
version each client acknowledged, so a component written with the same value still costs a version
bump and a few bytes. Prefer `setState` or change detection in the ECS.

## 5. Cyphys (physics) and prediction

Implement `cynodyr::ISimulationAdapter` (`realtime/SimulationAdapter.h`) for whatever a client
predicts (its character, its vehicle):

```cpp
class ISimulationAdapter {
    virtual void applyInput(std::span<const std::uint8_t> input, double dtSeconds) = 0;
    virtual void saveState(std::vector<std::uint8_t> &out) const = 0;
    virtual void restoreState(std::span<const std::uint8_t> state) = 0;
    virtual bool statesMatch(std::span<const std::uint8_t> predicted,
                             std::span<const std::uint8_t> authoritative) const;   // default: bytes equal
};
```

Contract:

- `applyInput` advances **one fixed step**. Client and server must apply the same inputs with the
  same `dt`.
- `saveState` must produce the bytes the server replicates for that entity (put them in
  `EntityState::payload` on the server), so that `PredictionBuffer::reconcile(lastInputTick,
  payload)` can compare them.
- The server must set `EntityData::lastInputTick` to the input it just applied, in the same
  `mutate` as the state. That is the reconciliation anchor; it travels with the state atomically.
- **Determinism**: with a bit-exact simulation, keep the default `statesMatch` and a client is
  corrected only when the server really diverged (verified: exactly one correction per forced
  divergence). If Cyphys is not bit-exact across CPUs/compilers, override `statesMatch` with a
  tolerance; otherwise every snapshot triggers a rollback.
- A rollback calls `restoreState` once and `applyInput` once per unacknowledged input (about
  RTT × tick rate, plus loss). Keep the predicted island small: predicting a whole rigid-body
  scene means resimulating it on every correction.

Lag compensation: record hit volumes each server tick with `RewindHistory::record(tick, id,
position, radius)`; evaluate a shot with `clampTime(clientRenderTick, nowTick)` then `raycast`.
`RewindHistory` holds bounding spheres only; precise shapes are Cyphys's to test once the world is
rewound (`positionAt`). Server-side physics for entities near a mesh border sees ghosts as
kinematic, read-only bodies.

## 6. CyKive (serialization)

Two integration points, both ready:

**a. Network payload codec — `INetSerializer`** (`core/NetSerializer.h`). CyNodyr diffs the opaque
payload with the built-in `XorDeltaSerializer` (byte-wise XOR, zero runs elided). A schema-aware
codec replaces it:

```cpp
class INetSerializer {
    virtual void encodeDelta(TypeId type, std::span<const std::uint8_t> baseline,
                             std::span<const std::uint8_t> current, ByteWriter &out) const = 0;
    virtual bool decodeDelta(TypeId type, std::span<const std::uint8_t> baseline, ByteReader &in,
                             std::vector<std::uint8_t> &out, std::size_t maxSize) const = 0;
};
```

Requirements: deterministic; thread-safe; `decodeDelta` must consume exactly what `encodeDelta`
wrote, reject anything that would exceed `maxSize`, and never trust `in`; `baseline` is empty for a
first transmission; the baseline passed to `decodeDelta` is byte-identical to the one `encodeDelta`
saw. Pass the instance to `ServerCore` and `ClientCore` (constructor parameter `serializer`). Note
that `GameServer`, `GameClient`, `PeerNode`, `SimNode` and `ReplicationLayer` currently construct
their cores with the default codec: threading a custom codec through those wrappers is the first
task of the `CyNodyr::CyKiveCodec` bridge (a constructor parameter on each; no protocol change).

The transform (position, rotation, velocity) is **not** part of the payload and is encoded by
CyNodyr itself, losslessly.

**b. Database value codec.** `IDatabaseBackend` stores opaque byte blobs. `EntityLeaseKeeper`
writes an entity with `EntityLeaseKeeper::encodeEntity` (CyNodyr's own field encoding, unversioned).
For long-lived data, serialise with CyKive (versioned layouts) and store that blob through
`AsyncDbService` directly, guarded by `DistributedLease::guard(token)`.

Expected location of the bridge: `src/bridges/CyKiveCodec.cpp`, enabled by
`-DCYNODYR_ENABLE_CYKIVE=ON` (the option and the target wiring exist; the configuration stops with
an explicit message until the file is added).

## 7. Database backends (`CyNodyr::DbSql`)

Implement `IDatabaseBackend` (`database/DatabaseBackend.h`): `get`, `putCas`, `del`,
`batchTransaction`, `query`, `flush`. Semantics a backend must honour, all exercised by
`backendContract()` in `tests/DatabasePersistenceRegression.cpp` (run it on the new backend):

- every write gives the record a version from **one growing sequence, never reused**, not even
  after delete + create (a SQL sequence, or a Redis `INCR`);
- `kNoVersion` = create only, `kAnyVersion` = unconditional;
- `batchTransaction` is all-or-nothing, reports the index of the first failed precondition, and
  refuses two writes of the same record with `InvalidArgument`;
- calls may block and come from the single worker thread of `AsyncDbService`; they must be
  thread-safe anyway (tests call backends directly from several threads).

Expected location: `src/bridges/DbSql.cpp`, `-DCYNODYR_ENABLE_DB_SQL=ON`.

## 8. CyPylor (input)

CyNodyr carries inputs as opaque bytes: `ClientCore::pushInput(Tick inputTick, bytes)`, at most
`ClientConfig::maxInputSize` (256) bytes each.

- Sample CyPylor **once per simulation tick**, quantise to a compact, deterministic encoding
  (buttons as bits, axes as fixed-point), and give the same bytes to the local prediction
  (`PredictionBuffer::predict`) and to the network (`pushInput`).
- `inputTick` strictly increases, one per simulation step. It is the client's own counter, not the
  server tick.
- Each frame resends the unacknowledged inputs (`ClientConfig::inputRedundancy`, 12 by default):
  loss is absorbed without retransmission delay. Verified: no input lost at 10 % packet loss. A
  burst that outlasts the redundancy window loses inputs; the client is then corrected by
  reconciliation.
- The server delivers each input once, in order, through `ServerCallbacks::onInput` (or
  `SimNodeCallbacks::onInput` on a mesh). Several can arrive in one tick after a loss; the game
  chooses to apply them all (as the tests do) or to buffer them.
- Inputs are untrusted: validate ranges in `applyInput`.

## 9. Known gaps (0.2.4)

Stated so that nobody discovers them in production:

- **No encryption or authentication of its own**: CyNodyr relies on the CyTransport backend
  (`CyTransport::Udp` is encrypted and authenticated by `PeerId`). The join payload is the hook for
  account-level authentication.
- **Mesh node failure is recovered on request, not automatically**: the layer reports it
  (`onNodeLost`), cancels the handoffs towards the dead node and returns their entities to their
  source; the application then calls `editZones` and `adoptOrphans`. The state adopted is the last
  one the dead node uploaded, and the leases it held must expire before a survivor can acquire them.
- **Leases after a handoff that fails late, or after `adoptOrphans`**: when the destination of a
  handoff dies after the lease was transferred to it, or when a survivor adopts a dead node's
  entities, the entity is simulated by a node that does not hold its lease. `EntityLeaseKeeper`
  does not re-acquire by itself: in `SimNodeCallbacks::onHandoffFinished(..., committed = false)`
  and after an adoption, call `own()` again when `holds()` is false, and retry until the dead
  node's lease has expired (`LeaseConfig::durationUs`). Until then `save()` returns
  `PermissionDenied`: nothing is written, nothing is overwritten.
- **Clocks**: components take the tick's `now`, but `ServerCore::kick` and `SimNode` read
  `monotonicNowUs()` directly for two timers: do not drive CyNodyr with a simulated clock.
- **One ReplicationLayer per mesh**: it is a single process and a single point of failure;
  clients cannot be spread over several layers yet.
- **P2P sessions replicate everything to everyone** (no interest management): sized for co-op
  sessions. An entity the old host destroyed in its last instants can survive a migration.
- **Ghost evaluation** is O(entities whose state changed × zones) per layer tick, and
  `DynamicSplitter` counts all entities of a node, not players only.
- **`RewindHistory`** stores bounding spheres only.
- **Leases compare against the caller's clock**: nodes must agree on time within less than
  `LeaseConfig::durationUs`.
- **Bridges not shipped**: `CyNodyr::CyKiveCodec`, `CyNodyr::DbSql`.
- **Platforms**: built and tested on Windows x64 (MSVC 19.4x, `/W4 /WX`). The code is portable
  C++20 with no platform API outside `WalFileDb`'s `fsync`/`_commit`; Linux, macOS and Android
  builds have not been run for this release.

See [Validation.md](Validation.md) for what is tested and a reference run.
