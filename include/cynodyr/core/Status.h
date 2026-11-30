#pragma once

/// @file Status.h
/// Error reporting without exceptions: ErrorCode, Status and Result<T>.

#include <CyTransport/Types.hpp>

#include <cassert>
#include <cstdint>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace cynodyr {

enum class ErrorCode : std::uint8_t {
    Ok = 0,
    InvalidArgument,
    OutOfRange,
    Malformed,        ///< A received frame violates the wire format or a bound.
    NotFound,
    AlreadyExists,
    PermissionDenied, ///< The sender is not allowed to do this (ownership, authority).
    RateLimited,      ///< Anti-flood: the sender exceeded its budget.
    VersionConflict,  ///< Optimistic concurrency: the record changed since it was read.
    LeaseLost,        ///< The distributed lease is held by someone else, or expired.
    Unavailable,      ///< The service (database, node) cannot answer now; retry later.
    Timeout,
    Disconnected,
    BufferFull,
    TooLarge,
    NotSupported,
    Aborted,          ///< A transaction or a handoff was rolled back.
    Corrupted,        ///< Stored data failed its checksum.
    IoError,
    ShuttingDown,
    Internal,
};

[[nodiscard]] constexpr std::string_view toString(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::Ok: return "Ok";
    case ErrorCode::InvalidArgument: return "InvalidArgument";
    case ErrorCode::OutOfRange: return "OutOfRange";
    case ErrorCode::Malformed: return "Malformed";
    case ErrorCode::NotFound: return "NotFound";
    case ErrorCode::AlreadyExists: return "AlreadyExists";
    case ErrorCode::PermissionDenied: return "PermissionDenied";
    case ErrorCode::RateLimited: return "RateLimited";
    case ErrorCode::VersionConflict: return "VersionConflict";
    case ErrorCode::LeaseLost: return "LeaseLost";
    case ErrorCode::Unavailable: return "Unavailable";
    case ErrorCode::Timeout: return "Timeout";
    case ErrorCode::Disconnected: return "Disconnected";
    case ErrorCode::BufferFull: return "BufferFull";
    case ErrorCode::TooLarge: return "TooLarge";
    case ErrorCode::NotSupported: return "NotSupported";
    case ErrorCode::Aborted: return "Aborted";
    case ErrorCode::Corrupted: return "Corrupted";
    case ErrorCode::IoError: return "IoError";
    case ErrorCode::ShuttingDown: return "ShuttingDown";
    case ErrorCode::Internal: return "Internal";
    }
    return "Invalid";
}

[[nodiscard]] constexpr ErrorCode fromTransport(cytransport::TransportError error) noexcept {
    using cytransport::TransportError;
    switch (error) {
    case TransportError::None: return ErrorCode::Ok;
    case TransportError::Disconnected: return ErrorCode::Disconnected;
    case TransportError::Timeout: return ErrorCode::Timeout;
    case TransportError::StreamClosed: return ErrorCode::Disconnected;
    case TransportError::StreamReset: return ErrorCode::Disconnected;
    case TransportError::BufferFull: return ErrorCode::BufferFull;
    case TransportError::NotSupported: return ErrorCode::NotSupported;
    case TransportError::InvalidArgument: return ErrorCode::InvalidArgument;
    case TransportError::PeerUnreachable: return ErrorCode::Unavailable;
    case TransportError::AuthenticationFailed: return ErrorCode::PermissionDenied;
    case TransportError::ProtocolNotSupported: return ErrorCode::NotSupported;
    case TransportError::MessageTooLarge: return ErrorCode::TooLarge;
    case TransportError::AlreadyExists: return ErrorCode::AlreadyExists;
    case TransportError::ShuttingDown: return ErrorCode::ShuttingDown;
    case TransportError::InternalError: return ErrorCode::Internal;
    }
    return ErrorCode::Internal;
}

/// Outcome of an operation that produces no value. Default-constructed means success.
class [[nodiscard]] Status {
public:
    constexpr Status() noexcept = default;
    constexpr Status(ErrorCode code) noexcept : code_(code) {}

    [[nodiscard]] constexpr bool ok() const noexcept { return code_ == ErrorCode::Ok; }
    constexpr explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] constexpr ErrorCode code() const noexcept { return code_; }
    friend constexpr bool operator==(const Status &, const Status &) = default;

private:
    ErrorCode code_{ErrorCode::Ok};
};

/// A value of type T or an ErrorCode other than Ok.
template <class T>
class [[nodiscard]] Result {
    static_assert(!std::is_same_v<std::remove_cv_t<T>, ErrorCode>, "Result<ErrorCode> is ambiguous");

public:
    template <class U = T>
        requires std::is_convertible_v<U, T> && (!std::is_same_v<std::remove_cvref_t<U>, Result>) &&
                 (!std::is_same_v<std::remove_cvref_t<U>, ErrorCode>) &&
                 (!std::is_same_v<std::remove_cvref_t<U>, Status>)
    constexpr Result(U &&value) : storage_(std::in_place_index<0>, std::forward<U>(value)) {}

    constexpr Result(ErrorCode error) noexcept
        : storage_(std::in_place_index<1>, error == ErrorCode::Ok ? ErrorCode::Internal : error) {}
    constexpr Result(Status status) noexcept : Result(status.code()) {}

    [[nodiscard]] constexpr bool ok() const noexcept { return storage_.index() == 0; }
    constexpr explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] constexpr ErrorCode code() const noexcept {
        return storage_.index() == 1 ? std::get<1>(storage_) : ErrorCode::Ok;
    }
    [[nodiscard]] constexpr Status status() const noexcept { return Status{code()}; }

    /// @pre ok()
    [[nodiscard]] constexpr T &value() & noexcept {
        assert(ok());
        return std::get<0>(storage_);
    }
    [[nodiscard]] constexpr const T &value() const & noexcept {
        assert(ok());
        return std::get<0>(storage_);
    }
    /// On a temporary the value is returned by value, so that `for (auto &x : f().value())` and
    /// `auto &v = f().value()` keep it alive instead of dangling.
    [[nodiscard]] constexpr T value() && {
        assert(ok());
        return std::get<0>(std::move(storage_));
    }
    [[nodiscard]] constexpr T &operator*() & noexcept { return value(); }
    [[nodiscard]] constexpr const T &operator*() const & noexcept { return value(); }
    [[nodiscard]] constexpr T *operator->() noexcept { return &value(); }
    [[nodiscard]] constexpr const T *operator->() const noexcept { return &value(); }

private:
    std::variant<T, ErrorCode> storage_;
};

} // namespace cynodyr
