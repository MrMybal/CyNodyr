---
id: quickstart
title: Build and installation
description: Build the static libraries, install their CMake package and run the examples.
section: Manual
parent: overview
order: 10
revision: 3
previous: overview
next: client-server
---

## Requirements {#requirements}

Use CMake 3.24+, Python 3.10+ for the scripts, and a C++20 compiler. The recorded target is
Windows x64 with MSVC 19.40. GCC 11+ and Clang 14+ are intended compiler baselines; Linux,
macOS and Android have not been validated for this release. An Android helper exists under
`scripts/build_android.py`; its presence does not establish a tested Android distribution.

Install CyTransport, CySkalyr 0.7+ and CySokl 0.2+ first. The 0.2.3 reference dependency set is
CyTransport 0.1.2, CySkalyr 0.11.1 and CySokl 0.3.1. The default CMake configuration downloads nothing.
Optional [CyInsightLib tracing](doc:tracing) can fetch its pinned diagnostic runtime.
The scripts accept `--cytransport-prefix`, `--cyskalyr-prefix`, `--cysokl-prefix`, the corresponding
uppercase `*_PREFIX` environment variables, or sibling `<Name>/build/install` directories.

## Build from source {#build}

```sh
git clone https://github.com/MrMybal/CyNodyr.git
cd CyNodyr
python scripts/build.py --test
```

The script configures a Release build in `build/dev`, builds the library, tests, examples and
measurements, and runs the six regression suites plus the tracing checks. With a Visual Studio generator the examples are
under `build/dev/Release`. With a single-configuration generator they are under `build/dev`.

Never compile with `-ffast-math`, `/fp:fast` or `-march=native`. The maths contract requires
matching floating-point results across machines. Release-only dependency packages work with
`Release`, `RelWithDebInfo` and `MinSizeRel`. An MSVC Debug consumer needs Debug builds of
CyTransport, CySkalyr and CySokl as well.

## Install and consume {#install}

```sh
python scripts/build.py --install
```

This builds CyTransport from its source checkout and installs it into CyNodyr's `build/install`
prefix before building CyNodyr against that copy. Locate those sources with
`--cytransport-source`, `CYTRANSPORT_SOURCE`, or a sibling `CyTransport` checkout.
The consumer needs CyNodyr's prefix plus the CySkalyr and CySokl prefixes in `CMAKE_PREFIX_PATH`.
The complete offline reader is installed by default at
`<prefix>/share/doc/CyNodyr/Documentation/Documentation.html`; CMake's `CMAKE_INSTALL_DOCDIR`
can change that documentation location.

```cmake
find_package(CyNodyr CONFIG REQUIRED)
find_package(CyTransport CONFIG REQUIRED COMPONENTS Udp)
target_link_libraries(game PRIVATE CyNodyr::CyNodyr CyTransport::Udp)
```

The game chooses its transport. `CyNodyr::Core` is the static implementation;
`CyNodyr::CyNodyr` is its umbrella interface target. See [integration](doc:client-server).

## Run a demonstration {#examples}

Run `CyNodyrClientServerPredictionDemo`, `CyNodyrP2pHostMigrationDemo`,
`CyNodyrDynamicServerMeshingDemo` or `CyNodyrServerDatabasePersistenceDemo` from the build directory.
The first three accept `--udp` to use sockets on 127.0.0.1; their default is Loopback.
The database demonstration runs locally without a network backend.

`CYNODYR_BUILD_TESTS`, `CYNODYR_BUILD_EXAMPLES` and `CYNODYR_BUILD_MEASUREMENTS` default to `OFF`
when configuring CMake directly. The Python helper enables them unless `--libs-only` is passed.
`CYNODYR_WARNINGS_AS_ERRORS` enables strict warning checks. `CYNODYR_SANITIZE_ADDRESS` enables
AddressSanitizer. Keep the unshipped `CYNODYR_ENABLE_CYKIVE` and `CYNODYR_ENABLE_DB_SQL` bridges off.
