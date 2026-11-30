# CyNodyr — versions

The version is defined in `CMakeLists.txt` (`project(CyNodyr VERSION ...)`) and mirrored in
`include/cynodyr/core/Version.h`. The wire protocol has its own revision, `kWireProtocolVersion`:
two endpoints must agree on it to open a session.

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
