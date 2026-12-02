# Server meshing

This document describes the server mesh of `include/cynodyr/meshing/`: one `ReplicationLayer` that
every client connects to, several `SimNode`s that each simulate a region of the world, the
`ZoneDirectory` that maps space to nodes, the ghosts that let nodes see across their borders
(`GhostManager`), the two-phase `AuthorityHandoff` that moves an entity from one node to another
without the client noticing, and the `DynamicSplitter` that splits and merges zones under load. It
also states what the library leaves to the application, in particular when a node is lost.
Background: [Architecture.md](Architecture.md); message layouts:
[WireProtocolOnCyTransport.md](WireProtocolOnCyTransport.md); persistence of handed-over entities:
[ServerDatabasePersistence.md](ServerDatabasePersistence.md).

## Topology

```
 clients ──(one session each)──▶ ReplicationLayer ◀──(one mesh session each)── SimNodes
            client backend            (hub)              mesh backend
```

The `ReplicationLayer` is a hub with **two transport backends**: one facing the clients, one facing
the mesh (in production: the internet and the datacentre network). `ReplicationLayer::create` takes
both and builds a `SessionBridge` on each.

| Component | Role |
|-----------|------|
| `ReplicationLayer` | Mirrors every entity of the mesh in one `EntityWorld` and replicates it to the clients through an embedded `ServerCore`; routes inputs and RPCs; owns the `ZoneDirectory`; decides ghosts; coordinates handoffs; runs the splitter |
| `SimNode` | Simulates the entities standing in its zones. Has no client connection: one session, with the layer |
| `ZoneDirectory` | Which node simulates which axis-aligned box of the world |
| `GhostManager` | Which nodes hold a read-only copy of which entity |
| `AuthorityHandoff` | The per-node state machine that moves authority over one entity, for both roles |
| `DynamicSplitter` | Decides when to split a zone onto an idle node and when to merge it back |

A client is a plain `GameClient`. It keeps a single session, with the layer, for as long as it
plays. Which node simulates its entity is invisible to it and can change at any moment.

**Identities.** Each `SimNode` has a unique `SimNodeConfig::nodeId` between 1 and `0xFFFF` (it
stamps the entity ids the node allocates). The layer is `ReplicationLayerConfig::nodeId` (default
`0xFFFF`) and clients receive ids from `ReplicationLayerConfig::firstClientNode` (default
`0x10000`), above every node id. A node whose hello carries an id that is 0, above `0xFFFF`, equal
to the layer's or already registered is disconnected.

## Setting up a mesh

```cpp
// The hub.
ReplicationLayerConfig layerConfig;
layerConfig.ghosts = {20'000.0, 25'000.0};               // GhostConfig{margin, releaseMargin}, cm
auto created = ReplicationLayer::create(clientBackend, meshBackend, layerConfig);
ReplicationLayer &layer = *created.value();
(void)layer.listenClients(clientListenAddress);
(void)layer.listenMesh(meshListenAddress);

// A simulation node (one process each in production).
SimNodeConfig nodeConfig;
nodeConfig.nodeId = 1;
auto node = SimNode::create(nodeBackend, nodeConfig);
(void)node.value()->connect(layerMeshPeerId, layerMeshAddress);

// Static layout, once the nodes are registered (layer.nodes()).
// cyskalyr::DAabb in centimetres (+Z up): two 1 km zones side by side; then the node id.
(void)layer.addZone({{0, -50'000, 0}, {100'000, 50'000, 100'000}}, 1);
(void)layer.addZone({{100'000, -50'000, 0}, {200'000, 50'000, 100'000}}, 2);

// Every tick, in each process:
layer.tick(now);
node.value()->tick(now, [&](Tick tick) { /* simulate the authoritative entities */ });
```

`SimNode::ready()` becomes true when the layer registered the node. Game code on a node creates
entities with `SimNode::spawn(data)` (the node becomes their authority) and destroys them with
`SimNode::destroy(id)`. Its `EntityWorld` holds two kinds of entities, told apart by
`data.authority`: *authoritative* ones (`isAuthoritative(id)`: simulated here, the game may modify
them) and *ghosts* (`isGhost(id)`: read-only copies refreshed by the mesh).

Giving a client an avatar is application code. The pattern used by
`tests/ServerMeshingRegression.cpp`: in `ReplicationLayerCallbacks::onClientJoined` the layer calls
a `CrossNode` RPC on the node of the spawn point (`layer.callNode(layer.zones().nodeAt(spawn), id,
args)`); the node spawns the entity with `owner` set to the client's node id and answers with a
`CrossNode` RPC addressed to the layer (`callCrossNode(id, {}, reply)`, handled by a binding on
`layer.meshRpc()`); the layer then calls `setControlledEntity(peer, avatar)`.

## Data flow

**Uploads and the mirror.** Every tick a `SimNode` uploads each authoritative entity whose version
changed, as a delta against what it last uploaded (`MeshMsg::EntityUpdate`), and reports the ones
it destroyed (`EntityRemove`). The layer applies them to its mirror `EntityWorld`
(`ReplicationLayer::world()`), accepting an update only from the node recorded as the entity's
authority; anything else is counted in `ReplicationLayerStats::rejectedUpdates`. Versions in the
mirror only grow, whatever the node reports — that is what lets a client follow an entity across
nodes without ever seeing a version go backwards.

**To the clients.** The embedded `ServerCore` (`ReplicationLayer::clients()`) replicates the mirror
exactly as a dedicated server would: interest management, delta snapshots, bandwidth budget (see
[InterestManagementLwc.md](InterestManagementLwc.md)). `ReplicationLayerConfig::clients` is its
`ServerConfig`.

**From the clients.** `setControlledEntity(peer, entity)` declares the entity a client plays: its
view follows it, and

- each input is forwarded (`MeshMsg::ClientInput`) to the node that simulates that entity. The
  node calls `SimNodeCallbacks::onInput(client, entity, inputTick, input)` and then stamps the
  entity with `inputTick` (the reconciliation anchor of
  [PredictionRollbackAndRewind.md](PredictionRollbackAndRewind.md));
- a `ServerRpc` that is not bound on the layer itself (`layer.clients().rpc()`) is forwarded to the
  node that simulates its target entity, or the controlled entity when the call has no target.

Rate limiting and frame validation of client traffic happen on the layer, before forwarding.

**RPCs on a mesh.**

| Call | From | Reaches |
|------|------|---------|
| `ClientCore::sendServerRpc` | client | the binding of `RpcKind::Server` on the node that simulates the target; `RpcPolicy::requireOwnership` is checked there against the client's node id |
| `SimNode::callCrossNode(id, entity, args)` | node | the `RpcKind::CrossNode` binding on the node that simulates `entity` — locally, without the network, when it is this node. With an invalid entity: the layer's `meshRpc()` |
| `ReplicationLayer::callNode(node, id, args)` | layer | a `RpcKind::CrossNode` binding on that node |
| `SimNode::callClient(client, id, entity, args)` | node | one client, through the layer |
| `SimNode::callMulticast(id, entity, args)` | node | every client that currently replicates `entity` |

`callCrossNode` is how game code acts on a ghost: a player on node 2 shoots a ghost of an entity
simulated by node 1; node 2 validates the shot against the ghost and calls "apply damage" on the
entity, which runs on node 1.

## ZoneDirectory

A `Zone` is `{ id, bounds, node, parent }`. Bounds are `cyskalyr::DAabb` boxes in world coordinates
(centimetres) read as half-open, `[lower, upper)` (`cyskalyr::containsHalfOpen`), so a point on a
shared face belongs to exactly one zone. `ZoneDirectory::fromSectors(min, maxExclusive)` builds a
box from `cyskalyr::SectorCoord`s (sectors of `cyskalyr::kDefaultSectorSize`, 655.36 m, unless a
size is given). A default-constructed `Zone` has the empty box (CySkalyr's default), which
`addZone` and `read` refuse.

- `addZone` refuses an empty, flat or non-finite box or a null node (`InvalidArgument`) and a box
  whose interior overlaps an existing zone (`AlreadyExists`, `cyskalyr::overlapsInterior`).
- `zoneAt(position)` / `nodeAt(position)` look a point up; `nodeAt` returns `kInvalidNode` outside
  every zone. `nodesNear(position, margin, exclude, out)` lists the other nodes with a zone within
  `margin`. `neighbors(id, margin)` lists nearby zones.
- `split(id, axis, coordinate, newNode)` cuts a zone in two: the lower part keeps the id and the
  node, the upper part becomes a new zone on `newNode` whose `parent` is the zone that was cut.
  `merge(kept, absorbed)` joins two zones that share a full face.
- `version()` grows on every change; `write` / `read` serialise the directory.

The layer owns the directory. `ReplicationLayer::addZone` and `editZones(edit)` change it and
publish it to every node; a node receives it when it registers and calls
`SimNodeCallbacks::onZonesChanged` on each update. The world does not have to be covered: an entity
outside every zone simply stays with its current node.

## Ghosts

An entity is simulated by one node only. When it comes within `GhostConfig::margin` (default 20 000 cm, 200 m)
of a zone simulated by another node, that node receives a ghost of it, kept fresh with deltas
(`MeshMsg::GhostUpsert`). The ghost is removed (`GhostRemove`) once the entity is farther than
`GhostConfig::releaseMargin` (default 25 000 cm, 250 m) — the gap between the two margins prevents flicker at
the edge; a release margin below the margin is raised to it.

`GhostManager` runs in the layer, which knows every entity and the whole directory. It re-evaluates
an entity when its version or the directory changed. The authority never holds a ghost of its own
entity. On a node, `SimNodeCallbacks::onGhostAdded` / `onGhostRemoved` report the changes.

Ghosts serve two purposes: players near a border see and can interact with what is on the other
side, and the handoff that follows a crossing only has to promote a copy that is already there.

## Authority handoff

Every tick a `SimNode` scans its authoritative entities. One that stands in a zone simulated by
another node is handed over, unless it carries `EntityFlags::PinnedToNode` or is already being
handed over.

```mermaid
sequenceDiagram
    participant S as Source SimNode
    participant L as ReplicationLayer
    participant D as Destination SimNode
    S->>L: Prepare
    Note over L: from now on holds the entity's inputs and RPCs
    L->>D: Prepare
    Note over D: accept hook: reserves, or refuses
    D-->>L: PrepareAck (or PrepareNack)
    L-->>S: PrepareAck (or PrepareNack)
    Note over S: preCommit hook: flush the entity to the database,<br/>transfer its lease (asynchronous)
    Note over S: release: takes the final state,<br/>demotes its copy to a ghost
    S->>L: Commit (version, final state, extra)
    Note over L: routes the entity to D
    L->>D: Commit
    L->>D: everything it held, in arrival order
    Note over D: acquire: promotes its ghost, starts simulating
    D-->>L: CommitAck
    L-->>S: CommitAck
```

### The role of the layer

The layer is not a passive router. From the `Prepare` to the `Commit` (or the `Abort`) it **holds
the entity's inbound traffic** — client inputs, forwarded `ServerRpc`s, `CrossNodeRpc`s — instead
of delivering it. On `Commit` it switches the entity's route to the destination, forwards the
`Commit`, and then releases what it held, in order, to the destination. On `Abort` it releases it
to the source. Nothing is lost and nothing is applied twice or out of order, even though for a
moment nobody simulates the entity. At most `ReplicationLayerConfig::maxHeldPerEntity` messages
(default 4096) are held per entity; beyond that they are dropped and counted in
`ReplicationLayerStats::unroutable`.

The layer also validates: a `Prepare` is answered with `PrepareNack` unless the sender is the
entity's recorded authority, the destination is registered and no other handoff of that entity is
pending; and a node may only speak for itself as source or destination. A `Commit` whose
destination is no longer registered (or whose handoff the layer already cancelled) is not dropped:
the layer sends it back to the source, which takes the entity back.

### The single-authority invariant

*At every instant at most one node simulates an entity.* The source stops in the very step that
emits `Commit` (the `release` hook returns the final state and demotes the local copy to a ghost);
the destination starts in the step that receives it (`acquire`). In between nobody does. Supporting
rules: a node never applies a ghost update or a ghost removal to an entity it simulates, and
`SimNode::destroy` refuses an entity whose handoff is in flight.

Before `Commit`, anything that goes wrong aborts the handoff and the source simply keeps the
entity: a `PrepareNack` (from the destination, or from the layer when the request is invalid or the
destination was lost — accepted at any point before `Commit`), no answer within
`HandoffConfig::prepareTimeoutUs` (2 s), a `preCommit` hook that reports an error, or an entity
that disappeared meanwhile. After an abort the node waits `SimNodeConfig::handoffRetryUs` (1 s)
before trying that entity again.

| `HandoffConfig` field | Default | Meaning |
|-----------------------|---------|---------|
| `prepareTimeoutUs` | 2 s | Source: time for the destination to answer `Prepare` |
| `preCommitTimeoutUs` | 0 | Source: time for the `preCommit` hook to complete; 0 waits indefinitely |
| `commitAckTimeoutUs` | 30 s | Source: a `Commit` that is never acknowledged is forgotten after this |
| `reservationTimeoutUs` | 10 s | Destination: time a prepared handoff stays reserved |
| `maxConcurrent` | 256 | Outgoing handoffs in flight per node |
| `maxEntitySize` | 16 KiB | Largest entity (and `extra`) accepted in a `Commit` |

`preCommitTimeoutUs` is 0 on purpose. The hook typically transfers a lease; giving up on it while
it may still succeed would leave the entity simulated on the source and leased to the destination.
The consequence is a contract: **a `preCommit` hook must always call `done`**, with an error if it
cannot finish.

After `Commit` the source no longer owns the entity. If the destination has vanished, the layer
returns the `Commit` to the source, which takes the entity back (below). If no `CommitAck` arrives
at all, the source stops tracking the handoff after `commitAckTimeoutUs` and reports it finished.

### Hooks

`AuthorityHandoff` is transport-agnostic; `SimNode` wires its hooks and exposes the useful ones as
`SimNodeCallbacks`:

| `SimNodeCallbacks` | When |
|--------------------|------|
| `acceptHandoff(entity, from)` | Destination, on `Prepare`. Absent: accept |
| `preCommit(entity, to, done)` | Source, after `PrepareAck`. Make the transfer durable, then call `done(status, extra)` once, on the tick thread, now or later. Absent: nothing to do |
| `onEntityReleased(entity, to)` | Source, in the step that emits `Commit` |
| `onEntityAcquired(entity, from, extra)` | Destination, on `Commit`; `extra` is what the source's `preCommit` produced. Also on a source that takes an entity back from a bounced `Commit` (`from` is then the vanished destination), and on a node that receives an orphan from `adoptOrphans` (`from` is the lost node, `extra` is empty) |
| `onHandoffFinished(entity, to, committed)` | Source, on `CommitAck` or after `commitAckTimeoutUs` (`true`), or on abort or bounced `Commit` (`false`) |

`SimNode::handoff().stats()` (`HandoffStats`) counts started, committed, completed, aborted,
acquired and refused handoffs and records the latency from `Prepare` to `CommitAck`.

### Hysteresis

An entity is handed over only once it is `SimNodeConfig::handoffHysteresis` centimetres (default
200, 2 m) deep inside the other node's zone (`cyskalyr::depthInside`), so that one walking along a border does
not bounce between two nodes. At most `SimNodeConfig::maxHandoffsPerTick` (32) handoffs are started
per tick, which spreads the migration that follows a split.

### What the client sees

Nothing. It talks to the layer only and keeps its session, its replica and its prediction. The
replica's `authority` field changes value, the versions keep growing, no despawn is sent, and every
input is applied exactly once and in order.

## Dynamic split and merge

`DynamicSplitter` only decides; the layer applies the decision to the directory and the entities
then migrate through ordinary handoffs. It is disabled by default (`SplitConfig::enabled`). The
layer evaluates it every `ReplicationLayerConfig::splitterIntervalUs` (250 ms); nodes report their
load every `SimNodeConfig::loadReportIntervalUs` (250 ms).

| `SplitConfig` field | Default | Meaning |
|---------------------|---------|---------|
| `enabled` | false | Master switch |
| `splitEntityThreshold` | 2000 | Authoritative entities above which a node is overloaded |
| `splitTickTimeMs` | 0.0 | Reported tick time above which a node is overloaded; 0 ignores it |
| `mergeEntityThreshold` | 600 | Combined entities below which two halves are merged |
| `sustainUs` | 1 s | How long a condition must hold before acting |
| `cooldownUs` | 3 s | Minimum time between two changes of the directory |
| `minZoneExtent` | 5000.0 | A cut never leaves a zone thinner than this (cm, 50 m) |

**Split.** Among the nodes that reported a load, own a zone and have been overloaded for
`sustainUs`, the most populated is chosen (populations are counted in the layer's mirror, not taken
from the reports). If an idle node exists (`ReplicationLayer::idleNodes()`: registered, no zone),
the node's most populated zone is cut by `DynamicSplitter::medianCut`:

- the axis is the one along which the zone's entities are most spread out;
- the coordinate is midway between the two middle entities on that axis, so each half gets half of
  the population (**median cut**, not a geometric halving);
- the coordinate is clamped so that both halves are at least `minZoneExtent` thick; an axis along
  which the zone is too thin is skipped for the next one.

The upper half becomes a new zone on the idle node with the lowest id. Entities on the wrong side
of the new border are handed over by the node that holds them, `maxHandoffsPerTick` at a time.

**Merge.** A zone that has a `parent` on a different node is merged back when the two nodes
together simulate fewer than `mergeEntityThreshold` entities, the child's node owns no other zone,
the condition held for `sustainUs`, and the two boxes still form a box. The child's entities
migrate back and its node returns to the idle pool.

`ReplicationLayerCallbacks::onZonesChanged(decision)` reports each applied `SplitDecision`;
`ReplicationLayerStats::splits` / `merges` count them. The splitter never starts or stops
processes: it only uses nodes that are already registered and idle.

## Node loss

When the mesh session of a node closes, the layer:

- forgets the node in the splitter and in the ghost sets;
- cancels the handoffs it took part in (below);
- calls `ReplicationLayerCallbacks::onNodeLost(node)`.

Nothing is thrown away: the directory still assigns the node's zones to it, and its entities remain
in the layer's mirror with their last uploaded state, still replicated to the clients and still
recorded as simulated by the lost node (traffic for them is counted as `unroutable`). **Deciding
what to do next is the application's policy**, and the library gives it two calls:

```cpp
layer.callbacks.onNodeLost = [&](NodeId lost) {
    const NodeId survivor = chooseSurvivor(lost);                 // game policy
    layer.editZones([&](ZoneDirectory &zones) {                   // 1. the zones first
        for (const ZoneId zone : zones.zonesOf(lost)) {
            zones.assign(zone, survivor);
        }
    });
    (void)layer.adoptOrphans(lost, survivor);                     // 2. then the entities
};
```

`ReplicationLayer::adoptOrphans(lostNode, newNode)` hands every entity recorded as simulated by
`lostNode` to `newNode` and returns how many it handed over (0 when `lostNode` is still registered
or `newNode` is not). Each entity reaches the new node as the message that ends a handoff, so it
goes through the same `acquire` path and `SimNodeCallbacks::onEntityAcquired`; clients keep their
session and their replicas, and versions keep growing. Reassign the zones first: otherwise the new
node finds the entities in a zone that is not its own and tries to hand them over again.

What `adoptOrphans` restores is **the last state the lost node uploaded**. Whatever it simulated
after that upload is gone, and inputs routed to it in the meantime were not applied. For persistent
entities where that matters, reload them from the database instead; the lost node's lease must
expire before another node can acquire it (see
[ServerDatabasePersistence.md](ServerDatabasePersistence.md)). No lease token travels with an
adopted orphan (`extra` is empty).

If the same node reconnects with the same `nodeId` instead (call `SimNode::connect` again; nothing
reconnects automatically), the code lets it register again and resume uploading its entities from
full states, provided they were not adopted elsewhere meanwhile; the regression tests do not
exercise that path.

**Handoffs in flight when a node is lost.**

- *The source is lost.* The handoff is cancelled; the traffic held for it is dropped. The entity is
  still recorded as the lost node's, unless the layer had already processed its `Commit`.
- *The destination is lost before the source committed.* The layer sends the source a
  `PrepareNack` and keeps holding the entity's traffic; the source aborts, and its `Abort` makes
  the layer release what it held to the source, which kept the entity.
- *The destination is lost and the source's `Commit` reaches the layer afterwards.* The layer
  bounces the `Commit` to the source, which re-acquires the entity from the state it had released
  (`onEntityAcquired`, then `onHandoffFinished(…, false)`). The traffic the layer was holding for
  the entity is delivered to the source right after the bounced `Commit`, in order.
- *The layer forwarded the `Commit` before it noticed the loss.* The entity is recorded as the
  lost destination's and is recovered like any other orphan; the source reports the handoff
  finished after `commitAckTimeoutUs`.

When persistence is plugged in, the last three cases can leave the entity's lease with the lost
destination (the `preCommit` hook transferred it): the node that ends up simulating the entity has
no lease for it until that one expires and it calls `EntityLeaseKeeper::own` again.

The `ReplicationLayer` itself is a single process: if it stops, clients are disconnected and nodes
lose their only session. The library has no redundant layer.

## Costs and limits

- **Two hops.** Every input and client RPC goes client → layer → node, and every state change goes
  node → layer → client. The mesh session is a reliable ordered stream.
- **The layer sees everything.** It mirrors the whole world in one `EntityWorld` and runs the
  interest management and the snapshot encoding for every client. Splitting zones spreads the
  simulation load across nodes, not the replication load.
- **Handoff latency** is two round trips between nodes through the layer, plus the `preCommit` hook
  (a database write and a lease transfer when persistence is plugged in). The entity's inputs are
  held, not lost, during that time.
- **Zones are axis-aligned boxes**, at most 4096 of them, looked up by linear scan.
- **Entity size.** Mesh messages accept entities up to `maxEntitySize` (16 KiB) but an entity must
  still fit in one snapshot datagram to reach a client.
- **Recovery is from the last upload.** `adoptOrphans` restores what the lost node last uploaded,
  nothing newer, and choosing the survivor and reassigning the zones is the application's job.
- **One layer.** The `ReplicationLayer` is a single point of failure.
- **Clock.** The handoff retry delay and the context of a local `callCrossNode` use
  `monotonicNowUs()`, not the `now` given to `SimNode::tick`; pass `monotonicNowUs()` to `tick`.
- **Default codec only.** `SimNode` and `ReplicationLayer` use `defaultNetSerializer()`.
- **Trust.** Nodes are trusted peers of the layer. The layer checks that a node only describes
  entities it is the authority of and only speaks for itself in a handoff, not what it simulates.
- **Ghost traffic** grows with the number of entities within `margin` of a border; choose zone
  shapes and margins accordingly.
