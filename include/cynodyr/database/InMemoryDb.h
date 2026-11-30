#pragma once

/// @file InMemoryDb.h
/// The in-memory database backend: the full IDatabaseBackend contract with nothing to install, plus
/// injectable latency and failures. It is what the tests and CI run on, and what proves that a
/// slow or failing database never stalls a tick or corrupts the world.

#include <cynodyr/database/DatabaseBackend.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace cynodyr {

class InMemoryDb final : public IDatabaseBackend {
public:
    InMemoryDb() = default;

    Result<DbRecord> get(std::string_view table, std::string_view key) override;
    Result<std::uint64_t> putCas(std::string_view table, std::string_view key, std::uint64_t expectedVersion,
                                 std::span<const std::uint8_t> value) override;
    Status del(std::string_view table, std::string_view key, std::uint64_t expectedVersion = kAnyVersion) override;
    Status batchTransaction(std::span<const DbOp> ops, std::size_t *failedIndex = nullptr) override;
    Result<std::vector<DbEntry>> query(std::string_view table, std::string_view keyPrefix, std::size_t limit) override;
    Status flush() override;
    [[nodiscard]] std::string_view name() const noexcept override { return "memory"; }

    // --- Fault injection -----------------------------------------------------------------------------

    /// Every operation takes this long (the calling thread sleeps), like a network round trip.
    void setLatency(std::chrono::microseconds latency) noexcept { latencyUs_.store(latency.count()); }
    /// While true every operation fails with Unavailable, as when the database is unreachable.
    void setUnavailable(bool unavailable) noexcept { unavailable_.store(unavailable); }
    /// The next `count` operations fail with `code`, without touching the data.
    void failNext(std::size_t count, ErrorCode code = ErrorCode::Unavailable) noexcept {
        failCode_.store(static_cast<std::uint8_t>(code));
        failNext_.store(count);
    }

    [[nodiscard]] std::uint64_t operations() const noexcept { return operations_.load(); }
    [[nodiscard]] std::uint64_t writes() const noexcept { return writes_.load(); }
    [[nodiscard]] std::size_t recordCount() const;

private:
    /// Applies latency and injected faults. @return the fault to report, or Ok.
    [[nodiscard]] ErrorCode enter();

    mutable std::mutex mutex_;
    MemoryStore store_;
    std::atomic<std::int64_t> latencyUs_{0};
    std::atomic<bool> unavailable_{false};
    std::atomic<std::size_t> failNext_{0};
    std::atomic<std::uint8_t> failCode_{static_cast<std::uint8_t>(ErrorCode::Unavailable)};
    std::atomic<std::uint64_t> operations_{0};
    std::atomic<std::uint64_t> writes_{0};
};

} // namespace cynodyr
