#pragma once

/// @file WalFileDb.h
/// A crash-safe database backend in two files, with no dependency: usable out of the box, without
/// installing a database server.
///
/// Every transaction is appended to a write-ahead log as one record, protected by an XXH64
/// checksum, before it is acknowledged. After a crash the log is replayed up to the last record
/// that is whole: a transaction is recovered entirely or not at all, never half of it. Compaction
/// periodically writes the whole store to a snapshot file (written aside, then renamed over the
/// previous one) and empties the log.
///
///   <directory>/snapshot.cyn   the store at the last compaction
///   <directory>/wal.cyn        the transactions since
///
/// Record: u32 magic | u32 length | payload | u64 xxh64(payload, seed = length). One process at a
/// time may open a directory (this is the caller's responsibility: no lock file is taken). After a
/// write error the database refuses further writes until it is reopened (or compacted, which
/// starts a new log).

#include <cynodyr/database/DatabaseBackend.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>

namespace cynodyr {

struct WalOptions {
    enum class Sync : std::uint8_t {
        None,  ///< Leave buffering to the C library: fastest, loses the last writes on a process crash.
        Flush, ///< Hand every record to the operating system: survives a process crash.
        Full,  ///< Also ask the operating system to reach the disk: survives a power loss.
    };
    Sync sync{Sync::Flush};
    /// The log is compacted automatically once it exceeds this size. 0 disables automatic compaction.
    std::uint64_t compactAfterBytes{64ull << 20};
};

struct WalRecoveryInfo {
    std::size_t snapshotRecords{0};   ///< Records loaded from the snapshot.
    std::size_t walTransactions{0};   ///< Transactions replayed from the log.
    std::uint64_t discardedBytes{0};  ///< Bytes dropped at the end of the log (a torn or corrupt record).
    bool tailDiscarded{false};
};

class WalFileDb final : public IDatabaseBackend {
public:
    /// Opens (creating it if needed) the database stored in `directory`, and recovers it.
    /// @return the database, or IoError (the directory or a file cannot be used), or Corrupted
    ///         (the snapshot fails its checksum).
    [[nodiscard]] static Result<std::shared_ptr<WalFileDb>> open(const std::filesystem::path &directory,
                                                                 const WalOptions &options = {});
    ~WalFileDb() override;

    Result<DbRecord> get(std::string_view table, std::string_view key) override;
    Result<std::uint64_t> putCas(std::string_view table, std::string_view key, std::uint64_t expectedVersion,
                                 std::span<const std::uint8_t> value) override;
    Status del(std::string_view table, std::string_view key, std::uint64_t expectedVersion = kAnyVersion) override;
    Status batchTransaction(std::span<const DbOp> ops, std::size_t *failedIndex = nullptr) override;
    Result<std::vector<DbEntry>> query(std::string_view table, std::string_view keyPrefix, std::size_t limit) override;
    Status flush() override;
    [[nodiscard]] std::string_view name() const noexcept override { return "wal-file"; }

    /// Writes a snapshot of the whole store and empties the log.
    Status compact();

    /// What the last open() found.
    [[nodiscard]] const WalRecoveryInfo &recovery() const noexcept { return recovery_; }
    [[nodiscard]] std::uint64_t walBytes() const;
    [[nodiscard]] std::size_t recordCount() const;
    [[nodiscard]] const std::filesystem::path &directory() const noexcept { return directory_; }
    [[nodiscard]] std::filesystem::path walPath() const { return directory_ / "wal.cyn"; }
    [[nodiscard]] std::filesystem::path snapshotPath() const { return directory_ / "snapshot.cyn"; }

private:
    struct File;
    WalFileDb(std::filesystem::path directory, const WalOptions &options);
    Status recover();
    Status commit(std::span<const DbOp> ops, std::size_t *failedIndex, std::uint64_t *firstVersion);
    Status compactLocked();

    std::filesystem::path directory_;
    WalOptions options_;
    mutable std::mutex mutex_;
    MemoryStore store_;
    std::unique_ptr<File> wal_;
    std::uint64_t walBytes_{0};
    WalRecoveryInfo recovery_;
};

} // namespace cynodyr
