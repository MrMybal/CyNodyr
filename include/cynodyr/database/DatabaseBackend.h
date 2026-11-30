#pragma once

/// @file DatabaseBackend.h
/// The contract of a server-side database, as CyNodyr needs it: a versioned key-value store with
/// optimistic concurrency and atomic multi-record transactions.
///
///   get / putCas / del   every record carries a version; a write names the version it expects and
///                        fails with VersionConflict when the record changed meanwhile. Two servers
///                        that both read an inventory and both try to give its item away cannot
///                        both succeed: that is the anti-duplication guarantee.
///   batchTransaction     several writes and checks applied all together or not at all: a trade
///                        between two players moves the item or does nothing, crash included.
///   query                records of a table by key prefix.
///
/// The interface is synchronous and may block: it is called from the worker of AsyncDbService, never
/// from a tick. Implementations must be thread-safe.
///
/// Built-in backends: InMemoryDb (tests, CI, fault injection) and WalFileDb (crash-safe file store,
/// no dependency). SQL and Redis adapters implement the same interface in CyNodyr::DbSql.

#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cynodyr {

/// Expected version meaning "the record must not exist" (create only).
inline constexpr std::uint64_t kNoVersion = 0;
/// Expected version meaning "whatever is there" (unconditional).
inline constexpr std::uint64_t kAnyVersion = ~std::uint64_t{0};

struct DbRecord {
    std::vector<std::uint8_t> value;
    /// Assigned by the store on every write, from one growing sequence: a version is never reused,
    /// not even after the record was deleted and created again.
    std::uint64_t version{0};

    friend bool operator==(const DbRecord &, const DbRecord &) = default;
};

struct DbEntry {
    std::string key;
    DbRecord record;
    friend bool operator==(const DbEntry &, const DbEntry &) = default;
};

/// One step of a transaction.
struct DbOp {
    enum class Type : std::uint8_t {
        Put,    ///< Write `value` if the record's version is `expectedVersion`.
        Delete, ///< Delete the record if its version is `expectedVersion`.
        Check,  ///< Write nothing; the transaction fails unless the version is `expectedVersion`.
    };
    Type type{Type::Put};
    std::string table;
    std::string key;
    std::uint64_t expectedVersion{kAnyVersion};
    std::vector<std::uint8_t> value;

    [[nodiscard]] static DbOp put(std::string table, std::string key, std::uint64_t expectedVersion,
                                  std::vector<std::uint8_t> value) {
        return {Type::Put, std::move(table), std::move(key), expectedVersion, std::move(value)};
    }
    [[nodiscard]] static DbOp del(std::string table, std::string key, std::uint64_t expectedVersion = kAnyVersion) {
        return {Type::Delete, std::move(table), std::move(key), expectedVersion, {}};
    }
    [[nodiscard]] static DbOp check(std::string table, std::string key, std::uint64_t expectedVersion) {
        return {Type::Check, std::move(table), std::move(key), expectedVersion, {}};
    }
};

class IDatabaseBackend {
public:
    virtual ~IDatabaseBackend() = default;

    /// @return the record, or NotFound.
    virtual Result<DbRecord> get(std::string_view table, std::string_view key) = 0;

    /// Compare-and-set. @return the new version, or VersionConflict when the record's version is
    /// not `expectedVersion` (kNoVersion: it exists already; kAnyVersion never conflicts).
    virtual Result<std::uint64_t> putCas(std::string_view table, std::string_view key, std::uint64_t expectedVersion,
                                         std::span<const std::uint8_t> value) = 0;

    /// @return Ok, NotFound, or VersionConflict.
    virtual Status del(std::string_view table, std::string_view key, std::uint64_t expectedVersion = kAnyVersion) = 0;

    /// Applies every operation, or none. On failure `failedIndex`, when given, receives the index
    /// of the first operation whose precondition did not hold.
    /// @return Ok, VersionConflict, NotFound (deleting a record that does not exist),
    ///         InvalidArgument (a record written twice in one transaction).
    virtual Status batchTransaction(std::span<const DbOp> ops, std::size_t *failedIndex = nullptr) = 0;

    /// Records of `table` whose key starts with `keyPrefix`, in key order, at most `limit`.
    virtual Result<std::vector<DbEntry>> query(std::string_view table, std::string_view keyPrefix,
                                               std::size_t limit) = 0;

    /// Makes everything acknowledged so far durable.
    virtual Status flush() = 0;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
};

/// The versioned key-value core shared by the built-in backends. Not thread-safe: the owner locks.
class MemoryStore {
public:
    struct AppliedWrite {
        DbOp::Type type;
        const DbOp *op;
        std::uint64_t version; ///< Version given to a Put; 0 for a Delete.
    };

    [[nodiscard]] Result<DbRecord> get(std::string_view table, std::string_view key) const;

    /// Checks every precondition without changing anything.
    [[nodiscard]] Status validate(std::span<const DbOp> ops, std::size_t *failedIndex) const;

    /// Validates, then applies all the operations. `applied`, when given, lists the writes with
    /// the versions they received (what a journal must record).
    Status apply(std::span<const DbOp> ops, std::size_t *failedIndex = nullptr,
                 std::vector<AppliedWrite> *applied = nullptr);

    /// Replays a journaled write with the version it had; no precondition.
    void replayPut(std::string_view table, std::string_view key, std::uint64_t version,
                   std::span<const std::uint8_t> value);
    void replayDelete(std::string_view table, std::string_view key);

    [[nodiscard]] std::vector<DbEntry> query(std::string_view table, std::string_view keyPrefix,
                                             std::size_t limit) const;

    [[nodiscard]] std::uint64_t sequence() const noexcept { return sequence_; }
    void setSequence(std::uint64_t sequence) noexcept { sequence_ = sequence; }
    [[nodiscard]] std::size_t recordCount() const noexcept;
    void clear();

    /// Visits every record: `fn(table, key, record)`.
    void forEach(const std::function<void(const std::string &, const std::string &, const DbRecord &)> &fn) const;

private:
    using Table = std::map<std::string, DbRecord, std::less<>>;
    std::map<std::string, Table, std::less<>> tables_;
    std::uint64_t sequence_{0};
};

} // namespace cynodyr
