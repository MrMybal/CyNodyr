# Interest management in large world coordinates

This document explains how CyNodyr decides which entities a client receives and how often: the
large world coordinate types (`core/Types.h`), the sparse-grid `InterestGraph`
(`replication/InterestGraph.h`), the way `ServerCore` turns relevance into per-entity pacing inside
`SnapshotSender`, and the `BandwidthBudget` (`transport/BandwidthBudget.h`) that bounds what is
sent. It applies unchanged to a dedicated server and to the client-facing side of a
`ReplicationLayer`; P2P sessions bypass it (`fullRelevance`). See [Architecture.md](Architecture.md)
for the context and [WireProtocolOnCyTransport.md](WireProtocolOnCyTransport.md) for the packet
formats.

## Large world coordinates (LWC)

Positions are `double` triples everywhere, from the simulation to the wire to the client:

| Type | Meaning |
|------|---------|
| `Vec3d` / `WorldPos` | Absolute world position or displacement, three `double`s |
| `Vec3f` | Three `float`s: velocities, and offsets inside a sector |
| `SectorCoord` | Integer coordinates (`int32` x, y, z) of a cubic world sector |
| `Aabb3d` | Axis-aligned box, `min` inclusive and `max` exclusive |

`EntityState::position` is a `WorldPos`; `EntityState::velocity` is a `Vec3f` and
`EntityState::rotation` a `Quat` (floats are enough for quantities that stay small). Positions are
never quantised: the snapshot codec sends each coordinate as the XOR of its bit pattern with the
acknowledged baseline, which is lossless and costs only a few bytes for a small move, however far
from the origin the entity is.

Renderers and physics engines usually want a sector plus a small local offset. The helpers convert
both ways; `sectorSize` defaults to `kDefaultSectorSize` (1024.0 metres):

```cpp
const WorldPos p{1.0e7 + 12.5, 3.0, -1.0e7 + 700.25};
const SectorCoord sector = sectorOf(p);           // floor(p / sectorSize) per axis
const Vec3f local = localInSector(p);             // offset inside the sector, as floats
const WorldPos origin = sectorOrigin(sector);     // sector * sectorSize
const WorldPos back = worldFromSector(sector, local);
```

`localInSector()` stays precise because the offset is always below `sectorSize`. The round trip
through `Vec3f` is limited by float precision at that magnitude; keep the `WorldPos` when exactness
matters. `Aabb3d` offers `contains`, `center`, `size`, `expanded`, `intersects`, `distanceTo` and
`depthInside`; because `max` is exclusive, two boxes that share a face never both contain a point
(this is what zones of a server mesh rely on).

## InterestGraph

`InterestGraph` answers one question: *which entities matter to an observer at this position, and
at what refresh rate?*

```cpp
struct Observer  { WorldPos position; std::uint32_t layerMask{0xFFFFFFFFu}; double rangeScale{1.0}; };
struct Relevance { NetEntityId id; double distance; double hz; };

InterestGraph graph(config);                 // InterestConfig
graph.syncFrom(world);                       // mirror an EntityWorld
std::vector<Relevance> out;
graph.query(observer, out);                  // appends, unordered
```

### Sparse grid

Entities are stored in a hash map of cells keyed by three 64-bit integers
(`floor(position / cellSize)` per axis). Only occupied cells exist, so the cost depends on where
entities are, not on the size of the world: clusters ten thousand kilometres apart cost the same as
clusters side by side. The cell edge is `InterestConfig::cellSize`; when it is 0 the graph uses a
quarter of `range × leaveHysteresis`, with a floor of 1 metre.

Each cell stores, contiguously, what a query needs about its entities: id, position and layer
mask. A query therefore reads the cells it visits and nothing else; it does no per-entity lookup.
(`upsert` keeps that copy current, including when an entity moves inside its cell.)

`query()` visits the cells that intersect the cube of half-side `range × rangeScale ×
leaveHysteresis` around the observer. When that cube spans more cells than are occupied in the
whole graph, it walks the occupied cells instead. Each candidate is then tested by exact Euclidean
distance in three dimensions. An observer whose `rangeScale` is zero or negative has no viewpoint:
it gets the `AlwaysRelevant` entities and nothing spatial, not even an entity standing exactly at
its position.

`upsert()`, `remove()` and `clear()` maintain the graph directly; `syncFrom(world)` makes it mirror
an `EntityWorld` (position, `layerMask`, and the `AlwaysRelevant` flag of each entity), removing
the entries whose entity is gone. `ServerCore::replicate()` calls it every tick.

### Rate tiers

`InterestConfig::tiers` maps distance bands to refresh rates. The default:

| Up to (metres) | Refresh rate (Hz) |
|----------------|-------------------|
| 60 | 60 |
| 200 | 30 |
| 600 | 10 |
| 1500 | 4 |
| 4000 | 1 |

The tiers are sorted by distance at construction; the last tier's distance is the relevance range
(`range()`). `rateAt(distance, rangeScale)` returns the rate of the first tier whose
`maxDistance × rangeScale` is at least `distance`, and 0 beyond the range. An empty tier list is
replaced by a single tier `{1000.0, 30.0}`. `Observer::rangeScale` scales every tier distance for
one observer (a scope, a vehicle, a spectator).

### Relevance layers

An entity is considered for an observer only when
`(entity.layerMask & observer.layerMask) != 0`. `EntityData::layerMask` defaults to 1 and
`Observer::layerMask` to all bits, so by default everything is visible to everyone. Layers hide
whole groups (teams, instances, dimensions) and apply to `AlwaysRelevant` entities too.

### Hysteresis

An entity between `range` and `range × leaveHysteresis` (default 1.10) is reported with `hz == 0`.
That value marks the hysteresis band: the entity stays relevant only for a receiver that already
knows it, so one hovering at the edge of the range does not flicker in and out. A value below 1.0
is raised to 1.0.

### AlwaysRelevant

Entities flagged `EntityFlags::AlwaysRelevant` are kept in a separate list, outside the grid, and
are reported to every observer that shares a layer with them, whatever the distance. Their rate is
the tier rate at their distance, or `minRate()` (the slowest tier) beyond the range.

## From relevance to pacing

`ServerCore` owns one `InterestGraph` and, per client, one `SnapshotSender` and one
`BandwidthBudget`.

### The client's view

- `ServerCore::setView(peer, position, layerMask)` fixes the observer position.
- `ServerCore::setViewEntity(peer, entity, layerMask)` makes the view follow an entity (typically
  the avatar the client owns); the position is read from the world at each refresh.
- A client without a view is queried with `rangeScale` 0: it only receives `AlwaysRelevant`
  entities.

The relevant set of a client is recomputed when it joins and then every
`ServerConfig::interestRefreshTicks` ticks (default 4). Clients are staggered so that they do not
all refresh on the same tick. Between two refreshes the set and the rates are unchanged.

`ServerCore` adjusts the rates the graph returns:

- no rate exceeds `ServerConfig::tickRate`;
- **owner boost**: an entity whose `owner` is the client is always refreshed at the full tick rate,
  whatever its distance — a client's own avatar is what its prediction reconciles against.

With `ServerConfig::fullRelevance` the graph is not used at all: every entity is relevant to every
client at the tick rate.

### `SnapshotSender::setRelevant`

The refreshed list is handed to `setRelevant(relevant, fallbackHz)`, with `fallbackHz` equal to the
graph's `minRate()`:

- an entity not yet known to the client is started only when its `hz` is above 0 (the hysteresis
  band never starts a replication);
- a known entity in the hysteresis band keeps being refreshed at `fallbackHz`;
- a known entity absent from the list is despawned on the client (if it was ever sent).

### Accumulators and priority

Each tracked entity has an accumulator that expresses "how many refreshes are owed":

1. `beginTick(dt)` adds `hz × dt` to every accumulator. A new record starts at 1.0, so a newly
   relevant entity is due at once.
2. When a packet is built, an entity is a candidate if its current version differs from the version
   the client acknowledged, it is not already on its way (same version sent less than the resend
   delay ago), and its accumulator is at least 1.0.
3. Candidates are sorted by `accumulator × NetEntity::priority` (ties by id) and written in that
   order while they fit.
4. A candidate that is written has its accumulator reset to 0. One that did not fit keeps its
   accumulator, which keeps growing.

Step 4 is the **anti-starvation** rule: under a tight budget a distant, low-rate entity is delayed,
but its priority rises every tick it waits until it overtakes the nearer ones. `NetEntity::priority`
(default 1.0) lets the game weight an entity permanently.

An entity whose current version is already acknowledged is idle: its accumulator is capped at 1.0
so that its next change goes out immediately rather than after a full period.

The resend delay is set by `ServerCore` every tick from the round-trip time (the larger of the
transport's `LinkMetrics::rttMs` and the value the client reports): 1.5 × RTT plus two tick
periods, clamped between 60 ms and 1.5 s; 100 ms when no RTT is known. A packet reported lost by
the acknowledgements makes its content due again without waiting for that delay.

### Building packets inside the budget

Per client and per tick, `ServerCore::replicate()` does the following, at most
`ServerConfig::maxPacketsPerTick` times (default 2):

1. `mtu = min(SessionBridge::maxDatagramSize(peer), ServerConfig::maxSnapshotBytes)` (default 1200).
2. Stop unless the budget holds at least
   `packetOverheadBytes + min(mtu, minPacketFillBytes)` bytes (defaults 48 and 400).
3. `maxBytes = min(mtu, available − packetOverheadBytes)`; build a packet of at most `maxBytes`,
   with `mtu` as the hard maximum.
4. Send it and charge `packet size + packetOverheadBytes` to the budget.

`minPacketFillBytes` batches updates under a tight budget: instead of spending the budget on many
small packets that are mostly headers, the sender waits until a reasonably full packet can be
built. With a comfortable budget the bucket is always above the threshold and nothing is delayed.

Inside `SnapshotSender::buildPacket` the despawns go first (they are small and free memory on the
client), then the candidates by priority. A candidate that does not fit in the remaining space is
skipped and the next one is tried; after four candidates failed to fit the packet is closed.

**Letting the budget accumulate.** There is one exception to "skip what does not fit": when the
*most urgent* candidate does not fit in what the budget allows now (`maxBytes`) but would fit in a
full datagram (`hardMaxBytes`), `buildPacket` sends nothing at all and returns `false`. Otherwise a
large, urgent entity could be starved forever by a stream of small ones that always fit the
leftover budget. By not spending, the bucket fills until the urgent entity fits.

A multicast RPC that targets an entity follows the same interest set:
`ServerCore::sendMulticastRpc` only reaches the clients whose sender currently tracks that entity.

## BandwidthBudget

`BandwidthBudget` is a byte bucket per session. `update(metrics, now)` recomputes the refill rate
from `cytransport::LinkMetrics`, then refills for the time elapsed:

1. Start from `BandwidthConfig::maxBps`.
2. If the transport reports `estimatedBandwidthBps > 0`, cap the rate at
   `estimatedBandwidthBps × linkShare`.
3. If `packetLossRatio` is above `lossBackoffStart`, multiply the rate by a factor interpolated
   linearly from 1.0 at `lossBackoffStart` down to `lossBackoffFactor` at 100 % loss.
4. Never go below `minBps`.
5. The bucket capacity is `rate / 8 × burstSeconds` bytes, with a floor of `minBurstBytes`.

| `BandwidthConfig` field | Default | Meaning |
|-------------------------|---------|---------|
| `maxBps` | 512000 | Ceiling the game grants one session, bits per second |
| `minBps` | 32000 | Floor; the budget never throttles below it |
| `linkShare` | 0.75 | Fraction of the transport's bandwidth estimate CyNodyr may use |
| `burstSeconds` | 0.10 | Bucket capacity, as seconds of the current rate |
| `minBurstBytes` | 1400 | Capacity floor, so that one full datagram always fits eventually |
| `lossBackoffStart` | 0.20 | Loss ratio above which the rate is reduced |
| `lossBackoffFactor` | 0.5 | Rate multiplier at 100 % loss |

`available()` is what may be sent now; `consume(bytes)` charges a packet and may take the bucket
slightly negative, so that a packet is never split. `currentBps()` is exposed per client as
`ClientStats::currentBps`. Setting `minBps` equal to `maxBps` gives a fixed rate regardless of what
the transport estimates. The budget covers snapshot datagrams only; RPCs and control messages are
not charged to it.

## Configuration example

```cpp
ServerConfig config;
config.tickRate = 60;
config.interest.tiers = {{50.0, 60.0}, {150.0, 20.0}, {400.0, 5.0}, {1000.0, 1.0}};
config.interest.leaveHysteresis = 1.10;
config.interestRefreshTicks = 4;
config.bandwidth.maxBps = 96'000;          // per client
config.bandwidth.minBps = 96'000;          // fixed rate: ignore the transport's estimate
config.maxSnapshotBytes = 1200;

auto server = GameServer::create(backend, config);
ServerCore &core = server.value()->core();
core.callbacks.onClientJoined = [&](const PeerId &peer, NodeId node) {
    const NetEntityId avatar = spawnAvatarFor(node);          // game code
    core.setViewEntity(peer, avatar, /*layerMask*/ 1u);
};

// A global object every client must know about:
EntityData gameState;
gameState.flags = EntityFlags::AlwaysRelevant;
core.world().spawn(gameState);
```

Useful observers: `ServerCore::trackedCount(peer)` (entities currently replicated to a client),
`ServerCore::synchronized(peer)` (the client acknowledged the current version of everything
relevant to it), `ServerCore::statsOf(peer)` (`ClientStats`), and
`InterestGraph::size()` / `cellCount()`.

## Limits

- Relevance is a sphere around one point per client, plus layers. There is no frustum, occlusion
  or line-of-sight test.
- The grid has one cell size. Very different densities in one world share it.
- The relevant set is refreshed every `interestRefreshTicks` ticks, not every tick: an entity
  entering the range can wait that long before its first update is scheduled.
- An entity update must fit in a single snapshot datagram. There is no fragmentation: an entity
  whose delta exceeds the datagram size is skipped on every packet and never reaches the client.
  Keep `EntityState::payload` well under `ServerConfig::maxSnapshotBytes`.
- `fullRelevance` disables distance filtering and rate tiers; it is meant for small sessions.
- The budget limits bytes, not entity count: with many relevant entities and a small budget, the
  effective rate of far entities drops below their tier rate (they are delayed, not dropped).
