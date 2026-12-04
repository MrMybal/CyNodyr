# CyNodyr — validation

What is tested, how to run it, and a reference run. CyNodyr 0.2.4 (on CySkalyr 0.12.0 and CySokl 0.3.1), 2026-12-04.
The measurement table is the 0.2.0 reference run on CySkalyr 0.8.0 (see the 0.2.1 section).
Positions are in centimetres (+Z up) since 0.2.0; the figures below give metres where it helps.

## How to run

```sh
python scripts/validate.py --repeat 3 --measure
```

configures and builds everything with warnings as errors, runs the six regression suites (three
times with `--repeat 3`), runs the four examples on both transports, installs into `build/install`,
builds and runs `tests/package` against the installed package only, and prints the measurements.
The same steps by hand are in the [README](../README.md).

Every networked test is registered twice, once on `CyTransport::Loopback` and once on
`CyTransport::Udp` (real sockets on 127.0.0.1, encrypted sessions), and both ends of each simulated
client link apply a `cytransport::NetworkSimConfig`. Tests run in real time: the simulated latency
is real waiting. The six suites hold 47 test cases.

## What the suites prove

| Suite | Network | What must hold |
| --- | --- | --- |
| `Contracts` (17 tests) | 120 ms ping, 8 % loss, 20 ms jitter for clock sync; lighter links for the bridge | CySkalyr linked as built (`linkedVersion() == kCySkalyrVersion`, same CySokl) and strict floating point in CySkalyr, in CyNodyr's library and in the test (no contraction, no fast-math); XXH64 against reference vectors; codec round trips and every malformed input rejected without reading out of bounds; LWC precision at 10^9 cm (10^4 km), sectors of 2^16 cm, half-open zones; rate limiter; bandwidth budget follows `LinkMetrics`; `SessionBridge`: connect, datagrams on every channel, framed messages on the four streams up to 150 kB in order, foreign application refused, silent peer detected within the timeout; `ClockSync` within 15 ms of the true offset. |
| `ClientServerNetSimRegression` | 120 ms ping, 8 % loss, 20 ms jitter | Unit: a receiver that lost its delta baseline, and whose request for a full state is itself lost once, still converges, and the sender never believes an undecodable packet was applied. Networked: 1 server + 8 clients (+ 1 refused at admission). Every replica equals the server's entity bit for bit once the world rests; a client holds only what is relevant to it (two clusters 10^9 cm apart, relevance layers, despawns, an entity leaving every interest set); millimetre motion at 10^9 cm survives the wire; bytes sent per client stay within the 96 kbit/s budget while the budget is the binding constraint; near entities refresh ~40 times more often than far ones, which are not starved; owner-only RPC enforced, handler validation, interest-filtered multicast; a flooding client executes at most its rate limit and is kicked, the others are untouched. |
| `PredictionRollbackRewindRegression` | 150 ms ping, 10 % loss, 10 ms jitter | Unit contracts of `PredictionBuffer`, `InterpolationBuffer`, `RewindHistory`. Networked: 320 inputs, none lost; three forced divergences produce exactly three corrections, never another; the predicted state ends bit-identical to the server's; every hitscan shot is judged against the target rewound to within 10⁻⁴ cm of where the client saw it (a hit), whereas judged against the present it would miss. |
| `P2pHostMigrationRegression` | 120 ms ping, 8 % loss, 20 ms jitter | 4 peers; authority transfer of a crate, refusal for a non-transferable entity. The host is killed abruptly, twice (and a fifth peer joins in between): every survivor elects the same successor (earliest joiner), node ids are kept, the entity set is identical before and after (none lost, none duplicated), peer-simulated entities end bit-identical to what their owner simulates. `HostSession`: the same game function runs on a dedicated server, a client, a P2P host and a P2P peer. |
| `ServerMeshingRegression` | client links: 120 ms ping, 8 % loss, 20 ms jitter; mesh links clean | Unit contracts of `ZoneDirectory`, `GhostManager`, `AuthorityHandoff` (refusal, timeout, failed durable step, commit, a commit returned to its sender when the destination vanished, a refusal arriving during the durable step), `DynamicSplitter`. Mesh of 1 layer + 3 SimNodes + 2 clients: a ghost appears on the neighbour before the border; players on two nodes shoot each other across it; the crossing hands authority over with 150 of 150 inputs applied exactly once, every shot landing exactly once, no despawn, versions only growing, the client still connected; a 300-entity spike splits the zone at the median onto the idle node, then the zone is merged back; finally a SimNode is killed and `adoptOrphans` hands its entities to a survivor, on which the client keeps playing with the same session. On every tick of the test no entity is simulated by two nodes and the number of simulated entities never exceeds the number that exist. |
| `DatabasePersistenceRegression` (12 tests) | — (the mesh test runs on both transports) | The `IDatabaseBackend` contract on both built-in backends; two servers cannot duplicate an item, 8 threads × 200 read-modify-write lose no update; a trade is all-or-nothing including when the database fails mid-way; 250 operations on a 3 ms database never take more than a fraction of a millisecond of any tick; 1201 dirty marks become ~170 writes, survive an outage, and a guarded write is rejected once its lease moved; a node whose lease expired cannot overwrite the new owner; renewing a lease does not make the saves already queued fail; `WalFileDb` recovers every value and version after a crash, drops a torn or corrupted last transaction entirely, compacts, ignores a half-written snapshot, refuses a corrupt one; a mesh handoff fails cleanly while the database is down (the entity stays, twice) then transfers the lease atomically, after which the old node's write is rejected. |

## Reference run

Windows 10 x64, MSVC 19.40 (`/W4 /WX /permissive-`), Release, AMD Ryzen 9 7900X.

- Build: no warning.
- `ctest`: 6 of 6 suites passed, three consecutive times on the released code; about 95 s per
  pass. The build that preceded the last round of fixes had also passed five consecutive times
  per suite, and the P2P suite 25 consecutive times on Udp.
- Examples: all four exit 0 on Loopback, and the three networked ones on Udp.
- Install + `tests/package`: `find_package(CyNodyr CONFIG REQUIRED)` resolves, the consumer links
  `CyNodyr::CyNodyr` and replicates an entity.

Figures printed by the tests during that run (they vary from run to run and with the machine):

| | Loopback | Udp |
| --- | --- | --- |
| Clock offset error under 120 ms ping + jitter | 0.0 ms | 3.3 ms |
| Host loss: successor elected after | immediately (session closed) | 420–500 ms (silence timeout of 400 ms) |
| Host loss: every survivor back in the session after | 280–530 ms | 800–1220 ms (worst of 50 migrations) |
| Border handoff, 60 Hz loop (Prepare to CommitAck) | 67–100 ms | 133 ms |
| Border handoff with database flush + lease transfer | 117–133 ms | 167 ms |

The handoff figures above are dominated by the 60 Hz loop of the test (eight message hops, each
waiting for the next tick of its receiver), not by the protocol: see the measurement below.

## Measurements

`CyNodyrMeasurements`, same machine, single-threaded. They are printed, never asserted.

| Measurement | Result |
| --- | --- |
| `InterestGraph`, 50 000 entities over 20 × 20 km at 10^9 cm, 500 observers, a quarter of the world moving each tick | sync 5.6 ms per tick; one query 51 µs (6 171 relevant entities per observer); all 500 queries 26 ms |
| Snapshot codec, 2 000 entities with a 32-byte payload | full state 78.5 B/entity; delta (position, velocity, one payload byte changed) 31.3 B/entity; 2.2 ms to encode, decode and acknowledge all of it |
| Authority handoff, 200 entities at once, loopback UDP, 2 kHz loop | 3.0 ms mean, 3.2 ms worst; with database flush and lease transfer 3.7 ms mean, 4.0 ms worst |
| `InMemoryDb` | 3.4 M put/s, 8.0 M get/s, 2.0 M two-record transactions/s |
| `WalFileDb`, `Sync::None` | 1.1 M put/s, 0.57 M transactions/s |
| `WalFileDb`, `Sync::Flush` (default) | 0.23 M put/s, 0.20 M transactions/s; compaction of a 10 MiB log 3 ms; reopen from snapshot 3.5 ms |
| `AsyncDbService` | 0.29 µs per request on the tick thread; 1.2 M operations/s end to end |
| Write-behind | 600 000 dirty marks (0.14 µs each) → 1 000 database writes |

Reading the interest figure honestly: that scenario is deliberately dense (each observer sees
12 % of a 50 000-entity world). `ServerCore` refreshes each client's interest every
`interestRefreshTicks` (4) ticks, staggered, so a tick pays the sync plus a quarter of the queries:
about 13 ms here, most of a 16.7 ms tick, on one thread. The query cost is proportional to the
number of relevant entities (about 10 ns each); with a few hundred relevant entities per client it
is a few microseconds. A server that really has 500 clients in such density must lower the
interest range, raise `interestRefreshTicks`, or spread the load over SimNodes — which is what the
mesh is for. `syncFrom` visits every entity every tick; an incremental sync driven by a dirty list
is the obvious next optimisation and is not done.

## Not covered

- Platforms other than Windows x64 / MSVC: not built or run for this release.
- `Sync::Full` durability is exercised for correctness, not against a real power loss.
- No fuzzing campaign beyond the malformed-input cases in `Contracts`; no AddressSanitizer run was
  recorded for this release (`CYNODYR_SANITIZE_ADDRESS` exists).
- Failure of the ReplicationLayer itself. The loss of a SimNode is tested for the idle case
  only (no handoff in flight towards it at that instant); the handoff state machine's reaction
  to a lost destination is tested at unit level, not through a real mesh.
- Sessions longer than a few minutes, and scale beyond the scenarios above (8 clients, 5 peers,
  3 SimNodes, 300 migrating entities).
- `CyTransport::Tls`: CyNodyr uses the contract only, but no test ran on that backend.
- A machine under load. The tests run in real time. With half of the logical cores busy (12 busy
  processes on 24), every suite passes, except one failure of the P2P host-crash test out of
  about 18 runs: a survivor other than the expected successor also reported itself host
  (`P2pHostMigrationRegression.cpp:343` and `:346`). It was not reproduced in 28 runs of that test
  alone and is not explained yet. With every core busy, timing bounds give way as well (bandwidth
  used below half the budget, RTT outside 80 to 220 ms, a slow-database deadline, P2P convergence).

## Migration to CySkalyr (0.2.0)

CyNodyr's own maths were replaced by CySkalyr's, and the tests, examples and measurements moved to
centimetres and +Z up. Nothing was regenerated: CyNodyr stores no reference digest or replay.

- Before the convention changed, the type migration alone (same values in metres) passed the six
  suites: no behaviour change.
- After it, `validate.py --repeat 3 --measure` passed: 6 of 6 suites three times (about 95 s per
  pass), the examples on both transports (the prediction demo still ends with server and client
  bit-identical), install, `tests/package` (`CyNodyr 0.2.0 on CyTransport: entity replicated`), no
  warning under `/W4 /WX`.
- The measurements stayed within run-to-run noise of 0.1.0 (table above). The XOR delta of a
  position costs the same in centimetres: 31.3 B/entity against 31.2.
- Bits that changed, with no stored reference depending on them: `nlerp` (another formula,
  ≤ 1.8·10⁻⁷ per component), the entry distance of the rewind ray (last bits; hit or miss
  unchanged on 200 000 probes), and the random and trigonometric sequences of the tests
  (`cysokl::Pcg32` and `cyskalyr::sin`/`cos` instead of `<random>` and the C library: the same on
  every platform now).

## Rebuilt on CySkalyr 0.10.0 (0.2.1)

CySkalyr 0.10.0 (commit cb58923) changes the results of two functions born in 0.9.0,
`transformed(WorldRigidTransform, Aabb)` and `transformPoint(WorldRigidTransform, DVec3)`, and
rewrites the compound operators of `Vec2`/`Vec3` component by component (same values). CyNodyr
calls none of the first two. CyKive 0.4.0 is in its prefix but not linked: `CyNodyr::CyKiveCodec`
is off and has no source in this release. No source change in CyNodyr; the version moves to 0.2.1
so that the installed package says which CySkalyr it was validated against.

- `validate.py --repeat 3 --measure` from an empty build directory: 6 of 6 suites three times,
  the examples on both transports, install, `tests/package`, no warning under `/W4 /WX`. A first
  attempt failed once in its second pass, `DatabasePersistenceRegression.cpp:276`
  (`worstTickMs < 5.0`: 17.8 ms, with a backend call of 95 ms for a 3 ms sleep) on a machine at
  77 % CPU from other work. That test does not use CySkalyr; the next three passes were green.
- Nothing deterministic moved: snapshot sizes are byte-for-byte those of 0.2.0 (full state
  157 048 bytes in 134 packets, delta 62 588 bytes in 53 packets), the meshing and database demos
  print the same lines, and the prediction demo still ends with server and client bit-identical.
  Its final `x` (1521.076411 to 1521.076484 cm over 12 runs) depends on the input at which the
  knock-back lands in real time, which already varied between runs of 0.2.0; not on the library.
- The timings of that run were about twice those of the table, the database ones included,
  because of the load; they were not taken as a new reference.
- Prefixes reinstalled from scratch: `build/install` emptied, then installed and checked by
  `tests/package` (`CyNodyr 0.2.1 on CyTransport: entity replicated`).

## CyTransport installed with CyNodyr (0.2.2)

The 0.2.1 prefix could not be found by a consumer: `CyNodyrConfig.cmake` asks for CyTransport,
which was only in its own checkout (`<cytransport-prefix>`, outside the Cyngine
tree). `tests/package` did not see it because `validate.py` handed it that CyTransport prefix
too. CyTransport cannot leave the requirements: CyNodyr's public headers use
`cytransport::ITransportBackend`, `LinkMetrics`, `StreamPriority`, `TransportError` and `PeerId`.

- `build.py --install` builds CyTransport from its source checkout (0.1.1, commit a685a9d) into
  `build/deps/cytransport` with Loopback, Udp and Channels, installs it into CyNodyr's prefix, and
  builds CyNodyr against that copy (`CyTransport_DIR` passed explicitly).
- `CyNodyrConfig.cmake` looks for CyTransport in its own prefix after the consumer's paths.
- `tests/package` is configured from scratch with CyNodyr's prefix and the CySkalyr and CySokl
  prefixes only, without the package registries, and `validate.py` fails unless the CyTransport
  it found is the one in CyNodyr's prefix.
- A consumer outside the repository, given only those three prefixes, found the package and ran.

## Rebuilt on CySkalyr 0.11.1, CySokl 0.3.1 and CyInsightLib 0.1.1 (0.2.3)

No library source change. CyNodyr is built against CySkalyr 0.11.1 (commit 24ba251), CySokl 0.3.1
(commit b9a4545) and CyTransport 0.1.2 (commit 4534c80, built from source into CyNodyr's prefix).
The optional trace pins CyInsightLib 0.1.1 (`v0.1.1`, commit bc84472). CyKive 0.4.1 is in its
prefix but not linked: `CyNodyr::CyKiveCodec` is off and has no source in this release.

- `validate.py --repeat 3 --measure` from an empty build directory: 7 of 7 tests three times, the
  examples on both transports, install, `tests/package` (`CyNodyr 0.2.3 on CyTransport: entity
  replicated`), no warning under `/W4 /WX`.
- `validate.py --trace --build-dir build/trace --prefix build/install-trace` from an empty build
  directory: 8 of 8 tests (`TraceIntegration` included), the examples, install, and `tests/package`
  against the traced prefix, which finds CyInsightLib 0.1.1 and CyTransport in that prefix.
- Nothing deterministic moved: full state 157 048 bytes in 134 packets, delta 62 588 bytes in 53
  packets, as in 0.2.0; the prediction demo still ends with server and client bit-identical.
- Prefixes reinstalled from scratch: `build/install` and `build/install-trace` emptied first.

## Rebuilt on CySkalyr 0.12.0 (0.2.4)

CySkalyr 0.12.0 (commit a1414a4) changes no result of 0.11: it adds `Vec3A`, `Vec3Wide` and
`Mat3Wide`, which CyNodyr does not use, and makes `overlaps` / `overlapsInterior` of f32 boxes
branch-free with the same answers; CyNodyr's boxes are `DAabb` (f64), whose code is unchanged. No
source change in CyNodyr; the version moves to 0.2.4 so that the installed package says which
CySkalyr it was validated against. CySokl 0.3.1, CyTransport 0.1.2 and CyInsightLib 0.1.1 as 0.2.3.

- `validate.py --repeat 3 --measure` from an empty build directory: 7 of 7 tests three times, the
  examples on both transports, install, `tests/package` (`CyNodyr 0.2.4 on CyTransport: entity
  replicated`), no warning under `/W4 /WX`.
- `validate.py --trace --build-dir build/trace --prefix build/install-trace` from an empty build
  directory: 8 of 8 tests, the examples, install and `tests/package` against the traced prefix.
- Two earlier attempts of the first command, while another build kept the machine at 56 to 100 %
  CPU, each failed one known load-sensitive check, then passed when the load dropped:
  `DatabasePersistenceRegression.cpp:276` (`worstTickMs < 5.0`: 8.81 ms, with a backend call of
  43.8 ms for a 3 ms sleep) and `P2pHostMigrationRegression.cpp:360` (convergence after the second
  host crash; see the open P2P election issue). Neither test uses CySkalyr.
- Nothing deterministic moved: full state 157 048 bytes in 134 packets, delta 62 588 bytes in 53
  packets; the prediction demo still ends with server and client bit-identical.
- Prefixes reinstalled from scratch: `build/install` and `build/install-trace` emptied first.

## Defects found and fixed during validation

Kept here because each was a real lesson:

- **A receiver that lost a delta baseline could stay out of sync** (found by code review, not by
  a test). Its request for a full state was sent once and cleared; if that datagram was lost, or
  arrived with acknowledgements of packets it had not been able to apply, the sender ended up
  believing in a baseline the receiver never had. The request is now repeated until a full state
  arrives, and the sender ignores acknowledgements older than the request. A second review of
  that fix found that an entity removed during the exchange was never despawned on the receiver;
  the sender now remembers that the receiver may hold it.
- **A handoff towards a SimNode that died could strand the entity** (code review): the source
  demoted itself and committed to nobody. The layer now refuses the handoff on behalf of the dead
  node, or returns the commit to the source, which takes the entity back; and `adoptOrphans`
  exists for the entities the dead node was simulating.
- **Renewing a lease made the saves already queued fail** (code review): they carried the
  previous fencing token. `EntityLeaseKeeper` now flushes them before renewing and holds back
  the saves that arrive during a renewal.

- **Late joiner failing to connect on Udp (about 1 run in 5).** `SessionBridge` applied its short
  silence timeout to sessions from which nothing had been received yet. CyTransport's responder
  opens its session before the initiator has received the handshake response; closing it then
  leaves the initiator retrying a handshake that is no longer answered. The short timeout now
  applies only after a first packet; before that, the longer hello timeout does. 25 consecutive
  runs (50 migrations) passed afterwards.
- **Far entities never refreshed under a tight budget.** Small per-tick packets spent the budget
  on headers. Packets are now built only once the budget covers `minPacketFillBytes`.
- Three timing assumptions in the tests themselves (P2P join order on a real network, a priority
  check racing the worker thread, a check made before a routed RPC had arrived) were corrected in
  the tests.
- **Two tests failed on a loaded machine** (found before the migration to CySkalyr, with other
  applications using half of the CPU; reproduced with every logical core busy). `cytest::pumpUntil`
  paces a loop at 60 Hz and, after a stall, does not catch up the steps it missed:
  - `WriteBehind_CoalescesDirtyRecordsAndSurvivesOutages` expected its 120 ticks within
    `pumpFor(2000)`, with no margin (6 failures in 6 runs under load). It now pumps until the 120th
    tick, and bounds the writes by the number of flush intervals that actually elapsed.
  - `Prediction_ReconcilesForcedDivergence_And_RewindHitsWhatTheClientSaw` called
    `GameServer::tick` once per step. The server's clock is its tick count
    (`ServerCore::serverTimeUs`), so every dropped tick put it further behind real time; the client,
    which estimates the server tick from real time, then aimed at snapshots that did not exist yet
    (up to 247 aim frames skipped, too few shots) and the rewind was underestimated (8 to 12 ticks
    instead of 15 to 20). 3 failures in 4 runs under load. The test now drives the server like a
    real server loop, a fixed 60 Hz timestep that catches up after a stall, and plays on until its
    six shots are fired. Under the same load: 10 of 10 and 16 of 16 runs pass, with no aim frame
    skipped in 15 of the 16.

  A real server must likewise run a fixed timestep that catches up: its tick is its clock.
- **`SessionBridge` reported a protocol violation before counting it** (found by the same
  campaign, in the library this time). On a foreign hello, the bridge queued `ConnectFailed` and
  closed the session, then incremented `protocolViolations`, on the transport thread: the game
  thread, or the peer through the closed session, could see the failure while `stats()` still
  showed no violation. `Bridge_RejectsForeignApplication/Loopback` failed in 27 of 40 runs under
  load. The counter is now incremented first, at both places that report a violation: 40 of 40.
