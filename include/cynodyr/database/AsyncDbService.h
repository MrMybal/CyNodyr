#pragma once

/// @file AsyncDbService.h
/// The only way game code talks to a database: asynchronously. A tick never waits for storage.
///
/// Requests are queued (three priorities) and executed by a worker thread against an
/// IDatabaseBackend, which may take milliseconds or fail. Their results come back as callbacks run
/// by pump(), which the tick thread calls at the start of each tick: callbacks therefore run on the
/// tick thread and need no lock.
///
/// Write-behind. State that changes all the time (positions, health) is not written on every
/// change: writeBehind() only marks the record dirty with its newest value, and the dirty records
/// are flushed together every `flushIntervalUs`. A record modified a hundred times between two
/// flushes costs one write (dirty coalescing). A write-behind record can carry a guard, a version
/// another record must still have (a DistributedLease): a node that lost its lease has its late
/// writes rejected by the database itself.
///
/// Ordering: requests of the same priority execute in the order they were submitted.

#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/database/DatabaseBackend.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace cynodyr {

enum class DbPriority : std::uint8_t {
    High = 0,   ///< Trades, purchases, handoffs: what a player is waiting for.
    Normal = 1,
    Low = 2,    ///< Analytics, bulk loads.
};

struct AsyncDbOptions {
    std::size_t maxQueued{100'000};    ///< Requests refused with BufferFull beyond this backlog.
    TimeUs flushIntervalUs{1'000'000}; ///< Period of the write-behind flush.
    bool flushOnShutdown{true};        ///< Write the dirty records before the worker stops.
};

/// A precondition attached to a write: record (`table`, `key`) must still be at `version`.
struct DbGuard {
    std::string table;
    std::string key;
    std::uint64_t version{0};
};

struct AsyncDbStats {
    std::uint64_t submitted{0};
    std::uint64_t completed{0};
    std::uint64_t failed{0};
    std::uint64_t refused{0};             ///< Requests refused because the queue was full.
    std::uint64_t writeBehindRequests{0}; ///< writeBehind() calls.
    std::uint64_t writeBehindWrites{0};   ///< Backend writes they turned into.
    std::uint64_t writeBehindRejected{0}; ///< Flushes refused by a guard or a version conflict.
    std::uint64_t writeBehindRetried{0};  ///< Flushes put back because the backend was unavailable.
    std::size_t queueDepth{0};
    std::size_t maxQueueDepth{0};
    std::size_t dirty{0};
    double worstBackendMs{0.0};           ///< Slowest single backend call.
};

class AsyncDbService {
public:
    explicit AsyncDbService(std::shared_ptr<IDatabaseBackend> backend, const AsyncDbOptions &options = {});
    ~AsyncDbService();
    AsyncDbService(const AsyncDbService &) = delete;
    AsyncDbService &operator=(const AsyncDbService &) = delete;

    // --- Requests: return at once; the callback runs in pump() -----------------------------------------

    void get(std::string table, std::string key, std::function<void(Result<DbRecord>)> callback,
             DbPriority priority = DbPriority::Normal);
    void putCas(std::string table, std::string key, std::uint64_t expectedVersion, std::vector<std::uint8_t> value,
                std::function<void(Result<std::uint64_t>)> callback = {}, DbPriority priority = DbPriority::Normal);
    void del(std::string table, std::string key, std::uint64_t expectedVersion = kAnyVersion,
             std::function<void(Status)> callback = {}, DbPriority priority = DbPriority::Normal);
    /// All or nothing. `failedIndex` is the operation whose precondition failed.
    void batchTransaction(std::vector<DbOp> ops, std::function<void(Status, std::size_t failedIndex)> callback = {},
                          DbPriority priority = DbPriority::High);
    void query(std::string table, std::string keyPrefix, std::size_t limit,
               std::function<void(Result<std::vector<DbEntry>>)> callback, DbPriority priority = DbPriority::Low);

    // --- Write-behind ----------------------------------------------------------------------------------

    /// Marks (`table`, `key`) dirty with `value`: the newest value wins, older ones are never written.
    void writeBehind(std::string table, std::string key, std::vector<std::uint8_t> value,
                     std::optional<DbGuard> guard = std::nullopt);
    /// The newest value passed to writeBehind() that is not flushed yet, if any.
    [[nodiscard]] bool peekDirty(const std::string &table, const std::string &key, std::vector<std::uint8_t> &value) const;
    /// Flushes the dirty records now. `done` runs in pump() once they are all written or rejected;
    /// its status is the first failure, if any.
    void flush(std::function<void(Status)> done = {}, DbPriority priority = DbPriority::Normal);
    /// A write-behind record could not be written: rejected by its guard (LeaseLost, VersionConflict)
    /// and dropped, or given up at shutdown. Runs in pump().
    std::function<void(const std::string &table, const std::string &key, ErrorCode reason)> onWriteBehindError;

    // --- Tick integration ------------------------------------------------------------------------------

    /// Runs the callbacks of the requests that completed, and starts a write-behind flush when one
    /// is due. Never blocks on the backend. @return the number of callbacks run.
    std::size_t pump(TimeUs now, std::size_t maxCallbacks = static_cast<std::size_t>(-1));

    /// True when nothing is queued, running or waiting to be pumped, and nothing is dirty.
    [[nodiscard]] bool idle() const;
    [[nodiscard]] AsyncDbStats stats() const;
    [[nodiscard]] IDatabaseBackend &backend() noexcept;

    /// Stops accepting requests, lets the worker finish what is queued (and flush the dirty records
    /// when configured), then joins it. Callbacks still pending can be pumped afterwards. Idempotent.
    void shutdown();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace cynodyr
