# CyNodyr — versions

The version is defined in `CMakeLists.txt` (`project(CyNodyr VERSION ...)`) and mirrored in
`include/cynodyr/core/Version.h`. The wire protocol has its own revision, `kWireProtocolVersion`:
two endpoints must agree on it to open a session.

## Distribution and current limits

Version 0.2.4 is distributed as source. Windows x64 / MSVC is the validated target. The
[bilingual local manual](Documentation/Documentation.html#/en/overview) uses CyDoc 0.2.0;
its version is independent of the C++ library and wire revision.

An intermittent P2P election failure under substantial CPU load remains unresolved: more than
one survivor can report itself as host. A mesh has one replication layer with no layer failover;
SimNode recovery requires application-driven orphan adoption and lease reacquisition. Entity
updates are not fragmented. CyKive and SQL/Redis bridges are not shipped. Linux, macOS, Android
and TLS are unvalidated for this release. See the [limitations](Documentation/Documentation.html#/en/troubleshooting/limits)
and [issue tracker](https://github.com/MrMybal/CyNodyr/issues). No numbered bug list is maintained here.

## 0.2.4 — 2026-12-04

Wire protocol revision 2, unchanged; no source change. Rebuilt and validated against CySkalyr
0.12.0 (commit a1414a4), CySokl 0.3.1 (commit b9a4545), CyTransport 0.1.2 (commit 4534c80) and,
for the optional trace, CyInsightLib 0.1.1; still requires CySkalyr 0.7 or later within 0.x.
CySkalyr 0.12.0 changes no result of 0.11 and only adds types CyNodyr does not use (`Vec3A`,
`Vec3Wide`, `Mat3Wide`); its branch-free `overlaps` of f32 boxes gives the same answers, and
CyNodyr's boxes are f64. Install prefixes rebuilt from scratch.

## 0.2.3 — 2026-12-04

Wire protocol revision 2, unchanged; no public type change. Rebuilt and validated against
CySkalyr 0.11.1 (commit 24ba251), CySokl 0.3.1 (commit b9a4545) and CyTransport 0.1.2 (commit
4534c80, installed in CyNodyr's prefix); still requires CySkalyr 0.7 or later within 0.x.
CyKive 0.4.1 is not linked (`CYNODYR_ENABLE_CYKIVE` stays off). Install prefixes rebuilt from scratch.

- **Optional CyInsightLib instrumentation** (`CYNODYR_TRACE`, default off) covers CyNodyr
  networking, replication, real-time netcode, meshing and persistence. Development executables can
  capture `.cytrace` files through `CYNODYR_TRACE_FILE`; embedding applications own the common
  session. See the [tracing guide](Documentation/Documentation.html#/en/tracing).
- **CyInsightLib 0.1.1**: `find_package` / `find_dependency(CyInsightLib 0.1.1)`, and the fetched
  revision is the `v0.1.1` release, `bc844721f2c1be0d037cc506be4f7d0d921329a4`.

## 0.2.2 — 2026-12-01

Wire protocol revision 2, unchanged; no library source change. **Packaging fix**: the installed
0.2.1 could not be found, because `find_dependency(CyTransport)` had no CyTransport in any prefix
a consumer is given. CyTransport (0.1.1, built from its source with Loopback, Udp and Channels) is
now installed in CyNodyr's prefix by `build.py --install`, and CyNodyr is built against that copy.
`CyNodyrConfig.cmake` looks for it there after the consumer's own paths. The package check no
longer receives a separate CyTransport prefix and verifies where CyTransport came from.

## 0.2.1 — 2026-12-01

Wire protocol revision 2, unchanged. Rebuilt and validated against CySkalyr 0.10.0 (commit
cb58923), CySokl 0.2.0 and CyTransport 0.1.1; still requires CySkalyr 0.7 or later within 0.x.
No source change: CySkalyr 0.10.0 only changes two world-pose functions of 0.9.0 that CyNodyr does
not call, and every result, packet size and example output is the same as 0.2.0. CyKive 0.4.0 is
not linked (`CYNODYR_ENABLE_CYKIVE` stays off). Install prefix rebuilt from scratch.

## 0.2.0 — 2026-12-01

Wire protocol revision 2. Built and validated against CyTransport 0.1.1, CySkalyr 0.8.0 and
CySokl 0.2.0; requires CySkalyr 0.7 or later within 0.x. **Breaking**: public types, units and
protocol revision change; a 0.1 and a 0.2 endpoint refuse each other at the hello.

- **Maths from CySkalyr.** CyNodyr's own vector, quaternion, box and sector types are gone. The
  public API uses `cyskalyr::DVec3` (world positions), `cyskalyr::Quat`, `cyskalyr::Vec3`,
  `cyskalyr::DAabb` and `cyskalyr::SectorCoord` (now `int64`), with no compatibility alias.
  `CySkalyr::CySkalyr` is linked publicly and found by `CyNodyrConfig.cmake`.
- **Convention of every Cyngine library**: +X forward, +Y right, +Z up, left-handed, **1 unit =
  1 cm**. Every default distance is ×100: interest tiers 6 000 / 20 000 / 60 000 / 150 000 /
  400 000 cm, cell floor 100 cm, ghost margins 20 000 / 25 000 cm, handoff hysteresis 200 cm,
  `minZoneExtent` 5 000 cm. Sectors default to CySkalyr's 65 536 cm (655.36 m) instead of 1 024 m.
- **Wire protocol revision 2**: same byte layout as revision 1, but coordinates are centimetres.
- **Layout**: `EntityState::rotation` comes first (a `Quat` is aligned on 16 bytes; after the
  position it would pad and raise MSVC C4324 in consumers). `EntityState` stays 80 bytes on x64.
- **Determinism**: zone membership, overlap, distances, handoff depth, interest cells, the rewind
  ray and clock rounding use CySkalyr's exact functions (`containsHalfOpen`, `overlapsInterior`,
  `distanceSquared`, `depthInside`, `floorToI64`, `roundToI64`, `intersect(DRay, DSphere)`,
  `sqrt`): no `<cmath>` left in the library. Conversions to integers are now defined for every
  input (saturation, 0 for NaN) instead of undefined behaviour out of range.
- **Bits that change** (no stored reference depends on them): `nlerp` of the interpolation buffer
  (≤ 1.8e-7 per component), the entry distance of the rewind ray (last bits).
- **New**: `cynodyr::libraryFloatEnvironmentIsStrict()`. A test checks it, CySkalyr's own probes
  and `cyskalyr::linkedVersion() == cyskalyr::kCySkalyrVersion`.
- **Build**: `scripts/build.py`, `validate.py` and `build_android.py` take `--cyskalyr-prefix`
  and `--cysokl-prefix` (or `CYSKALYR_PREFIX` / `CYSOKL_PREFIX`, or sibling checkouts).
- **Tests and examples** use centimetres, +Z up, `cyskalyr::sin`/`cos` and `cysokl::Pcg32` instead
  of the C library and `<random>`.

## 0.1.0 — 2026-11-29

First release. Wire protocol revision 1. Built and validated against CyTransport 0.1.1.

- **Core**: Large World Coordinate types (`double3`, `SectorCoord`, `Aabb3d`), `NetEntityId`,
  `Status`/`Result`, constexpr XXH64 and name-derived `RpcId`/`TypeId`, the binary codec and the
  `INetSerializer` interface, `RateLimiter`, `ClockSync`.
- **Transport**: `SessionBridge` (the only code that touches CyTransport), `ChannelMap`,
  `BandwidthBudget`.
- **Replication**: `EntityWorld`, `InterestGraph`, delta snapshots with per-entity acknowledged
  baselines, `RpcRouter`.
- **Real-time**: `ISimulationAdapter`, `PredictionBuffer`, `InterpolationBuffer`, `RewindHistory`.
- **Topologies**: authoritative client–server (`GameServer`, `GameClient`), P2P listen-server with
  per-entity authority and host migration (`PeerNode`), the `HostSession` facade.
- **Server meshing**: `ReplicationLayer`, `SimNode`, `ZoneDirectory`, `GhostManager`, two-phase
  `AuthorityHandoff`, `DynamicSplitter`.
- **Database**: `IDatabaseBackend`, `InMemoryDb`, `WalFileDb`, `AsyncDbService`, `DistributedLease`,
  `EntityLeaseKeeper`.

Not in this release: the `CyNodyr::CyKiveCodec` and `CyNodyr::DbSql` bridges. Their CMake options
(`CYNODYR_ENABLE_CYKIVE`, `CYNODYR_ENABLE_DB_SQL`) and the interfaces they implement exist; the
bridge sources do not, and enabling an option stops the configuration with a message saying so.
