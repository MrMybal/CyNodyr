#pragma once

/// @file SessionBridge.h
/// The single point of contact between CyNodyr and CyTransport. No CyNodyr code touches a socket:
/// a SessionBridge wraps one cytransport::ITransportBackend and gives the layers above
///
///   - session management: connect, listen, a versioned hello, liveness (keepalive + timeout);
///   - datagrams on the channels of ChannelMap.h;
///   - framed reliable messages on the four streams of ChannelMap.h, with a bounded backlog that
///     absorbs transport backpressure (BufferFull);
///   - a thread hand-off: CyTransport callbacks run on backend threads, the bridge queues what they
///     receive and poll() delivers it on the thread that ticks the game. Nothing above the bridge
///     needs a lock.
///
/// Threading: connect/disconnect/send*/poll must be called from one thread at a time (the tick
/// thread). poll() never blocks on the network.

#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/transport/ChannelMap.h>

#include <CyTransport/ITransportBackend.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace cynodyr {

struct SessionBridgeOptions {
    /// Application id carried by the hello; both ends must use the same value.
    std::uint32_t appId{0};
    /// Largest framed message accepted or sent on a stream. A longer inbound frame closes the session.
    std::size_t maxMessageSize{1u << 20};
    /// Backlog kept per outgoing stream while the transport reports BufferFull.
    std::size_t maxPendingSendBytes{8u << 20};
    /// A keepalive datagram is sent when nothing else was for this long. 0 disables keepalives.
    TimeUs keepAliveIntervalUs{250'000};
    /// A peer from which nothing was received for this long is dropped with Timeout. 0 disables.
    TimeUs peerTimeoutUs{10'000'000};
    /// Time a new session has to complete the hello exchange.
    TimeUs helloTimeoutUs{10'000'000};
};

struct BridgeEvent {
    enum class Type : std::uint8_t {
        Connected,     ///< The session is up and the peer speaks the same protocol revision.
        ConnectFailed, ///< A connect() did not produce a session; `reason` says why.
        Disconnected,  ///< A connected peer is gone; `reason` says why.
        Datagram,      ///< `payload` arrived on `channel`.
        Message,       ///< One whole framed message arrived on `stream`.
    };
    Type type{Type::Datagram};
    PeerId peer{};
    ErrorCode reason{ErrorCode::Ok};
    DatagramChannel channel{DatagramChannel::Input};
    StreamKind stream{StreamKind::Control};
    std::vector<std::uint8_t> payload;
};

struct BridgeStats {
    std::uint64_t datagramsSent{0};
    std::uint64_t datagramBytesSent{0};
    std::uint64_t datagramsReceived{0};
    std::uint64_t messagesSent{0};
    std::uint64_t messageBytesSent{0};
    std::uint64_t messagesReceived{0};
    std::uint64_t protocolViolations{0};
    std::uint64_t timeouts{0};
};

class SessionBridge {
public:
    using EventHandler = std::function<void(BridgeEvent &event)>;

    /// Attaches a bridge to `backend`: registers the CyNodyr protocol handlers and a session
    /// observer. One bridge per backend; create it before connecting or listening.
    /// @return the bridge, or InvalidArgument (null backend), AlreadyExists (the backend already
    ///         has a CyNodyr bridge), ShuttingDown.
    [[nodiscard]] static Result<std::shared_ptr<SessionBridge>>
    create(std::shared_ptr<cytransport::ITransportBackend> backend, const SessionBridgeOptions &options = {});

    ~SessionBridge();
    SessionBridge(const SessionBridge &) = delete;
    SessionBridge &operator=(const SessionBridge &) = delete;

    [[nodiscard]] PeerId localPeer() const noexcept;
    [[nodiscard]] const std::shared_ptr<cytransport::ITransportBackend> &backend() const noexcept;

    /// Starts accepting sessions (ITransportBackend::listen).
    Status listen(std::string_view address = {});

    /// Starts connecting to `peer`. The outcome arrives through poll(): Connected or ConnectFailed.
    /// A no-op returning Ok when the peer is already connected or being connected.
    Status connect(const PeerId &peer, std::string_view address = {},
                   std::chrono::milliseconds timeout = std::chrono::seconds{5});

    /// Closes the session with `peer`. No Disconnected event is delivered for a local disconnect.
    void disconnect(const PeerId &peer);

    /// True once Connected was (or is about to be) delivered and until the peer is gone.
    [[nodiscard]] bool isConnected(const PeerId &peer) const;
    [[nodiscard]] std::vector<PeerId> peers() const;

    /// Sends one unreliable datagram.
    /// @return Ok, Disconnected, TooLarge (see maxDatagramSize) or NotSupported.
    Status sendDatagram(const PeerId &peer, DatagramChannel channel, std::span<const std::uint8_t> payload);

    /// Sends one reliable, ordered, framed message on `stream`.
    /// @return Ok (sent or queued behind transport backpressure), Disconnected, TooLarge,
    ///         BufferFull when the backlog exceeds maxPendingSendBytes.
    Status sendMessage(const PeerId &peer, StreamKind stream, std::span<const std::uint8_t> payload);

    /// Largest datagram payload the session with `peer` carries now; 0 when unknown.
    [[nodiscard]] std::size_t maxDatagramSize(const PeerId &peer) const;

    /// Link quality of the session with `peer`, as estimated by the transport.
    [[nodiscard]] cytransport::LinkMetrics metrics(const PeerId &peer) const;

    /// Sends hellos and keepalives, flushes backlogs, drops silent peers, then delivers every queued
    /// event to `handler` on the calling thread. `handler` may call any bridge method.
    /// @return the number of events delivered.
    std::size_t poll(const EventHandler &handler);

    /// Detaches from the backend: unregisters the protocol handlers and closes every session.
    /// The backend itself is left running. Idempotent; also done by the destructor.
    void shutdown();

    [[nodiscard]] BridgeStats stats() const;

private:
    struct Impl;
    explicit SessionBridge(std::shared_ptr<Impl> impl) noexcept;
    std::shared_ptr<Impl> impl_;
};

} // namespace cynodyr
