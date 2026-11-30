# Peer-to-peer sessions and host migration

This document describes the peer-to-peer topology of `topology/PeerToPeer.h` (`PeerNode`) and the
`HostSession` facade of `topology/HostSession.h`: a listen-server whose host can change, authority
distributed per entity, and what happens, step by step, when the host disappears. It states the
rules the implementation follows (`src/topology/PeerToPeer.cpp`) and its limits. Background:
[Architecture.md](Architecture.md); message layouts: [WireProtocolOnCyTransport.md](WireProtocolOnCyTransport.md).

## Model

A P2P session is a listen-server. One `PeerNode` hosts: it creates a `ServerCore`. Every other
`PeerNode` creates a `ClientCore` connected to it. All of a node's traffic goes through one
`SessionBridge`.

The host's `ServerCore` is configured by `PeerNode` with:

- `fullRelevance = true` — every entity is replicated to every peer. This is what allows any peer
  to take over: each one holds a replica of the whole world.
- `allowClientAuthority = true` — peers send the state of the entities they have authority over.
- `maxClients`, `tickRate`, `bandwidth`, `snapshot` from `P2pConfig`.

| `P2pConfig` field | Default | Meaning |
|-------------------|---------|---------|
| `tickRate` | 60 | Tick rate announced to the peers |
| `maxPeers` | 16 | Participants in the session, host included |
| `maxSpawnsPerPeer` | 256 | Spawn requests the host accepts from one peer |
| `migrationTimeoutUs` | 3 s | How long a peer tries to reach an elected host before trying the next candidate |
| `bandwidth`, `snapshot` | defaults | Passed to the host's `ServerCore` |
| `bridge` | keepalive 50 ms, silence timeout 500 ms | Liveness of the sessions; the silence timeout is what bounds host loss detection |

### Roles

`PeerNode::role()` is one of `Role::None`, `Host`, `Joining`, `Peer`, `Migrating`. `ready()` is
true for `Host` and `Peer`; `isHost()` for `Host`.

```cpp
P2pConfig config;
auto created = PeerNode::create(backend, config);       // Result<std::unique_ptr<PeerNode>>
PeerNode &node = *created.value();
(void)node.listen(listenAddress);                       // every peer listens: any may become host
node.setAdvertisedAddress(publicAddress);               // how the other peers reach this one

node.callbacks.onSessionReady = [](NodeId local, bool isHost) { /* in the session */ };
node.callbacks.onHostMigrated = [](NodeId oldHost, NodeId newHost, bool localIsHost) { /* ... */ };
node.callbacks.onSessionLost  = [](ErrorCode reason) { /* no host can be reached */ };
// Called each time PeerNode creates a core: bind the RPC handlers there.
node.callbacks.onServerCreated = [](ServerCore &server) { /* server.rpc().bind(RpcKind::Server, ...) */ };
node.callbacks.onClientCreated = [](ClientCore &client) { /* client.rpc().bind(RpcKind::Client, ...) */ };

(void)node.host();                                      // or: node.join(hostPeerId, hostAddress)
// every tick:
node.tick(monotonicNowUs());
```

A `PeerNode` owns either a `ServerCore` (while it hosts) or a `ClientCore` (while it is a peer), and
replaces one by the other when it is elected host. RPC handlers are bound on a core's `rpc()`, so
they disappear with it. `P2pCallbacks::onServerCreated` and `onClientCreated` are called every time
a core is created — by `host()`, by `join()`, and at the promotion of a host migration — and are
the place to bind them. Set the callbacks before calling `host()` or `join()`, which create the
first core. At a migration `onServerCreated` runs before the promoted world is filled in and before
`onHostMigrated`. A peer that re-joins a new host keeps its `ClientCore`, so `onClientCreated` is
not called again for it.

`host()` makes the node host a new session as node 1. `join()` connects to a host; its join payload
is the advertised address. `leave()` closes every session and returns to `Role::None`; a host that
leaves is replaced exactly like one that crashed.

Reading the world is identical in every role: `entityCount()`, `forEachEntity(fn)`,
`getEntity(id, out)`, `hasAuthority(id)`. For an entity under local authority the state returned is
the local, freshest one.

## Per-entity authority

Each entity names two nodes (see `EntityData`): `owner` and `authority`. In a P2P session the
authority is the peer that simulates the entity; the host only relays it.

### Spawning

`PeerNode::spawn(data)` returns a request id; the outcome arrives through
`P2pCallbacks::onSpawnResult(requestId, entity)`, with an invalid id when refused.

- On the host the entity is created at once (the callback runs inside `spawn`), with the host as
  authority, and as owner unless `data.owner` names another node.
- On a peer a `SpawnRequest` is sent. The host forces `owner` and `authority` to the requesting
  peer — a peer only ever spawns what it owns and simulates — and allocates the id. It refuses when
  the peer reached `maxSpawnsPerPeer` or when `P2pCallbacks::allowSpawn` returns false.
- While not in `Role::Peer` (joining, migrating), a non-host `spawn` fails immediately through the
  callback.

`maxSpawnsPerPeer` counts accepted spawn requests since the peer joined that host; it is not
decremented when the entities are destroyed.

### Driving an entity: authority state and echo-as-ack

`PeerNode::setState(id, state)` sets the state of an entity under local authority
(`PermissionDenied` otherwise).

- On the host it writes the `EntityWorld` directly.
- On a peer it goes through `ClientCore::setAuthorityState`: the state is kept locally and sent in
  `AuthorityState` datagrams. The host applies a state only if the entity's `authority` is the
  sender's node; otherwise the state is dropped and counted in
  `ServerCore::rejectedAuthorityStates()` (it is not a violation: authority may just have moved
  while the datagram was in flight).

There is no acknowledgement message. The host replicates the entity to everyone, including the peer
that drives it; the peer compares the replica it receives back with its local state. As long as
they differ it sends the state again, immediately after a change and otherwise every
`ClientConfig::authorityResendUs` (100 ms). When the echo matches, the state is confirmed and the
peer goes quiet. Loss of a datagram in either direction is therefore repaired without any extra
protocol.

### Transferring authority

`PeerNode::requestAuthority(id)` asks for the authority over an entity (a player picks up a physics
object). The host arbitrates:

- already the authority: granted;
- `P2pCallbacks::allowAuthorityTransfer(requester, entity)` decides when it is set;
- otherwise the entity must carry `EntityFlags::TransferableAuthority`.

A grant changes `EntityData::authority` on the host; the change is replicated like any other field
and every node reports it through `P2pCallbacks::onAuthorityChanged(entity, old, new)`. The
`AuthorityResult` message carries the verdict but peers rely on the replicated field. A peer stops
driving an entity as soon as its replica names another authority.

`PeerNode::despawn(id)` destroys an entity under local authority (a `DespawnRequest` from a peer).

### A peer leaves

When a peer leaves or times out, the host removes it from the directory, takes over the authority
of every entity that peer simulated (their `owner` is unchanged) and calls
`P2pCallbacks::onPeerLeft`. The entities stay; the game decides what to keep.

## The peer directory and pre-connected sessions

The host maintains a directory of `PeerInfo { node, peer, address, joinOrder }` and broadcasts it
(`ControlMsg::PeerDirectory`, with the session epoch and the host's node id) each time a peer joins
or leaves. `joinOrder` is 0 for the first host and increases with every admission; it is never
reassigned.

When a peer receives the directory it opens a transport session with every participant whose
`joinOrder` is lower than its own and that it is not connected to yet. The later joiner of a pair
opens the session, so the two never connect at the same time. These sessions carry nothing but
keepalives; they exist so that whoever becomes host is already one message away.

`PeerNode::directory()` exposes the list; `onPeerJoined` / `onPeerLeft` report its changes.

## Host migration

```mermaid
sequenceDiagram
    participant H as Host
    participant B as Peer B (earliest joiner)
    participant C as Peer C
    Note over H: crashes or leaves
    Note over B,C: nothing received for peerTimeoutUs: the bridge drops the session
    Note over B: election picks B: promotes its replicas, becomes host
    Note over C: election picks B: re-joins B, keeping its replicas
    C->>B: JoinRequest (requested node = C's node id, advertised address)
    B-->>C: JoinAccept (the same node id), PeerDirectory
    C->>B: AuthorityState (entities C simulates, freshest state)
    C->>B: MigrationState (everything C holds, in chunks)
    B-->>C: MigrationResult (ids of every entity that exists now)
    Note over C: drops what is not listed, Role::Peer, onHostMigrated
    B-->>C: snapshots (new sequence, full states)
```

### 1. Detection

A peer learns that the host is gone when its bridge reports the session `Disconnected` (silence for
`P2pConfig::bridge.peerTimeoutUs`, or a transport error). The role becomes `Migrating`, the local
epoch is incremented, and `onPeerLeft` is called for the old host.

### 2. Deterministic election

Every peer holds the same directory. Each removes the old host and sorts the rest by `joinOrder`:
the candidate list is identical everywhere, and its first entry — the earliest joiner still
present — is the elected host. No vote and no message are needed.

### 3. Promotion (on the elected peer)

`becomeHost` turns the peer's view of the world into the authoritative world:

- every replica is adopted into a new `EntityWorld` under the same `NetEntityId`, with the local
  state for the entities this peer was driving;
- entities whose authority is not in the directory any more (the old host's) are taken over: their
  authority becomes the new host;
- each entity's version is raised by 2^20 (`kPromotionVersionJump` in `PeerToPeer.cpp`), which puts
  the new host's versions above anything a peer may still hold from the old host;
- the session tick resumes from the last server tick this peer received;
- the node ids and join orders of the survivors are reserved (`ServerCore::reserveNode`), and new
  ids will be allocated above every id used so far, the dead host's included;
- transport sessions that already exist become clients-to-be, and `JoinRequest`s that arrived
  before this peer noticed the loss (it keeps up to 64 of them) are served now;
- `onHostMigrated(oldHost, localNode, true)` is called.

### 4. Re-join (on the other peers)

The others keep their replicas and their transport sessions, reset the snapshot stream
(`SnapshotReceiver::resetStream`: sequence numbers and baselines restart, the next copy the new
host sends is accepted whatever its version) and send a `JoinRequest` asking for the node id they
already have. The host honours a requested id only when it reserved that id for that very `PeerId`.

Once joined, a peer:

1. re-sends the state of every entity it drives (the echo-as-ack loop restarts against the new
   host);
2. sends `BulkMsg::MigrationState`: everything it holds, in chunks of 128 entities, each with the
   version it had under the old host;
3. waits for `ControlMsg::MigrationResult`, the list of every entity that exists on the new host;
   it erases the replicas that are not listed, returns to `Role::Peer` and calls
   `onHostMigrated(oldHost, newHost, false)`.

While migrating, `hasAuthority` and `setState` keep working for the entities the peer was driving;
the states are sent as soon as the new host is joined.

### 5. Merge rules (new host, per entity of a `MigrationState`)

Messages whose epoch differs from the host's are ignored. For each entity:

1. If its `authority` names a node that is gone, the authority becomes the new host.
2. **Unknown to the host**: it is adopted (version + 2^20). This is an entity the old host created
   so late that this peer was among the few to hear of it.
3. **The sender has authority over it** (according to the host's copy): skipped; the sender's own
   entities arrive through the authority channel.
4. **Otherwise** the peer's copy replaces the host's only if all of these hold: the host promoted
   it from a replica, the host has authority over it in both copies, the peer's version under the
   old host is higher than the one the host promoted from, and the host has not modified the
   entity since. In other words: a fresher copy of something the old host simulated wins, as long
   as the new host has not started simulating it.

Nothing is reloaded, node ids are stable, entities simulated by the survivors never leave their
hands, and entities simulated by the old host continue from the freshest state a survivor held.

### 6. When the elected host cannot be reached

If the join to the elected peer fails, or the whole re-join (up to the `MigrationResult`) is not
completed within `migrationTimeoutUs`, the peer moves to the next candidate of its list (the epoch
is not incremented again). A peer that reaches
itself in the list becomes the host. When the list is exhausted `onSessionLost(Unavailable)` is
called and the role returns to `None`. If the host disappears while a node is still `Joining`,
`onSessionLost` is called with the reason and no election happens.

`PeerNode::epoch()` counts the migrations a node went through; a peer that joins later learns the
current epoch from the directory.

## HostSession

`HostSession` hides the topology from game code that only needs to tick the network, read the
world and write what it simulates:

| Factory | Wraps |
|---------|-------|
| `HostSession::startServer(backend, config, listenAddress, bridgeOptions)` | `GameServer` |
| `HostSession::connectClient(backend, server, serverAddress, joinPayload, config, bridgeOptions)` | `GameClient` |
| `HostSession::hostPeerSession(backend, config, listenAddress, advertisedAddress)` | `PeerNode` hosting |
| `HostSession::joinPeerSession(backend, host, hostAddress, config, listenAddress, advertisedAddress)` | `PeerNode` joining |

`tick(now, simulate)`, `ready()`, `isSessionAuthority()` (the dedicated server, or the *current*
P2P host — it can change), `localNode()`, `sessionTick()`, `entityCount()`, `forEachEntity()`,
`getEntity()`, `hasAuthority()` and `setState()` behave the same on all of them. On a dedicated
server `simulate` runs between intake and replication; elsewhere it runs after the network step.
Topology-specific features stay reachable through `server()`, `client()` and `peer()`.

On `Topology::Client`, `setState()` uses the client-authority channel: it only succeeds for an
entity whose `authority` is the client's node, and the server must have been started with
`ServerConfig::allowClientAuthority` (false by default), otherwise it treats the datagrams as
violations.

```cpp
void play(HostSession &session, NetEntityId id, TimeUs now) {
    EntityData current;
    if (session.getEntity(id, current) && session.hasAuthority(id)) {
        current.state.position.x += 1.0;
        (void)session.setState(id, current.state);
    }
    session.tick(now);
}
```

## Limits

- **Full relevance, co-op sized sessions.** Every peer replicates every entity; there is no
  interest management in P2P. `maxPeers` defaults to 16.
- **State may step back slightly.** Entities the old host simulated resume from the freshest
  replica among the survivors, which is at best the last snapshot that got through.
- **An entity destroyed at the last instant may survive.** If the old host destroyed an entity just
  before dying and a survivor had not yet applied the despawn, that survivor reports the entity in
  its `MigrationState` and the new host adopts it (merge rule 2 cannot tell it from a late spawn).
  Conversely, an entity spawned at the last instant that no survivor received is lost.
- **In-flight requests are lost.** Spawn, despawn and authority requests and RPCs addressed to the
  old host are not replayed. `despawn()` and `requestAuthority()` return `Disconnected` while
  migrating.
- **The cores are recreated.** The elected peer destroys its `ClientCore` and creates a
  `ServerCore`; nothing bound on the old core carries over. Bind RPC handlers from
  `onServerCreated` / `onClientCreated` (above) rather than once at start-up. `PeerNode` owns the
  join, leave, control and bulk callbacks of its cores; do not replace them. The `HostSession`
  factories call `host()` or `join()` themselves, before the game can set `P2pCallbacks`: with
  them, bind on `peer()->server()` or `peer()->client()` right after the factory returns, and set
  the two callbacks for the cores created later.
- **Migration state is rate limited.** `MigrationState` chunks travel on the `Bulk` stream, which
  the host charges to `ServerConfig::bulkLimit` (100 messages per second, a burst of 1000; `P2pConfig`
  does not expose it). A peer sends all its chunks of 128 entities at once: a world beyond roughly
  a hundred thousand entities would have its last chunks refused, and the peer would then never
  receive its `MigrationResult` and fall back to the next candidate. P2P sessions are far smaller.
- **A partition splits the session.** Peers that cannot reach the elected host fall back to the
  next candidate and may end up hosting their own session. Nothing reconciles two halves afterwards.
- **Trust.** The model is cooperative: a peer is believed about the entities it has authority over,
  and the new host adopts what `MigrationState` messages describe after format checks only. It is
  not an anti-cheat architecture; use a dedicated server for that.
- **Every participant is a `PeerNode`.** The host expects the join payload to be an advertised
  address (one `str`); a plain `GameClient` joining with an empty payload is refused.
- **Default codec only.** `PeerNode` uses `defaultNetSerializer()`.
