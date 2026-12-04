---
id: tracing
title: Debugging with CyInsightLib
description: Capture CyNodyr timings, counters and diagnostic events in your application's session.
section: Integration
parent: overview
order: 95
revision: 1
previous: architecture
next: troubleshooting
---

## Build an instrumented CyNodyr {#build}

Tracing is optional and independent of optimization. The default `CYNODYR_TRACE=OFF` build
does not download, configure or link CyInsightLib. The trace macros and their arguments are
compiled out. No CyInsightLib type is added to CyNodyr's public API.

```sh
python scripts/build.py --build-dir build/trace --trace
```

This enables tracing in CyNodyr and its development executables only. It does not change the
instrumentation mode of CyTransport, CySkalyr or CySokl. Their time remains included in the
duration of the CyNodyr operation that calls them, without adding probes to those dependencies.

CMake reuses an existing `CyInsightLib::CyInsightLib` target, or an installed CyInsightLib
0.1.1 package. Otherwise it fetches the `v0.1.1` release revision
`bc844721f2c1be0d037cc506be4f7d0d921329a4` from
[the private GitHub repository](https://github.com/MrMybal/CyInsightLib).
Use the normal Git credential manager; credentials do not belong in CMake files or URLs.
The fetched runtime is shared. Its build options are scoped so CyNodyr stays a static library.

For offline sources, pass `--cyinsightlib-source` to the helper or set
`FETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB` in CMake. An installed package can instead be selected
with `CyInsightLib_DIR`, `CMAKE_PREFIX_PATH` or `CYINSIGHTLIB_PREFIX`.

## Capture an example or regression test {#capture}

The development executables start a session only when `CYNODYR_TRACE_FILE` is nonempty.
Use a distinct writable file for each process. For example, in PowerShell:

```powershell
$env:CYNODYR_TRACE_FILE = "$PWD/build/trace/prediction.cytrace"
./build/trace/Release/CyNodyrClientServerPredictionDemo.exe
Remove-Item Env:CYNODYR_TRACE_FILE
```

With a single-configuration generator the executable is directly in `build/trace`.
Open the resulting `.cytrace` in a compatible CyInsight trace reader. An absent environment
variable creates no session or file. If starting a capture fails, the executable reports
the error and continues its normal work. The session stops after local simulation objects
and their workers have been destroyed. Example loop iterations provide frame boundaries;
library ticks never own frames because several endpoints can run in the same application frame.

## Supply the session in your application {#session}

When embedding CyNodyr, acquire the common runtime in the root application before adding
CyNodyr. Set `CYNODYR_TRACE=ON` and link the application to that same runtime. CyNodyr's
installation defaults to off when it is a subdirectory; enable `CYNODYR_INSTALL` explicitly
only when preparing a package and exporting its dependencies as well.

Your application owns `cyi::Session`, calls `Start`, and stops it after all measured scopes
and worker threads have finished. CyNodyr's library never creates sessions or opens trace files.
Keep one shared runtime when the process contains DLLs or plugins. On Windows the development
targets copy that runtime next to their executables; a consuming application deploys the same
compatible DLL. On Linux use an appropriate loader path or RPATH. ABI, architecture, C++ runtime
and build configuration must agree across components.

Use `Session::Read()` for a live overlay outside measured work; it can allocate. With
`background_thread=false`, the application must call `Pump()`. Close scopes and stop the
session before unloading modules containing their static descriptions. See the
[CyInsightLib integration guide](https://github.com/MrMybal/CyInsightLib/blob/main/docs/Integration.md)
for the complete application lifecycle.

## Available measurements {#measurements}

Scopes use the `CyNodyr/` prefix and identify class and operation. They cover server/client
ticks, bridge polling and callbacks, relevance queries, snapshot encoding/decoding, RPC dispatch,
prediction/reconciliation, interpolation, rewind, host promotion, mesh updates, handoff,
zone splitting, asynchronous storage and leases. The database worker is named
`CyNodyr/DatabaseWorker`; its job scope excludes idle waiting.

Counters record datagrams and bytes, executed RPCs, rejected client frames and submitted,
completed or refused database jobs. Gauges record entity count and database queue depth.
Queue depth is an observation at submission time; gauges from several instances share a site
and show the latest observation. Counters aggregate instances in the process. Markers identify
prediction correction, host promotion and handoff start/abort. Warning logs are fixed technical
messages: peer addresses, join data, RPC arguments, database keys and payloads are not recorded.

Tracing adds measurement overhead and bounded buffers may drop events under load. Inspect
the session's dropped/oversized counts when interpreting a capture. Source locations and
timings are part of the trace; review capture files before sharing them.

## Install a traced package {#package}

Use a separate prefix for the diagnostic package:

```sh
python scripts/build.py --build-dir build/trace --trace --install --prefix build/install-trace
```

When fetched by this standalone build, CyInsightLib's headers, runtime, license and CMake
package are installed with it. When supplied by a parent or an installed package, that
dependency's installation/deployment belongs to the application. The installed CyNodyr config
reports `CyNodyr_TRACE_ENABLED` and finds CyInsightLib for a traced static library's final link.
An instrumented binary must be rebuilt with `CYNODYR_TRACE=OFF` to remove those probes.
