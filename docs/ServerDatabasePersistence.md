# Server database and persistence

This document describes the server-side storage layer of `include/cynodyr/database/`: the
`IDatabaseBackend` contract (a versioned key-value store with optimistic concurrency and atomic
transactions), the two built-in backends (`InMemoryDb` with fault injection, `WalFileDb` with its
file formats and recovery rules), the `AsyncDbService` through which game code talks to a database
without ever blocking a tick, and the leases (`DistributedLease`, `EntityLeaseKeeper`) that prevent
two servers from writing the same entity and that follow an entity through a mesh handoff. It ends
with how to put a SQL or Redis store behind the same contract. Background:
[Architecture.md](Architecture.md), [ServerMeshing.md](ServerMeshing.md).

```
 game code (tick thread) ──► AsyncDbService ──(worker thread)──► IDatabaseBackend
        ▲   callbacks in pump()     │                              ├─ InMemoryDb
        └───────────────────────────┘                              ├─ WalFileDb
 EntityLeaseKeeper ─► DistributedLease ─► AsyncDbService           └─ your SQL / Redis adapter
```

## The IDatabaseBackend contract

Records live in named tables under string keys. A `DbRecord` is a value (bytes) and a `version`.

**Versions.** The store assigns a version on every write, from one growing sequence shared by all
tables. A version is never reused — not even after the record was deleted and created again (a
delete consumes a sequence number too). Comparing versions is therefore enough to know that a
record is exactly the one that was read.

Two reserved values of `expectedVersion`:

| Constant | Value | Meaning |
|----------|-------|---------|
| `kNoVersion` | 0 | The record must not exist (create only) |
| `kAnyVersion` | all bits set | Whatever is there (unconditional) |

| Method | Returns |
|--------|---------|
| `get(table, key)` | The record, or `NotFound` |
| `putCas(table, key, expectedVersion, value)` | The new version, or `VersionConflict` when the record's version is not the expected one |
| `del(table, key, expectedVersion)` | `Ok`, `NotFound`, or `VersionConflict` |
| `batchTransaction(ops, failedIndex)` | `Ok` when every operation was applied; otherwise nothing was applied |
| `query(table, keyPrefix, limit)` | Records whose key starts with the prefix, in key order, at most `limit` |
| `flush()` | Makes everything acknowledged so far durable |
| `name()` | A short backend name (`"memory"`, `"wal-file"`) |

The interface is synchronous and may block; it is called from the worker of `AsyncDbService`, never
from a tick. Implementations must be thread-safe.

**`batchTransaction` semantics.** A transaction is a list of `DbOp`, built with `DbOp::put`,
`DbOp::del` and `DbOp::check`:

- `Put` writes the value if the record's version is `expectedVersion`;
- `Delete` removes the record if its version is `expectedVersion`;
- `Check` writes nothing but makes the transaction fail unless the version is `expectedVersion`.

All preconditions are evaluated against the state before the transaction; if any fails, nothing is
applied and `failedIndex` (when given) receives the index of the first failing operation. The error
is `VersionConflict` for a version mismatch, `NotFound` for a delete of a missing record, and
`InvalidArgument` when the same record is written twice in one transaction. A transaction is
atomic with respect to crashes as well as to other writers.

This is what the higher levels build on: two servers that both read an inventory and both try to
give its item away cannot both succeed (the second `putCas` or transaction fails with
`VersionConflict` and must re-read), and a trade between two records happens entirely or not at all.

`MemoryStore` is the versioned in-memory core both built-in backends share (`validate`, `apply`,
`replayPut`, `replayDelete`, `query`, `forEach`). It is not thread-safe; its owner locks.

## InMemoryDb

The full contract with nothing to install, guarded by one mutex. It is what tests and CI run on,
and it can misbehave on demand:

| Call | Effect |
|------|--------|
| `setLatency(duration)` | Every operation sleeps this long first, like a network round trip |
| `setUnavailable(true)` | Every operation fails with `Unavailable` until set back |
| `failNext(count, code)` | The next `count` operations fail with `code` (default `Unavailable`) without touching the data |
| `operations()`, `writes()`, `recordCount()` | Counters |

## WalFileDb

A crash-safe store in one directory, with no dependency. The whole data set is held in memory (a
`MemoryStore`) and every transaction is appended to a write-ahead log before it is acknowledged.

```cpp
WalOptions options;
options.sync = WalOptions::Sync::Flush;
auto db = WalFileDb::open("data/world", options);     // Result<std::shared_ptr<WalFileDb>>
```

| `WalOptions` | Default | Meaning |
|--------------|---------|---------|
| `sync` | `Sync::Flush` | `None`: leave buffering to the C library (loses the last writes on a process crash). `Flush`: hand every record to the operating system (survives a process crash). `Full`: also ask the OS to reach the disk (survives a power loss) |
| `compactAfterBytes` | 64 MiB | The log is compacted once it exceeds this size; 0 disables automatic compaction |

### Files

`<directory>/wal.cyn` — a sequence of records, one per transaction that writes something:

| Field | Type | Notes |
|-------|------|-------|
| magic | `u32` | `0x4C575943` (the bytes `C Y W L`) |
| length | `u32` | Payload size, at most 256 MiB |
| payload | `length` bytes | Below |
| checksum | `u64` | XXH64 of the payload, seeded with `length` |

Payload: `u64` sequence after the transaction, `varU` write count, then per write: `u8` type
(`DbOp::Type`: 0 `Put`, 1 `Delete`), `str` table, `str` key, `u64` version (0 for a delete),
`bytes` value (empty for a delete). `Check` operations are not journaled; a transaction made only
of checks appends nothing.

`<directory>/snapshot.cyn` — the whole store at the last compaction: `u32` magic `0x4E535943`
(`C Y S N`), `u64` sequence, `u64` record count, then per record `str` table, `str` key, `u64`
version, `bytes` value; finally a `u64` XXH64 (seed 0) of everything before it.

Integers are little-endian; `str`, `bytes` and `varU` are the encodings of
[WireProtocolOnCyTransport.md](WireProtocolOnCyTransport.md).

### Commit order

Validate, journal, apply: the preconditions are checked first (a refused transaction leaves no
trace), the record is appended and flushed according to `sync`, and only then is the in-memory
store modified. If the record cannot be written the transaction fails with `IoError` and is not
applied. Part of that record may then be in the file, so the database closes its log and refuses
every further write with `IoError`: nothing is ever appended behind a damaged record. Reads keep
working. Reopening the directory cuts the damaged tail off (recovery rule 5) and resumes; a
successful `compact()` also starts a fresh log.

### Recovery (`WalFileDb::open`)

1. A leftover `snapshot.tmp` (a compaction that did not finish) is deleted.
2. The snapshot, if present, is loaded. If it is truncated, has the wrong magic or fails its
   checksum, `open` fails with `Corrupted`: a damaged snapshot is never loaded as if it were good.
3. The log is replayed record by record. A record is applied only if it is whole, its magic and
   checksum are right and its payload parses exactly — and then all of its writes are applied
   together. A transaction is recovered entirely or not at all.
4. Records whose sequence is not above the store's (already contained in the snapshot) are skipped.
5. Replay stops at the first record that fails any of these checks. Everything from that point to
   the end of the file is discarded and the file is truncated there, so that new records follow the
   last good one. `recovery()` reports it (`WalRecoveryInfo::tailDiscarded`, `discardedBytes`),
   along with `snapshotRecords` and `walTransactions`.

Rule 5 is the right behaviour for a torn or corrupt *tail* (the process died while writing the last
record). It also means that damage in the middle of the log discards every later transaction:
check `recovery()` after opening.

### Compaction

`compact()` (also triggered automatically after a commit once the log exceeds `compactAfterBytes`)
writes the whole store to `snapshot.tmp`, renames it over `snapshot.cyn`, then empties the log. A
crash between the rename and the truncation is harmless: the log then holds records the snapshot
already contains, which recovery skips (rule 4).

### Limits

- The data set must fit in memory, and compaction serialises all of it while holding the store's
  mutex.
- One process at a time may open a directory. Nothing enforces it (there is no lock file).
- Versions restart from the recovered sequence, so they keep growing across restarts.

## AsyncDbService

The only way game code should talk to a database. Each service owns one worker thread.

```cpp
auto db = std::make_shared<AsyncDbService>(backend);          // AsyncDbOptions
db->get("players", "p42", [](Result<DbRecord> record) { /* runs in pump() */ });
db->batchTransaction({DbOp::put("inv", "alice", aliceVersion, gold),
                      DbOp::put("inv", "bob", bobVersion, sword)},
                     [](Status status, std::size_t failedIndex) { /* all or nothing */ });
// at the start of every tick:
db->pump(now);
```

- **Requests return at once.** `get`, `putCas`, `del`, `batchTransaction` and `query` queue a
  request; the worker executes it against the backend, however long that takes.
- **Callbacks run in `pump()`**, on the thread that calls it. `pump(now, maxCallbacks)` never
  blocks on the backend and returns the number of callbacks run.
- **Priorities.** Three queues (`DbPriority::High`, `Normal`, `Low`); the worker always takes the
  most urgent request available, and requests of the same priority execute in submission order.
  Defaults: `batchTransaction` is `High`, `get` / `putCas` / `del` are `Normal`, `query` is `Low`.
- **Bounded queue.** Beyond `AsyncDbOptions::maxQueued` (default 100000) a request is refused and
  its callback receives `BufferFull`.
- One worker means requests are executed one at a time: a slow call delays the ones behind it, not
  the tick.

### Write-behind

State that changes all the time is not written on every change.
`writeBehind(table, key, value, guard)` only marks the record dirty with its newest value.

- **Coalescing.** The newest value replaces the previous one; a record modified a hundred times
  between two flushes costs one write.
- **Flush.** `pump()` starts a flush when records are dirty and `flushIntervalUs` (default 1 s)
  elapsed since the previous periodic flush (or since the first `pump()`). `flush(done, priority)` forces one; `done` receives the first
  failure, if any. A flush is one job (of `Normal` priority unless another is given) that writes
  every record that was dirty when it started. Submitting it at the priority of other requests
  places it before the ones submitted after it, which is how the lease keeper gets queued states
  written before it changes a lease. `peekDirty(table, key, value)` returns the newest unflushed value.
- **Guards.** A record may carry a `DbGuard { table, key, version }`: the flush then writes it in a
  transaction that first checks that the guard record is still at that version. A node that lost
  its lease has its late writes rejected by the database itself.
- **Retry.** When a write fails with `Unavailable`, `Timeout` or `IoError`, the record stays dirty
  (unless a newer value arrived meanwhile) and is tried again at the next flush
  (`AsyncDbStats::writeBehindRetried`).
- **Rejection.** Any other failure drops the record and calls
  `onWriteBehindError(table, key, reason)` from `pump()`; a guarded record refused by its guard is
  reported as `LeaseLost` (`AsyncDbStats::writeBehindRejected`).
- Write-behind writes are unconditional on the record itself (`kAnyVersion`); only the guard
  protects them. Use `putCas` or a transaction when the record's own version matters.

### Shutdown

`shutdown()` (also run by the destructor) stops accepting requests, flushes the dirty records when
`AsyncDbOptions::flushOnShutdown` is true (the default), lets the worker finish the queue and joins
it. Callbacks of requests completed during shutdown are only delivered if `pump()` is called
afterwards. `idle()` is true when nothing is queued, running, waiting to be pumped or dirty;
`stats()` returns `AsyncDbStats`.

## DistributedLease

A lease answers "who may write this resource?", and the answer is kept by the database so that two
servers can never both believe they own it.

The lease of a resource is one record in `LeaseConfig::table` (default `"cynodyr.leases"`), keyed
by the resource name, holding the holder's `NodeId`, an **epoch** and an expiry time. A
`LeaseToken` is the proof of holding it as of the last operation:

| `LeaseToken` field | Meaning |
|--------------------|---------|
| `resource`, `holder` | What is held, by which node |
| `epoch` | Starts at 1 and grows every time the lease changes hands (takeover or transfer); unchanged by a renewal |
| `version` | Version of the lease record: the **fencing token** |
| `expiresAtUs` | `now + LeaseConfig::durationUs` (default 5 s) at the last operation |

Operations (all asynchronous, at `High` priority; `LeaseLost` means "the lease is not yours"):

- `acquire(resource, now, cb)` succeeds when the lease is free, expired, or already held by this
  node. Held and not expired by another node: `LeaseLost`. The write is a compare-and-set on the
  record that was read, so two nodes racing for an expired lease cannot both win.
- `renew(token, now, cb)` extends the expiry. Because it rewrites the record, **the record's
  version changes: the old token is dead** and the returned one must be used from then on.
- `transfer(token, to, now, cb)` hands the lease to another node in one write (epoch + 1). There is
  no instant at which the lease is free. The callback receives the *new holder's* token, to be
  delivered to it.
- `release(token, cb)` deletes the record; `LeaseLost` when it was not held any more.

**Fencing.** Every write of the protected data is made conditional on the lease record still having
the token's version:

- `guard(token)` returns the `DbOp::check` to put in a transaction;
- `guardedPut(token, table, key, value, cb)` is that transaction for one record (`LeaseLost` when
  the guard fails);
- `writeBehindGuard(token)` returns the `DbGuard` for `AsyncDbService::writeBehind`.

A node cut off from the mesh stops renewing. Once its lease expires another node acquires it, the
lease record changes, and whatever the isolated node still tries to write is rejected by the
database, whatever that node believes.

Two things to know:

- **Time is passed in by the caller.** Expiry is only evaluated by `acquire`, against the `now` of
  the acquiring node; guarded writes check the record's version, not the clock. Nodes must
  therefore agree on time to well within the lease duration. `monotonicNowUs()` is a per-process
  steady clock: it is fine in tests where every node lives in one process, but nodes on different
  machines need a shared time source (the database's clock, or synchronised wall clocks).
- **A renewal or a transfer invalidates guards already queued.** A write-behind record carries the
  guard it was given when `writeBehind` was called. If the lease record changes before that record
  is flushed, the flush is refused with `LeaseLost`. Code that uses `DistributedLease` and
  `writeBehindGuard` directly must therefore flush what it queued before renewing or transferring
  (`AsyncDbService::flush` at `DbPriority::High`, submitted before the lease operation), and queue
  later states under the new token. `EntityLeaseKeeper` does this itself (below).

## EntityLeaseKeeper

`EntityLeaseKeeper` manages the leases and the durable state of the persistent entities one
`SimNode` simulates. The lease resource and the storage key of an entity are both
`keyOf(entity)` (`"entity/"` followed by the id as 16 hexadecimal digits); entities are stored in
the table given at construction (default `"cynodyr.entities"`) in the snapshot full-state encoding
(`encodeEntity` / `decodeEntity`). It is single-threaded, like the `SimNode` it serves.

| Method | Purpose |
|--------|---------|
| `own(entity, now, done)` | Acquire the lease when the node starts simulating the entity |
| `save(entity, data)` | Queue the state for the next write-behind flush, guarded by the lease. `PermissionDenied` without the lease |
| `saveNow(entity, data, done)` | Write it now, guarded: the durable form of `save` |
| `renewAll(now)` | Renew every lease held; call it a few times per lease duration. A lease found lost is dropped and reported through `onLeaseLost` |
| `preCommit(entity, to, data, now, done)` | The durable step of a handoff: guarded write of the state, then transfer of the lease to `to` |
| `adopt(entity, extra)` | Destination of a handoff: take the transferred lease out of the commit |
| `forget(entity)` | Release the lease (the entity was destroyed) |

The keeper keeps queued states and lease changes in step, so that a renewal or a transfer never
turns a legitimate save into a `LeaseLost` rejection:

- `renewAll` first flushes what `save` queued so far (a flush at `DbPriority::High`, submitted
  before the renewals and therefore executed before them, under the tokens the records were queued
  with), then renews. Leases being transferred are skipped.
- A `save` that arrives while the entity's lease is being renewed is held back; when the renewal
  answers, the newest held state is queued under the token then in force (or dropped with the
  lease if it was lost).
- `preCommit` also flushes first, then writes and transfers. While that is in progress a `save` of
  the entity returns `Ok` and is ignored: the handoff has written the entity and its next owner
  saves it from then on.
- `preCommit` on an entity whose lease is being renewed (or already being transferred) completes
  at once with `Unavailable`; without the lease, with `LeaseLost`. Either aborts the handoff, which
  the node retries after `SimNodeConfig::handoffRetryUs`.

The flushes above flush every dirty record of the `AsyncDbService`, not only the keeper's.

### Wiring into the mesh handoff

The handoff of [ServerMeshing.md](ServerMeshing.md) has a hook between `PrepareAck` and `Commit`.
This is the wiring used by `tests/DatabasePersistenceRegression.cpp`:

```cpp
struct Node {
    std::unique_ptr<SimNode> sim;
    std::shared_ptr<AsyncDbService> db;
    std::unique_ptr<EntityLeaseKeeper> keeper;
    int acquired{0};
};
node->db = std::make_shared<AsyncDbService>(database);            // the database every node shares
node->keeper = std::make_unique<EntityLeaseKeeper>(node->db, id, leaseConfig);   // id: this node's NodeId
Node *raw = node.get();

// The two lines that tie the database to the mesh:
raw->sim->callbacks.preCommit = [raw](NetEntityId entity, NodeId to, AuthorityHandoff::PreCommitDone done) {
    raw->keeper->preCommit(entity, to, raw->sim->world().find(entity)->data, monotonicNowUs(), std::move(done));
};
raw->sim->callbacks.onEntityAcquired = [raw](NetEntityId entity, NodeId, std::span<const std::uint8_t> extra) {
    raw->acquired += raw->keeper->adopt(entity, extra) ? 1 : 0;
};

// A persistent entity: take its lease before simulating it.
EntityData data;
data.flags = EntityFlags::Persistent;
const NetEntityId entity = node->sim->spawn(data).id;
node->keeper->own(entity, monotonicNowUs(), [](Status acquired) { /* LeaseLost: someone else has it */ });

// Every tick: database callbacks first, then the simulation.
node->db->pump(now);
node->sim->tick(now, [&](Tick) {
    if (const NetEntity *e = node->sim->world().find(entity); e != nullptr && node->sim->isAuthoritative(entity)) {
        /* simulate */
        (void)node->keeper->save(entity, e->data);                // write-behind, guarded by the lease
    }
});
```

What happens during a handoff:

1. The source receives `PrepareAck` and its `preCommit` callback runs. The keeper flushes what was
   queued, writes the entity's state under the source's lease (`guardedPut`), then transfers the
   lease.
2. On success the keeper no longer holds the lease and `done(Ok, extra)` is called with the new
   holder's token serialised in `extra`. The handoff commits; `extra` travels in the `Commit`.
3. The destination's `onEntityAcquired` calls `adopt`, which accepts the token only if it names
   this node and this entity. From then on the destination's saves are guarded by its own token.
4. If the database write or the transfer fails (database down, lease lost), `done` receives the
   error, the handoff is aborted and rolled back: the source still simulates the entity and still
   holds its lease. The node retries later (`SimNodeConfig::handoffRetryUs`).

`done` is invoked from `AsyncDbService::pump()`, that is on the tick thread, as the handoff
requires (or immediately, when the keeper refuses). `HandoffConfig::preCommitTimeoutUs` defaults to
0: the handoff waits for the hook as long as it takes, because abandoning a lease transfer that may
still succeed would leave the entity simulated on the source and leased to the destination. If you
set a timeout, that is the risk you accept.

One such case remains whatever the timeout: **the destination is lost while, or after, the lease
is transferred to it.** The handoff is cancelled or its `Commit` is bounced
(see [ServerMeshing.md](ServerMeshing.md)), the source keeps or takes back the entity, but the
lease record names the lost node. `adopt` returns false for the bounced token, `save` returns
`PermissionDenied`, and the source must call `own` again once that lease has expired
(`LeaseConfig::durationUs`). Until then the entity is simulated but not saved. An entity handed to
a survivor by `ReplicationLayer::adoptOrphans` arrives without a token for the same reason: call
`own` for it, and expect `LeaseLost` until the lost node's lease expires.

## Implementing a SQL or Redis backend

The CMake option `CYNODYR_ENABLE_DB_SQL` builds the target `CyNodyr::DbSql` from
`src/bridges/DbSql.cpp`. That file is not part of this release (enabling the option without it is a
configuration error), and the target as declared links only `CyNodyr::Core`: add the
`find_package` and link line of your client library next to it. The work is to implement
`IDatabaseBackend`; everything above it (`AsyncDbService`, leases, the keeper) is unchanged.

What the adapter must guarantee:

- **One version sequence for the whole store**, assigned by the database on every put, also
  advanced by deletes, never reused: a `SEQUENCE` in PostgreSQL, a single-row counter updated in
  the same transaction in SQLite, an `INCR` key inside the script in Redis. Do not use per-row
  counters: a record deleted and recreated must not see an old version again.
- **`putCas` and `del` are single atomic statements or transactions** that compare the stored
  version with `expectedVersion`, honouring `kNoVersion` (insert only) and `kAnyVersion` (upsert),
  and return `VersionConflict` / `NotFound` as the contract specifies.
- **`batchTransaction` is one database transaction**: check every precondition, report the index of
  the first that fails, reject two writes of the same record with `InvalidArgument`, and apply all
  or nothing. In Redis this is a Lua script (or `WATCH` / `MULTI`) over the keys involved.
- **`query` orders keys bytewise** and filters by prefix (a range scan from the prefix).
- **Error mapping.** Report a lost connection as `Unavailable` and a timeout as `Timeout`: these
  are the codes the write-behind flush retries. Report anything that is not transient as a
  different code, or the record will be retried forever.
- **Thread-safety.** Calls arrive from `AsyncDbService` workers, and several services may share one
  backend object.
- `flush()` returns once everything acknowledged is durable (a no-op when every transaction already
  commits durably).

`backendContract()` in `tests/DatabasePersistenceRegression.cpp` exercises the whole contract
against any `IDatabaseBackend &`; run it on the new adapter before trusting it with leases.
