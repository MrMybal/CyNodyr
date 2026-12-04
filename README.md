<table width="100%">
  <tr>
    <td width="300" align="left" valign="top">
      <a href="Documentation/Documentation.html#/en/overview">Manual (local HTML)</a><br>
      <a href="https://github.com/MrMybal/CyNodyr">GitHub</a><br><br>
      <sub>README</sub><br>
      <a href="README.md">English</a> · <a href="README.fr.md">Français</a>
    </td>
    <td width="400" align="center" valign="middle">
      <strong>CyNodyr</strong><br><sub>C++20 · Cyngine</sub>
    </td>
    <td width="300" align="right" valign="top">
      <p><sub>Library license</sub><br><a href="LICENSE"><strong>MIT</strong></a></p>
      <p><sub>Version</sub><br><a href="VERSION.md"><strong>0.2.3</strong></a><br><strong>Source distribution</strong></p>
      <p><sub>Windows x64 validated</sub></p>
    </td>
  </tr>
</table>

<h1 align="center">CyNodyr</h1>

**The game networking engine of Cyngine**: client–server, peer-to-peer with host migration, and
static or dynamic server meshing, with real-time netcode and an asynchronous server database layer.
C++20, MIT, static libraries.

CyNodyr opens no socket. It is written against the **CyTransport** contract and runs unchanged on
`CyTransport::Udp`, `CyTransport::Tls` and `CyTransport::Loopback`. Its maths are
**CySkalyr**'s (deterministic: the same bits on every machine), in the Cyngine convention: +X
forward, +Y right, +Z up, 1 unit = 1 cm. CyTransport and CySkalyr (with CySokl) are its only
C++ dependencies. Optional tracing uses CyInsightLib; the default configuration downloads nothing.

> **CyNodyr 0.2.3 · Source distribution**
>
> See the [version notes](VERSION.md) and [known limitations](Documentation/Documentation.html#/en/troubleshooting/limits).
> The intermittent P2P election issue under CPU load remains unresolved.

## What is in it

| | |
| --- | --- |
| **Three topologies, one architecture** | Authoritative **client–server**; **P2P / listen-server** with per-entity authority and host migration; **server meshing** where a `ReplicationLayer` decouples clients from the `SimNode`s that simulate the world. All three reuse the same `ServerCore` / `ClientCore`. |
| **Replication** | Spatial interest management in Large World Coordinates (`cyskalyr::DVec3` in centimetres, `cyskalyr::SectorCoord`), update rates from 60 Hz near to 1 Hz far, delta snapshots over unreliable datagrams with per-entity acknowledged baselines, bandwidth budgets driven by `cytransport::LinkMetrics`. |
| **RPCs** | `ServerRpc`, `ClientRpc`, `MulticastRpc` (filtered by interest) and `CrossNodeRpc`, with per-peer rate limiting, bounds and ownership checks. |
| **Real-time netcode** | `ClockSync`, `PredictionBuffer` (redundant inputs, reconciliation, rollback through `ISimulationAdapter`), `InterpolationBuffer`, `RewindHistory` (lag compensation by server rewind). |
| **Server meshing** | `ZoneDirectory`, ghost entities at zone borders, two-phase `AuthorityHandoff` that never disconnects a client, `DynamicSplitter` that splits and merges zones under load. |
| **Server database** | `AsyncDbService` (nothing blocks a tick; write-behind with dirty coalescing), compare-and-set against item duplication, atomic `batchTransaction`, `DistributedLease` against split-brain, and two built-in backends: `InMemoryDb` (fault injection) and `WalFileDb` (crash-safe write-ahead log, XXH64). |

---

## Installation

Build from source, then install the CMake package. Windows x64 / MSVC is the validated target;
Linux, macOS, Android and TLS have not been validated for this release.

```sh
git clone https://github.com/MrMybal/CyNodyr.git
cd CyNodyr
```

## Build and required libraries

Requirements: Python 3.10+ for the scripts, CMake 3.24+, a C++20 compiler (MSVC 19.3x, GCC 11+, Clang 14+), and installed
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
| `CYNODYR_TRACE` | `OFF` | CyInsightLib instrumentation in CyNodyr only; [capture guide](Documentation/Documentation.html#/en/tracing). |
| `CYNODYR_INSTALL` | Top-level only | Install libraries, CMake package and documentation. |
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
// Call once per fixed 60 Hz step; catch up after a stall.
server->tick(monotonicNowUs(), [&](Tick) { /* simulate: world().mutate(...) */ });
```

`examples/` holds four runnable programs (add `--udp` to use real sockets on 127.0.0.1):
`ClientServerPredictionDemo`, `P2pHostMigrationDemo`, `DynamicServerMeshingDemo`,
`ServerDatabasePersistenceDemo`.

---

## License

MIT — Copyright © 2026 MrMybal CyberAlien. See [LICENSE](LICENSE).

| Library · source | License · terms | Use / scope |
| --- | --- | --- |
| [CyTransport](https://github.com/MrMybal/CyTransport) | [MIT](https://github.com/MrMybal/CyTransport/blob/main/LICENSE) | C++ transport dependency; the application selects the backend. Installed alongside CyNodyr by the helper. |
| [CySkalyr](https://github.com/MrMybal/CySkalyr) | [MIT](https://github.com/MrMybal/CySkalyr/blob/main/LICENSE) | Public deterministic maths; requires CySokl. |
| [CySokl](https://github.com/MrMybal/CySokl) | [MIT](https://github.com/MrMybal/CySokl/blob/main/LICENSE) | Foundation dependency of CySkalyr. |
| [CyDoc 0.2.0](https://github.com/MrMybal/CyDoc) | [MIT](https://github.com/MrMybal/CyDoc/blob/main/LICENSE) | Offline documentation reader; separate from the C++ library. |
| [CyInsightLib](https://github.com/MrMybal/CyInsightLib) | [MIT notices](THIRD_PARTY_NOTICES.md) | Optional shared diagnostic runtime with `CYNODYR_TRACE=ON`; session owned by the application. |
| [OpenSSL 3](https://github.com/openssl/openssl) | [Apache-2.0](THIRD_PARTY_NOTICES.md) | Only when the application enables CyTransport TLS; disabled by the install helper. |
| Marked · PrismJS · esbuild | [MIT notices](THIRD_PARTY_NOTICES.md) | Documentation generation and compiled content; no C++ runtime dependency. |

See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for full texts and dependency scopes.
When enabling TLS, preserve the notices of the actual OpenSSL distribution as well.

## Documentation and references

Download the repository and open [Documentation/Documentation.html](Documentation/Documentation.html#/en/overview)
in a browser. Keep the entire `Documentation/` directory together. The manual uses **CyDoc 0.2.0**, works
from local files and includes complete English and French editions. GitHub's file viewer shows the HTML
source; a local copy opens the actual reader.

| Guide | Purpose |
| --- | --- |
| [Build and installation](Documentation/Documentation.html#/en/quickstart) | Requirements, package prefixes, installation and demonstrations. |
| [Client-server](Documentation/Documentation.html#/en/client-server) | Admission, avatar ownership, fixed timestep and input integration. |
| [Replication and RPCs](Documentation/Documentation.html#/en/replication) | Interest, rates, baselines, bandwidth and message limits. |
| [Real-time netcode](Documentation/Documentation.html#/en/realtime) | Prediction, reconciliation, interpolation and rewind. |
| [P2P](Documentation/Documentation.html#/en/p2p) | Entity authority and host migration. |
| [Server meshing](Documentation/Documentation.html#/en/meshing) | Zones, ghosts, handoff, split/merge and node loss. |
| [Persistence](Documentation/Documentation.html#/en/persistence) | Asynchronous saves, transactions and leases. |
| [Architecture and APIs](Documentation/Documentation.html#/en/architecture) | Public headers, identities, threading and errors. |
| [CyInsightLib tracing](Documentation/Documentation.html#/en/tracing) | Build, capture files, live sessions and runtime deployment. |
| [Troubleshooting](Documentation/Documentation.html#/en/troubleshooting) | Symptoms, recovery constraints and current limitations. |

Detailed design references remain in [docs/](docs/), including the
[wire format](docs/WireProtocolOnCyTransport.md) and [consumer integration contract](docs/ConsumerHandoff.md).
See the [source repository](https://github.com/MrMybal/CyNodyr), [issue tracker](https://github.com/MrMybal/CyNodyr/issues)
and [version history](VERSION.md).

<details>
<summary>AI Usage</summary>

[Documentation integration guide](Documentation/DocAI.md) · [Documentation source and generation instructions](.CyDocBuild/README.md).

</details>
