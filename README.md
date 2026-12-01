# CyNodyr

**The game networking engine of Cyngine**: client–server, peer-to-peer with host migration, and
static or dynamic server meshing, with real-time netcode and an asynchronous server database layer.
C++20, MIT, static libraries.

CyNodyr opens no socket. It is written against the **CyTransport** contract and runs unchanged on
`CyTransport::Udp`, `CyTransport::Tls` and `CyTransport::Loopback`. Its maths are
**CySkalyr**'s (deterministic: the same bits on every machine), in the Cyngine convention: +X
forward, +Y right, +Z up, 1 unit = 1 cm. CyTransport and CySkalyr (with CySokl) are its only
dependencies; nothing is downloaded at configure time.

*Lire en français : [README.fr.md](README.fr.md).*

## What is in it

| | |
| --- | --- |
| **Three topologies, one architecture** | Authoritative **client–server**; **P2P / listen-server** with per-entity authority and host migration; **server meshing** where a `ReplicationLayer` decouples clients from the `SimNode`s that simulate the world. All three reuse the same `ServerCore` / `ClientCore`. |
| **Replication** | Spatial interest management in Large World Coordinates (`cyskalyr::DVec3` in centimetres, `cyskalyr::SectorCoord`), update rates from 60 Hz near to 1 Hz far, delta snapshots over unreliable datagrams with per-entity acknowledged baselines, bandwidth budgets driven by `cytransport::LinkMetrics`. |
| **RPCs** | `ServerRpc`, `ClientRpc`, `MulticastRpc` (filtered by interest) and `CrossNodeRpc`, with per-peer rate limiting, bounds and ownership checks. |
| **Real-time netcode** | `ClockSync`, `PredictionBuffer` (redundant inputs, reconciliation, rollback through `ISimulationAdapter`), `InterpolationBuffer`, `RewindHistory` (lag compensation by server rewind). |
| **Server meshing** | `ZoneDirectory`, ghost entities at zone borders, two-phase `AuthorityHandoff` that never disconnects a client, `DynamicSplitter` that splits and merges zones under load. |
| **Server database** | `AsyncDbService` (nothing blocks a tick; write-behind with dirty coalescing), compare-and-set against item duplication, atomic `batchTransaction`, `DistributedLease` against split-brain, and two built-in backends: `InMemoryDb` (fault injection) and `WalFileDb` (crash-safe write-ahead log, XXH64). |

## Build

Requirements: CMake 3.24+, a C++20 compiler (MSVC 19.3x, GCC 11+, Clang 14+), and installed
CyTransport, CySkalyr 0.7+ and CySokl 0.2 (`find_package(... CONFIG)`). The scripts find them
through `--cytransport-prefix`, `--cyskalyr-prefix`, `--cysokl-prefix`, the matching
`*_PREFIX` environment variables, or sibling checkouts (`../<Name>/build/install`). `--install`
builds CyTransport from its source checkout (`--cytransport-source`, `CYTRANSPORT_SOURCE`, or
`../CyTransport`, `../../CyTransport`) and installs it into CyNodyr's prefix: an installed CyNodyr
needs only that prefix plus the CySkalyr and CySokl ones. Never build
with `-ffast-math`, `/fp:fast` or `-march=native`: CyNodyr's results must match across machines.

```sh
python scripts/build.py --test                # configure, build, run every regression test
python scripts/build.py --install             # ... and install into build/install
python scripts/validate.py --repeat 3         # the full release validation
```

or by hand:

```sh
cmake -S . -B build/dev -DCMAKE_PREFIX_PATH="<cytransport install>;<cyskalyr install>;<cysokl install>" \
      -DCYNODYR_BUILD_TESTS=ON -DCYNODYR_BUILD_EXAMPLES=ON -DCYNODYR_WARNINGS_AS_ERRORS=ON
cmake --build build/dev --config Release
ctest --test-dir build/dev -C Release --output-on-failure
cmake --install build/dev --config Release --prefix build/install
```

| Option | Default | |
| --- | --- | --- |
| `CYNODYR_BUILD_TESTS` | `OFF` | Regression tests (need `CyTransport::Loopback` and `CyTransport::Udp`). |
| `CYNODYR_BUILD_EXAMPLES` | `OFF` | The four examples. |
| `CYNODYR_BUILD_MEASUREMENTS` | `OFF` | `CyNodyrMeasurements`. |
| `CYNODYR_WARNINGS_AS_ERRORS` | `OFF` | `/W4 /WX` or `-Wall -Wextra -Wpedantic -Werror`. |
| `CYNODYR_SANITIZE_ADDRESS` | `OFF` | AddressSanitizer. |
| `CYNODYR_ENABLE_CYKIVE` | `OFF` | `CyNodyr::CyKiveCodec` — `INetSerializer` on CyKive (bridge not shipped yet). |
| `CYNODYR_ENABLE_DB_SQL` | `OFF` | `CyNodyr::DbSql` — `IDatabaseBackend` on SQLite/PostgreSQL/Redis (bridge not shipped yet). |

The CyTransport and CySkalyr installs usually ship the Release configuration only: build CyNodyr in
`Release`, `RelWithDebInfo` or `MinSizeRel`. With MSVC a `Debug` build needs Debug installs of
all three (CySkalyr and CySokl built from their last commit into a `build/deps/` of your own).

## Use

```cmake
find_package(CyNodyr CONFIG REQUIRED)
find_package(CyTransport CONFIG REQUIRED COMPONENTS Udp)   # the application picks the backend
target_link_libraries(game PRIVATE CyNodyr::CyNodyr CyTransport::Udp)
```

```cpp
#include <cynodyr/CyNodyr.h>
using namespace cynodyr;

auto server = GameServer::create(backend).value();          // any cytransport::ITransportBackend
server->listen("0.0.0.0:22100");
server->core().callbacks.onClientJoined = [&](const PeerId &peer, NodeId node) {
    EntityData avatar;
    avatar.owner = node;
    avatar.authority = server->core().config().nodeId;
    server->core().setViewEntity(peer, server->world().spawn(avatar).id);
};
for (;;) {                                                   // 60 Hz
    server->tick(monotonicNowUs(), [&](Tick) { /* simulate: world().mutate(...) */ });
}
```

`examples/` holds four runnable programs (add `--udp` to use real sockets on 127.0.0.1):
`ClientServerPredictionDemo`, `P2pHostMigrationDemo`, `DynamicServerMeshingDemo`,
`ServerDatabasePersistenceDemo`.

## Documentation

| | |
| --- | --- |
| [docs/Architecture.md](docs/Architecture.md) | Layers, threading model, identities. |
| [docs/WireProtocolOnCyTransport.md](docs/WireProtocolOnCyTransport.md) | Datagram channels, streams, packet formats. |
| [docs/InterestManagementLwc.md](docs/InterestManagementLwc.md) | Relevance, adaptive rates, bandwidth budget. |
| [docs/PredictionRollbackAndRewind.md](docs/PredictionRollbackAndRewind.md) | Prediction, reconciliation, interpolation, lag compensation. |
| [docs/P2pAndHostMigration.md](docs/P2pAndHostMigration.md) | Listen-server, entity authority, host migration. |
| [docs/ServerMeshing.md](docs/ServerMeshing.md) | ReplicationLayer, SimNodes, ghosts, handoff, split/merge. |
| [docs/ServerDatabasePersistence.md](docs/ServerDatabasePersistence.md) | Async database, CAS, transactions, leases, WAL. |
| [docs/ConsumerHandoff.md](docs/ConsumerHandoff.md) | The contract for Cyngine, CyOrbe, Cyphys, CyPylor and CyKive. |
| [docs/Validation.md](docs/Validation.md) | What is tested, how, and a reference run. |
| [docs/ExecutionPlan.md](docs/ExecutionPlan.md) | The original specification (French). |

## License

MIT — Copyright © 2026 MrMybal CyberAlien. See [LICENSE](LICENSE).
