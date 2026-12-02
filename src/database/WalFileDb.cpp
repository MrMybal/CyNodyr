#include <cynodyr/database/WalFileDb.h>
#include "Trace.h"

#include <cynodyr/core/Hash.h>
#include <cynodyr/core/NetSerializer.h>

#include <cstdio>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#    include <io.h>
#else
#    include <unistd.h>
#endif

namespace cynodyr {

namespace {

constexpr std::uint32_t kWalMagic = 0x4C575943u;      // "CYWL"
constexpr std::uint32_t kSnapshotMagic = 0x4E535943u; // "CYSN"
constexpr std::uint32_t kMaxRecordSize = 256u << 20;
constexpr std::size_t kMaxNameSize = 4096;
constexpr std::size_t kMaxValueSize = 64u << 20;

[[nodiscard]] std::FILE *openFile(const std::filesystem::path &path, const char *mode) {
#if defined(_WIN32)
    std::FILE *file = nullptr;
    const std::wstring wideMode(mode, mode + std::char_traits<char>::length(mode));
    return _wfopen_s(&file, path.c_str(), wideMode.c_str()) == 0 ? file : nullptr;
#else
    return std::fopen(path.c_str(), mode);
#endif
}

[[nodiscard]] bool syncToDisk(std::FILE *file) {
#if defined(_WIN32)
    return _commit(_fileno(file)) == 0;
#else
    return fsync(fileno(file)) == 0;
#endif
}

/// Reads a whole file. @return false when it cannot be opened (a missing file is not an error:
/// `exists` tells them apart).
[[nodiscard]] bool readAll(const std::filesystem::path &path, std::vector<std::uint8_t> &out, bool &exists) {
    std::error_code ec;
    exists = std::filesystem::exists(path, ec);
    out.clear();
    if (!exists) {
        return true;
    }
    std::FILE *file = openFile(path, "rb");
    if (file == nullptr) {
        return false;
    }
    std::uint8_t chunk[64 * 1024];
    for (;;) {
        const std::size_t n = std::fread(chunk, 1, sizeof chunk, file);
        out.insert(out.end(), chunk, chunk + n);
        if (n < sizeof chunk) {
            break;
        }
    }
    const bool ok = std::ferror(file) == 0;
    std::fclose(file);
    return ok;
}

} // namespace

struct WalFileDb::File {
    std::FILE *handle{nullptr};
    ~File() {
        if (handle != nullptr) {
            std::fclose(handle);
        }
    }
};

WalFileDb::WalFileDb(std::filesystem::path directory, const WalOptions &options)
    : directory_(std::move(directory)), options_(options) {}

WalFileDb::~WalFileDb() {
    std::lock_guard lock(mutex_);
    if (wal_ && wal_->handle != nullptr) {
        std::fflush(wal_->handle);
    }
}

Result<std::shared_ptr<WalFileDb>> WalFileDb::open(const std::filesystem::path &directory, const WalOptions &options) {
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec || !std::filesystem::is_directory(directory, ec)) {
        return ErrorCode::IoError;
    }
    std::shared_ptr<WalFileDb> db(new WalFileDb(directory, options));
    if (const Status status = db->recover(); !status) {
        return status;
    }
    return db;
}

Status WalFileDb::recover() {
    std::lock_guard lock(mutex_);
    store_.clear();
    recovery_ = {};
    std::error_code ec;
    // A snapshot written aside but never renamed belongs to a compaction that did not finish.
    std::filesystem::remove(directory_ / "snapshot.tmp", ec);

    // --- Snapshot ------------------------------------------------------------------------------------
    std::vector<std::uint8_t> bytes;
    bool exists = false;
    if (!readAll(snapshotPath(), bytes, exists)) {
        return ErrorCode::IoError;
    }
    if (exists) {
        if (bytes.size() < 28) {
            return ErrorCode::Corrupted;
        }
        const std::span<const std::uint8_t> body(bytes.data(), bytes.size() - 8);
        ByteReader tail(std::span<const std::uint8_t>(bytes.data() + body.size(), 8));
        if (tail.u64() != xxh64(body)) {
            return ErrorCode::Corrupted;
        }
        ByteReader in(body);
        const std::uint32_t magic = in.u32();
        const std::uint64_t sequence = in.u64();
        const std::uint64_t count = in.u64();
        if (magic != kSnapshotMagic) {
            return ErrorCode::Corrupted;
        }
        for (std::uint64_t i = 0; i < count; ++i) {
            const std::string table = in.str(kMaxNameSize);
            const std::string key = in.str(kMaxNameSize);
            const std::uint64_t version = in.u64();
            const auto value = in.bytes(kMaxValueSize);
            if (!in.ok()) {
                return ErrorCode::Corrupted;
            }
            store_.replayPut(table, key, version, value);
        }
        store_.setSequence(sequence);
        recovery_.snapshotRecords = static_cast<std::size_t>(count);
    }

    // --- Log -----------------------------------------------------------------------------------------
    if (!readAll(walPath(), bytes, exists)) {
        return ErrorCode::IoError;
    }
    std::size_t good = 0; // end of the last whole record
    while (bytes.size() - good >= 16) {
        ByteReader header(std::span<const std::uint8_t>(bytes.data() + good, 8));
        const std::uint32_t magic = header.u32();
        const std::uint32_t length = header.u32();
        if (magic != kWalMagic || length > kMaxRecordSize || bytes.size() - good - 16 < length) {
            break; // torn: the process died while writing this record
        }
        const std::span<const std::uint8_t> payload(bytes.data() + good + 8, length);
        ByteReader checksum(std::span<const std::uint8_t>(bytes.data() + good + 8 + length, 8));
        if (checksum.u64() != xxh64(payload, length)) {
            break; // corrupt
        }
        ByteReader in(payload);
        const std::uint64_t sequenceAfter = in.u64();
        const std::uint64_t count = in.varU();
        struct Replayed {
            std::uint8_t type;
            std::string table;
            std::string key;
            std::uint64_t version;
            std::vector<std::uint8_t> value;
        };
        std::vector<Replayed> ops;
        for (std::uint64_t i = 0; i < count && in.ok(); ++i) {
            Replayed op;
            op.type = in.u8();
            op.table = in.str(kMaxNameSize);
            op.key = in.str(kMaxNameSize);
            op.version = in.u64();
            const auto value = in.bytes(kMaxValueSize);
            op.value.assign(value.begin(), value.end());
            ops.push_back(std::move(op));
        }
        if (!in.ok() || !in.atEnd()) {
            break; // a checksummed record that does not parse: treat it like corruption
        }
        // Whole and verified: only now does the transaction touch the store, all of it at once.
        if (sequenceAfter > store_.sequence()) { // older ones are already in the snapshot
            for (const Replayed &op : ops) {
                if (op.type == static_cast<std::uint8_t>(DbOp::Type::Put)) {
                    store_.replayPut(op.table, op.key, op.version, op.value);
                } else {
                    store_.replayDelete(op.table, op.key);
                }
            }
            store_.setSequence(sequenceAfter);
            ++recovery_.walTransactions;
        }
        good += 16 + static_cast<std::size_t>(length);
    }
    if (good < bytes.size()) {
        recovery_.tailDiscarded = true;
        recovery_.discardedBytes = bytes.size() - good;
        // Cut the damaged tail off, so that new records are appended after the last good one.
        std::filesystem::resize_file(walPath(), good, ec);
        if (ec) {
            return ErrorCode::IoError;
        }
    }
    walBytes_ = good;
    wal_ = std::make_unique<File>();
    wal_->handle = openFile(walPath(), "ab");
    return wal_->handle != nullptr ? Status{} : Status{ErrorCode::IoError};
}

Status WalFileDb::commit(std::span<const DbOp> ops, std::size_t *failedIndex, std::uint64_t *firstVersion) {
    std::lock_guard lock(mutex_);
    if (!wal_ || wal_->handle == nullptr) {
        return ErrorCode::IoError;
    }
    // Check first, journal second, apply last: a transaction that is refused leaves no trace, and one
    // that is applied is already in the log.
    if (const Status status = store_.validate(ops, failedIndex); !status) {
        return status;
    }
    std::uint64_t sequence = store_.sequence();
    ByteWriter payload(256);
    payload.u64(0); // sequenceAfter, patched below
    std::size_t writes = 0;
    for (const DbOp &op : ops) {
        writes += op.type != DbOp::Type::Check ? 1 : 0;
    }
    payload.varU(writes);
    for (const DbOp &op : ops) {
        if (op.type == DbOp::Type::Check) {
            continue;
        }
        ++sequence;
        payload.u8(static_cast<std::uint8_t>(op.type));
        payload.str(op.table);
        payload.str(op.key);
        payload.u64(op.type == DbOp::Type::Put ? sequence : 0);
        payload.bytes(op.type == DbOp::Type::Put ? std::span<const std::uint8_t>(op.value)
                                                 : std::span<const std::uint8_t>{});
    }
    if (writes > 0) {
        for (int i = 0; i < 8; ++i) {
            payload.buffer()[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(sequence >> (8 * i));
        }
        if (payload.size() > kMaxRecordSize) {
            return ErrorCode::TooLarge;
        }
        ByteWriter record(payload.size() + 16);
        record.u32(kWalMagic);
        record.u32(static_cast<std::uint32_t>(payload.size()));
        record.raw(payload.view());
        record.u64(xxh64(payload.view(), payload.size()));
        const bool written = std::fwrite(record.view().data(), 1, record.size(), wal_->handle) == record.size();
        bool durable = written;
        if (written && options_.sync != WalOptions::Sync::None) {
            durable = std::fflush(wal_->handle) == 0;
            if (durable && options_.sync == WalOptions::Sync::Full) {
                durable = syncToDisk(wal_->handle);
            }
        }
        if (!durable) {
            // Not acknowledged, not applied. Part of the record may be in the file: nothing more is
            // appended behind it. Reopening the database cuts the damaged tail off.
            std::fclose(wal_->handle);
            wal_->handle = nullptr;
            return ErrorCode::IoError;
        }
        walBytes_ += record.size();
    }
    std::vector<MemoryStore::AppliedWrite> applied;
    const Status status = store_.apply(ops, failedIndex, &applied);
    if (firstVersion != nullptr && !applied.empty()) {
        *firstVersion = applied.front().version;
    }
    if (status && options_.compactAfterBytes != 0 && walBytes_ > options_.compactAfterBytes) {
        (void)compactLocked();
    }
    return status;
}

Result<DbRecord> WalFileDb::get(std::string_view table, std::string_view key) {
    std::lock_guard lock(mutex_);
    return store_.get(table, key);
}

Result<std::uint64_t> WalFileDb::putCas(std::string_view table, std::string_view key, std::uint64_t expectedVersion,
                                        std::span<const std::uint8_t> value) {
    CYNODYR_SCOPE("WalFileDb::putCas");
    const DbOp op = DbOp::put(std::string(table), std::string(key), expectedVersion, {value.begin(), value.end()});
    std::uint64_t version = 0;
    if (const Status status = commit(std::span<const DbOp>(&op, 1), nullptr, &version); !status) {
        return status;
    }
    return version;
}

Status WalFileDb::del(std::string_view table, std::string_view key, std::uint64_t expectedVersion) {
    const DbOp op = DbOp::del(std::string(table), std::string(key), expectedVersion);
    return commit(std::span<const DbOp>(&op, 1), nullptr, nullptr);
}

Status WalFileDb::batchTransaction(std::span<const DbOp> ops, std::size_t *failedIndex) {
    CYNODYR_SCOPE("WalFileDb::batchTransaction");
    return commit(ops, failedIndex, nullptr);
}

Result<std::vector<DbEntry>> WalFileDb::query(std::string_view table, std::string_view keyPrefix, std::size_t limit) {
    std::lock_guard lock(mutex_);
    return store_.query(table, keyPrefix, limit);
}

Status WalFileDb::flush() {
    CYNODYR_SCOPE("WalFileDb::flush");
    std::lock_guard lock(mutex_);
    if (!wal_ || wal_->handle == nullptr) {
        return ErrorCode::IoError;
    }
    if (std::fflush(wal_->handle) != 0) {
        return ErrorCode::IoError;
    }
    return options_.sync == WalOptions::Sync::Full && !syncToDisk(wal_->handle) ? Status{ErrorCode::IoError} : Status{};
}

Status WalFileDb::compact() {
    std::lock_guard lock(mutex_);
    return compactLocked();
}

Status WalFileDb::compactLocked() {
    // 1. The whole store, written aside.
    ByteWriter body(1024);
    body.u32(kSnapshotMagic);
    body.u64(store_.sequence());
    body.u64(store_.recordCount());
    store_.forEach([&](const std::string &table, const std::string &key, const DbRecord &record) {
        body.str(table);
        body.str(key);
        body.u64(record.version);
        body.bytes(record.value);
    });
    const std::uint64_t checksum = xxh64(body.view());
    body.u64(checksum);
    const std::filesystem::path temporary = directory_ / "snapshot.tmp";
    std::FILE *file = openFile(temporary, "wb");
    if (file == nullptr) {
        return ErrorCode::IoError;
    }
    bool ok = std::fwrite(body.view().data(), 1, body.size(), file) == body.size();
    ok = ok && std::fflush(file) == 0;
    ok = ok && (options_.sync != WalOptions::Sync::Full || syncToDisk(file));
    std::fclose(file);
    if (!ok) {
        return ErrorCode::IoError;
    }
    // 2. Renamed over the previous snapshot: readers see the old one or the new one, never a mix.
    std::error_code ec;
    std::filesystem::rename(temporary, snapshotPath(), ec);
    if (ec) {
        return ErrorCode::IoError;
    }
    // 3. The log is now redundant. Dying before this line only means replaying records the snapshot
    //    already holds, which recovery skips.
    if (wal_ && wal_->handle != nullptr) {
        std::fclose(wal_->handle);
        wal_->handle = nullptr;
    }
    wal_ = std::make_unique<File>();
    wal_->handle = openFile(walPath(), "wb");
    walBytes_ = 0;
    return wal_->handle != nullptr ? Status{} : Status{ErrorCode::IoError};
}

std::uint64_t WalFileDb::walBytes() const {
    std::lock_guard lock(mutex_);
    return walBytes_;
}

std::size_t WalFileDb::recordCount() const {
    std::lock_guard lock(mutex_);
    return store_.recordCount();
}

} // namespace cynodyr
