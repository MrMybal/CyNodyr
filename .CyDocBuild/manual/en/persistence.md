---
id: persistence
title: Asynchronous persistence
description: Save without blocking ticks and protect records with versions, transactions and leases.
section: Integration
parent: overview
order: 70
revision: 1
previous: meshing
next: transport
---

## Choose a backend {#backends}

`IDatabaseBackend` is a synchronous, thread-safe, versioned key-value contract. Records live in
named tables under string keys. `InMemoryDb` provides that contract with latency and failure
injection. `WalFileDb` holds its data set in memory and appends transactions to a local
write-ahead log. A SQL or Redis adapter must be supplied by the application; `CyNodyr::DbSql`
is not shipped.

```cpp
WalOptions options;
options.sync = WalOptions::Sync::Flush;
auto opened = WalFileDb::open("data/world", options);
if (!opened) { /* report opened.code() */ return; }
```

`Sync::None` leaves writes in C-library buffers. `Flush`, the default, flushes to the OS for
process-crash recovery. `Full` also requests synchronization to disk; actual power-loss
behavior depends on the system and storage. Compaction defaults to a 64 MiB log threshold.
The store is not an unlimited on-disk database: the complete data set resides in memory.

## Avoid lost updates {#transactions}

`get` returns bytes and a version. Use that version in `putCas` or `del`; a concurrent change
returns `VersionConflict`, requiring a reread and a fresh decision. `kNoVersion` means create
only; `kAnyVersion` means unconditional. Versions come from one increasing store sequence and
are never reused, including after deletion and recreation.

`batchTransaction` combines `DbOp::put`, `del` and `check`. Preconditions are evaluated against
the pre-transaction state; failure applies nothing and can report the first failing index.
Writing the same record twice is invalid. Use a transaction for inventory trades or a guarded
state update rather than separate writes that could partially succeed.

## Keep storage off the tick thread {#async}

Submit requests through `AsyncDbService`. Its worker calls the backend; the tick thread calls
`pump()` to deliver completions. Never call a slow synchronous backend directly from simulation.
Do not destroy captured game objects before their asynchronous callbacks have been handled.

Write-behind coalesces repeated dirty marks into fewer writes. It is suitable when the latest
state matters more than every intermediate state. It is not a substitute for a transaction
when a game action must be durable before it is acknowledged. Drain and flush intentionally
during shutdown.

## Fence distributed writers {#leases}

`DistributedLease` grants temporary ownership with a versioned fencing token. Guard writes
with the current token so an expired owner cannot overwrite its successor. Nodes must use
comparable time values; lease expiry is evaluated against the caller's clock.

`EntityLeaseKeeper` combines entity saves and lease management. During mesh handoff, flush
the source's durable state and transfer ownership in the durable hook. When a handoff fails
late or a survivor adopts an orphan, check `holds()` and call `own()` again, retrying after
the dead owner's lease expires. `save()` returns `PermissionDenied` until ownership is held.
The keeper does not automatically reacquire that lease.

For long-lived schemas, supply a versioned application codec for stored bytes. See
`examples/ServerDatabasePersistenceDemo.cpp` for a runnable example.
