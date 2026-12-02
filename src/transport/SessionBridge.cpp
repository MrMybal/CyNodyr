#include <cynodyr/transport/SessionBridge.h>
#include "Trace.h"

#include <cynodyr/core/NetSerializer.h>
#include <cynodyr/core/Version.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace cynodyr {

namespace {

using cytransport::IPeerSession;
using cytransport::IStream;
using cytransport::TransportError;

constexpr std::size_t kFrameHeaderSize = 4;
constexpr std::size_t kMaxHeldEvents = 512; // events buffered for a peer before its hello arrives

struct OutStream {
    std::shared_ptr<IStream> stream;
    std::deque<std::vector<std::uint8_t>> pending;
    std::size_t pendingBytes{0};
};

/// One transport session. `session` and `out` belong to the tick thread; the other fields are
/// shared with the backend threads and guarded by Impl::mutex.
struct Peer {
    std::shared_ptr<IPeerSession> session;
    OutStream out[kStreamKindCount];
    bool helloSent{false};

    bool helloReceived{false}; // guarded
    bool outgoing{false};      // guarded
    bool dead{false};          // guarded
    bool everReceived{false};  // guarded: something arrived, so the remote side finished its handshake
    TimeUs openedUs{0};        // guarded
    TimeUs lastRecvUs{0};      // guarded
    TimeUs lastSendUs{0};
    std::vector<BridgeEvent> held; // guarded
};

/// Reassembly state of one inbound stream. Only touched by that stream's onData, which the
/// transport serializes.
struct Inbound {
    StreamKind kind{StreamKind::Control};
    PeerId peer{};
    std::weak_ptr<IPeerSession> session;
    std::vector<std::uint8_t> buffer;
};

[[nodiscard]] std::vector<std::uint8_t> makeFrame(std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> frame;
    frame.reserve(kFrameHeaderSize + payload.size());
    const auto n = static_cast<std::uint32_t>(payload.size());
    for (int i = 0; i < 4; ++i) {
        frame.push_back(static_cast<std::uint8_t>(n >> (8 * i)));
    }
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

} // namespace

struct SessionBridge::Impl final : cytransport::ISessionObserver, std::enable_shared_from_this<Impl> {
    std::shared_ptr<cytransport::ITransportBackend> backend;
    SessionBridgeOptions options;

    mutable std::mutex mutex; // peers, events, connecting; never held while calling the transport
    std::unordered_map<PeerId, std::shared_ptr<Peer>> peers;
    std::unordered_set<PeerId> connecting;
    std::vector<BridgeEvent> events;
    bool closed{false};
    bool handlersRegistered{false};

    std::mutex apiMutex; // serializes the tick-thread API; never taken by a transport callback

    std::atomic<std::uint64_t> datagramsSent{0}, datagramBytesSent{0}, datagramsReceived{0};
    std::atomic<std::uint64_t> messagesSent{0}, messageBytesSent{0}, messagesReceived{0};
    std::atomic<std::uint64_t> protocolViolations{0}, timeouts{0};

    // --- lookups ----------------------------------------------------------------------------------

    [[nodiscard]] std::shared_ptr<Peer> findPeer(const PeerId &id) const {
        std::lock_guard lock(mutex);
        const auto it = peers.find(id);
        return it == peers.end() ? nullptr : it->second;
    }

    // --- transport callbacks (backend threads) ---------------------------------------------------------

    void onSessionOpened(const std::shared_ptr<IPeerSession> &session) override {
        const PeerId id = session->remotePeerId();
        auto peer = std::make_shared<Peer>();
        peer->session = session;
        peer->openedUs = peer->lastRecvUs = peer->lastSendUs = monotonicNowUs();

        std::weak_ptr<Impl> weakSelf = weak_from_this();
        std::weak_ptr<Peer> weakPeer = peer;
        for (std::size_t channel = 0; channel < kDatagramChannelCount; ++channel) {
            session->setDatagramHandler(
                static_cast<std::uint8_t>(channel),
                [weakSelf, weakPeer, id](std::uint8_t channelId, std::span<const std::uint8_t> payload) {
                    if (const auto self = weakSelf.lock()) {
                        self->onDatagram(weakPeer, id, channelId, payload);
                    }
                });
        }

        std::shared_ptr<IPeerSession> replaced;
        {
            std::lock_guard lock(mutex);
            if (closed) {
                replaced = session;
            } else {
                peer->outgoing = connecting.erase(id) > 0;
                auto &slot = peers[id];
                if (slot) {
                    slot->dead = true;
                    replaced = slot->session;
                    if (slot->helloReceived) {
                        events.push_back(makeEvent(BridgeEvent::Type::Disconnected, id, ErrorCode::Disconnected));
                    }
                }
                slot = std::move(peer);
            }
        }
        if (replaced) {
            replaced->close();
        }
    }

    void onSessionClosed(const std::shared_ptr<IPeerSession> &session, TransportError reason) override {
        const PeerId id = session->remotePeerId();
        std::lock_guard lock(mutex);
        const auto it = peers.find(id);
        if (it == peers.end() || it->second->session != session) {
            return; // replaced, timed out or disconnected locally: already reported
        }
        const ErrorCode code = reason == TransportError::None ? ErrorCode::Disconnected : fromTransport(reason);
        if (it->second->helloReceived) {
            events.push_back(makeEvent(BridgeEvent::Type::Disconnected, id, code));
        } else if (it->second->outgoing) {
            events.push_back(makeEvent(BridgeEvent::Type::ConnectFailed, id, code));
        }
        it->second->dead = true;
        peers.erase(it);
    }

    void onDatagram(const std::weak_ptr<Peer> &weakPeer, const PeerId &id, std::uint8_t channelId,
                    std::span<const std::uint8_t> payload) {
        CYNODYR_SCOPE("SessionBridge::onDatagram");
        const auto peer = weakPeer.lock();
        if (!peer || channelId >= kDatagramChannelCount) {
            return;
        }
        std::lock_guard lock(mutex);
        if (peer->dead) {
            return;
        }
        peer->lastRecvUs = monotonicNowUs();
        peer->everReceived = true;
        if (channelId == static_cast<std::uint8_t>(DatagramChannel::Keepalive) || !peer->helloReceived) {
            return; // nothing flows above the bridge before the hello
        }
        datagramsReceived.fetch_add(1, std::memory_order_relaxed);
        CYNODYR_COUNT(bytesReceived, payload.size());
        BridgeEvent event = makeEvent(BridgeEvent::Type::Datagram, id, ErrorCode::Ok);
        event.channel = static_cast<DatagramChannel>(channelId);
        event.payload.assign(payload.begin(), payload.end());
        events.push_back(std::move(event));
    }

    void acceptStream(StreamKind kind, const std::shared_ptr<IPeerSession> &session,
                      const std::shared_ptr<IStream> &stream) {
        auto inbound = std::make_shared<Inbound>();
        inbound->kind = kind;
        inbound->peer = session->remotePeerId();
        inbound->session = session;
        std::weak_ptr<Impl> weakSelf = weak_from_this();
        cytransport::StreamCallbacks callbacks;
        callbacks.onData = [weakSelf, inbound](std::span<const std::uint8_t> data) {
            if (const auto self = weakSelf.lock()) {
                self->onStreamData(*inbound, data);
            }
        };
        stream->setCallbacks(std::move(callbacks));
    }

    void onStreamData(Inbound &inbound, std::span<const std::uint8_t> data) {
        CYNODYR_SCOPE("SessionBridge::onStreamData");
        auto &buffer = inbound.buffer;
        buffer.insert(buffer.end(), data.begin(), data.end());
        std::size_t offset = 0;
        while (buffer.size() - offset >= kFrameHeaderSize) {
            std::uint32_t length = 0;
            for (int i = 0; i < 4; ++i) {
                length |= static_cast<std::uint32_t>(buffer[offset + static_cast<std::size_t>(i)]) << (8 * i);
            }
            if (length > options.maxMessageSize) {
                violation(inbound, ErrorCode::Malformed);
                buffer.clear();
                return;
            }
            if (buffer.size() - offset - kFrameHeaderSize < length) {
                break;
            }
            const auto begin = buffer.begin() + static_cast<std::ptrdiff_t>(offset + kFrameHeaderSize);
            std::vector<std::uint8_t> payload(begin, begin + static_cast<std::ptrdiff_t>(length));
            offset += kFrameHeaderSize + length;
            if (!onFrame(inbound, std::move(payload))) {
                buffer.clear();
                return;
            }
        }
        buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(offset));
    }

    /// @return false when the frame closed the session.
    bool onFrame(Inbound &inbound, std::vector<std::uint8_t> payload) {
        const auto session = inbound.session.lock();
        if (!session) {
            return false;
        }
        bool bad = false;
        {
            std::lock_guard lock(mutex);
            const auto it = peers.find(inbound.peer);
            if (it == peers.end() || it->second->session != session || it->second->dead) {
                return false;
            }
            Peer &peer = *it->second;
            peer.lastRecvUs = monotonicNowUs();
            peer.everReceived = true;
            if (inbound.kind == StreamKind::Control && !peer.helloReceived) {
                ByteReader reader(payload);
                const std::uint32_t magic = reader.u32();
                const std::uint16_t version = reader.u16();
                const std::uint32_t appId = reader.u32();
                if (!reader.ok() || !reader.atEnd() || magic != kWireMagic || version != kWireProtocolVersion ||
                    appId != options.appId) {
                    bad = true;
                } else {
                    peer.helloReceived = true;
                    events.push_back(makeEvent(BridgeEvent::Type::Connected, inbound.peer, ErrorCode::Ok));
                    for (auto &held : peer.held) {
                        events.push_back(std::move(held));
                    }
                    peer.held.clear();
                }
            } else {
                messagesReceived.fetch_add(1, std::memory_order_relaxed);
                BridgeEvent event = makeEvent(BridgeEvent::Type::Message, inbound.peer, ErrorCode::Ok);
                event.stream = inbound.kind;
                event.payload = std::move(payload);
                if (peer.helloReceived) {
                    events.push_back(std::move(event));
                } else if (peer.held.size() < kMaxHeldEvents) {
                    peer.held.push_back(std::move(event)); // streams are not ordered against each other
                } else {
                    bad = true;
                }
            }
        }
        if (bad) {
            violation(inbound, ErrorCode::Malformed);
            return false;
        }
        return true;
    }

    /// The peer broke the protocol: report it once and close the session. Counted before the event
    /// is queued and the session closed, so that whoever sees the failure (this side's poll, or the
    /// other side through the closed session) also sees the violation in stats().
    void violation(const Inbound &inbound, ErrorCode reason) {
        const auto session = inbound.session.lock();
        if (!session) {
            return;
        }
        protocolViolations.fetch_add(1, std::memory_order_relaxed);
        dropSession(inbound.peer, session, reason);
    }

    /// Removes the peer bound to `session`, queues the matching event and closes the session.
    void dropSession(const PeerId &id, const std::shared_ptr<IPeerSession> &session, ErrorCode reason) {
        {
            std::lock_guard lock(mutex);
            const auto it = peers.find(id);
            if (it != peers.end() && it->second->session == session) {
                if (it->second->helloReceived) {
                    events.push_back(makeEvent(BridgeEvent::Type::Disconnected, id, reason));
                } else if (it->second->outgoing) {
                    events.push_back(makeEvent(BridgeEvent::Type::ConnectFailed, id, reason));
                }
                it->second->dead = true;
                peers.erase(it);
            }
        }
        session->close();
    }

    [[nodiscard]] static BridgeEvent makeEvent(BridgeEvent::Type type, const PeerId &peer, ErrorCode reason) {
        BridgeEvent event;
        event.type = type;
        event.peer = peer;
        event.reason = reason;
        return event;
    }

    // --- tick thread -----------------------------------------------------------------------------------

    /// Opens the outgoing stream of `kind` on first use.
    Status ensureStream(Peer &peer, StreamKind kind) {
        OutStream &out = peer.out[static_cast<std::size_t>(kind)];
        if (out.stream) {
            return {};
        }
        auto opened = peer.session->openStream(protocolIdOf(kind), priorityOf(kind));
        if (!opened) {
            return fromTransport(opened.error());
        }
        out.stream = std::move(opened).value();
        // Outgoing streams are write-only for CyNodyr: each side opens its own. A stream the remote
        // side refuses or resets means it does not speak the protocol.
        std::weak_ptr<Impl> weakSelf = weak_from_this();
        std::weak_ptr<IPeerSession> weakSession = peer.session;
        const PeerId id = peer.session->remotePeerId();
        cytransport::StreamCallbacks callbacks;
        callbacks.onClosed = [weakSelf, weakSession, id](TransportError reason) {
            if (reason != TransportError::ProtocolNotSupported && reason != TransportError::StreamReset) {
                return;
            }
            const auto self = weakSelf.lock();
            const auto session = weakSession.lock();
            if (self && session) {
                self->protocolViolations.fetch_add(1, std::memory_order_relaxed); // before the event (see violation())
                self->dropSession(id, session, ErrorCode::NotSupported);
            }
        };
        out.stream->setCallbacks(std::move(callbacks));
        return {};
    }

    void ensureHello(Peer &peer) {
        if (peer.helloSent) {
            return;
        }
        peer.helloSent = true;
        ByteWriter hello(16);
        hello.u32(kWireMagic);
        hello.u16(kWireProtocolVersion);
        hello.u32(options.appId);
        (void)enqueue(peer, StreamKind::Control, hello.view());
    }

    void flush(OutStream &out) {
        while (!out.pending.empty()) {
            const auto status = out.stream->send(out.pending.front());
            if (!status) {
                return; // BufferFull: retried on the next poll; anything else ends with the session
            }
            out.pendingBytes -= out.pending.front().size();
            out.pending.pop_front();
        }
    }

    Status enqueue(Peer &peer, StreamKind kind, std::span<const std::uint8_t> payload) {
        if (const Status opened = ensureStream(peer, kind); !opened) {
            return opened;
        }
        OutStream &out = peer.out[static_cast<std::size_t>(kind)];
        flush(out);
        std::vector<std::uint8_t> frame = makeFrame(payload);
        if (out.pending.empty()) {
            const auto status = out.stream->send(frame);
            if (status) {
                return {};
            }
            if (status.error() != TransportError::BufferFull) {
                return fromTransport(status.error());
            }
        }
        if (out.pendingBytes + frame.size() > options.maxPendingSendBytes) {
            return ErrorCode::BufferFull;
        }
        out.pendingBytes += frame.size();
        out.pending.push_back(std::move(frame));
        return {};
    }

    void closeAll() {
        std::vector<std::shared_ptr<Peer>> toClose;
        bool unregister = false;
        {
            std::lock_guard lock(mutex);
            if (closed) {
                return;
            }
            closed = true;
            unregister = handlersRegistered;
            handlersRegistered = false;
            for (auto &[id, peer] : peers) {
                peer->dead = true;
                toClose.push_back(peer);
            }
            peers.clear();
            connecting.clear();
            events.clear();
        }
        if (unregister) {
            for (std::size_t kind = 0; kind < kStreamKindCount; ++kind) {
                backend->unregisterProtocolHandler(protocolIdOf(static_cast<StreamKind>(kind)));
            }
        }
        for (const auto &peer : toClose) {
            peer->session->close();
        }
    }
};

SessionBridge::SessionBridge(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

SessionBridge::~SessionBridge() { shutdown(); }

Result<std::shared_ptr<SessionBridge>> SessionBridge::create(std::shared_ptr<cytransport::ITransportBackend> backend,
                                                             const SessionBridgeOptions &options) {
    if (!backend || options.maxMessageSize == 0 || options.maxMessageSize > 0x7FFFFFFFu) {
        return ErrorCode::InvalidArgument;
    }
    auto impl = std::make_shared<Impl>();
    impl->backend = std::move(backend);
    impl->options = options;

    std::weak_ptr<Impl> weakSelf = impl;
    for (std::size_t i = 0; i < kStreamKindCount; ++i) {
        const auto kind = static_cast<StreamKind>(i);
        const auto status = impl->backend->registerProtocolHandler(
            protocolIdOf(kind), [weakSelf, kind](const std::shared_ptr<cytransport::IPeerSession> &session,
                                                 const std::shared_ptr<cytransport::IStream> &stream) {
                if (const auto self = weakSelf.lock()) {
                    self->acceptStream(kind, session, stream);
                } else {
                    stream->abort();
                }
            });
        if (!status) {
            for (std::size_t j = 0; j < i; ++j) {
                impl->backend->unregisterProtocolHandler(protocolIdOf(static_cast<StreamKind>(j)));
            }
            return fromTransport(status.error());
        }
    }
    impl->handlersRegistered = true;
    impl->backend->addSessionObserver(std::weak_ptr<cytransport::ISessionObserver>(impl));
    return std::shared_ptr<SessionBridge>(new SessionBridge(std::move(impl)));
}

PeerId SessionBridge::localPeer() const noexcept { return impl_->backend->localPeerId(); }

const std::shared_ptr<cytransport::ITransportBackend> &SessionBridge::backend() const noexcept {
    return impl_->backend;
}

Status SessionBridge::listen(std::string_view address) {
    return fromTransport(impl_->backend->listen(address).error());
}

Status SessionBridge::connect(const PeerId &peer, std::string_view address, std::chrono::milliseconds timeout) {
    if (peer.isNull()) {
        return ErrorCode::InvalidArgument;
    }
    std::lock_guard api(impl_->apiMutex);
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->closed) {
            return ErrorCode::ShuttingDown;
        }
        if (impl_->peers.count(peer) != 0 || !impl_->connecting.insert(peer).second) {
            return {};
        }
    }
    cytransport::ConnectOptions options;
    options.peer = peer;
    options.address = std::string(address);
    options.timeout = timeout;
    std::weak_ptr<Impl> weakSelf = impl_;
    const auto status = impl_->backend->connect(
        options, [weakSelf, peer](cytransport::Result<std::shared_ptr<cytransport::IPeerSession>> result) {
            const auto self = weakSelf.lock();
            if (!self || result) {
                return; // success is reported by the session observer
            }
            std::lock_guard lock(self->mutex);
            if (self->connecting.erase(peer) > 0 && !self->closed) {
                self->events.push_back(
                    Impl::makeEvent(BridgeEvent::Type::ConnectFailed, peer, fromTransport(result.error())));
            }
        });
    if (!status) {
        std::lock_guard lock(impl_->mutex);
        impl_->connecting.erase(peer);
        return fromTransport(status.error());
    }
    return {};
}

void SessionBridge::disconnect(const PeerId &peer) {
    std::lock_guard api(impl_->apiMutex);
    std::shared_ptr<Peer> found;
    {
        std::lock_guard lock(impl_->mutex);
        const auto it = impl_->peers.find(peer);
        if (it == impl_->peers.end()) {
            return;
        }
        found = it->second;
        found->dead = true;
        impl_->peers.erase(it);
    }
    found->session->close();
}

bool SessionBridge::isConnected(const PeerId &peer) const {
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->peers.find(peer);
    return it != impl_->peers.end() && it->second->helloReceived;
}

std::vector<PeerId> SessionBridge::peers() const {
    std::lock_guard lock(impl_->mutex);
    std::vector<PeerId> out;
    out.reserve(impl_->peers.size());
    for (const auto &[id, peer] : impl_->peers) {
        if (peer->helloReceived) {
            out.push_back(id);
        }
    }
    return out;
}

Status SessionBridge::sendDatagram(const PeerId &peer, DatagramChannel channel,
                                   std::span<const std::uint8_t> payload) {
    CYNODYR_SCOPE("SessionBridge::sendDatagram");
    const auto found = impl_->findPeer(peer);
    if (!found) {
        return ErrorCode::Disconnected;
    }
    const auto status = found->session->sendDatagram(static_cast<std::uint8_t>(channel), payload);
    if (!status) {
        return fromTransport(status.error());
    }
    found->lastSendUs = monotonicNowUs();
    impl_->datagramsSent.fetch_add(1, std::memory_order_relaxed);
    impl_->datagramBytesSent.fetch_add(payload.size(), std::memory_order_relaxed);
    CYNODYR_COUNT(datagramsSent, 1);
    CYNODYR_COUNT(bytesSent, payload.size());
    return {};
}

Status SessionBridge::sendMessage(const PeerId &peer, StreamKind stream, std::span<const std::uint8_t> payload) {
    CYNODYR_SCOPE("SessionBridge::sendMessage");
    if (payload.size() > impl_->options.maxMessageSize) {
        return ErrorCode::TooLarge;
    }
    std::lock_guard api(impl_->apiMutex);
    const auto found = impl_->findPeer(peer);
    if (!found) {
        return ErrorCode::Disconnected;
    }
    impl_->ensureHello(*found);
    const Status status = impl_->enqueue(*found, stream, payload);
    if (status) {
        found->lastSendUs = monotonicNowUs();
        impl_->messagesSent.fetch_add(1, std::memory_order_relaxed);
        impl_->messageBytesSent.fetch_add(payload.size(), std::memory_order_relaxed);
    }
    return status;
}

std::size_t SessionBridge::maxDatagramSize(const PeerId &peer) const {
    const auto found = impl_->findPeer(peer);
    return found ? found->session->maxDatagramSize() : 0;
}

cytransport::LinkMetrics SessionBridge::metrics(const PeerId &peer) const {
    const auto found = impl_->findPeer(peer);
    return found ? found->session->metrics() : cytransport::LinkMetrics{};
}

std::size_t SessionBridge::poll(const EventHandler &handler) {
    CYNODYR_SCOPE("SessionBridge::poll");
    std::vector<BridgeEvent> events;
    {
        std::lock_guard api(impl_->apiMutex);
        const TimeUs now = monotonicNowUs();
        const SessionBridgeOptions &options = impl_->options;

        struct Slot {
            PeerId id;
            std::shared_ptr<Peer> peer;
            TimeUs lastRecvUs;
            TimeUs openedUs;
            bool helloReceived;
            bool everReceived;
        };
        std::vector<Slot> slots;
        {
            std::lock_guard lock(impl_->mutex);
            slots.reserve(impl_->peers.size());
            for (const auto &[id, peer] : impl_->peers) {
                slots.push_back(
                    {id, peer, peer->lastRecvUs, peer->openedUs, peer->helloReceived, peer->everReceived});
            }
        }
        for (auto &slot : slots) {
            Peer &peer = *slot.peer;
            // A session is "silent" only once it has spoken. A transport session opens on the
            // accepting side before the connecting side has received the handshake response; closing
            // it then would leave the connecting side retrying a handshake nobody answers any more.
            // Until the first packet arrives, only the (longer) hello timeout applies.
            const bool silent =
                slot.everReceived && options.peerTimeoutUs > 0 && now - slot.lastRecvUs > options.peerTimeoutUs;
            const bool noHello = !slot.helloReceived && now - slot.openedUs > options.helloTimeoutUs;
            if (silent || noHello) {
                impl_->timeouts.fetch_add(1, std::memory_order_relaxed);
                impl_->dropSession(slot.id, peer.session, ErrorCode::Timeout);
                continue;
            }
            impl_->ensureHello(peer);
            for (auto &out : peer.out) {
                if (out.stream && !out.pending.empty()) {
                    impl_->flush(out);
                }
            }
            if (options.keepAliveIntervalUs > 0 && now - peer.lastSendUs >= options.keepAliveIntervalUs) {
                const std::uint8_t probe = 0;
                (void)peer.session->sendDatagram(static_cast<std::uint8_t>(DatagramChannel::Keepalive),
                                                 std::span<const std::uint8_t>(&probe, 1));
                peer.lastSendUs = now;
            }
        }
        std::lock_guard lock(impl_->mutex);
        events.swap(impl_->events);
    }
    if (handler) {
        for (auto &event : events) {
            handler(event);
        }
    }
    return events.size();
}

void SessionBridge::shutdown() {
    std::lock_guard api(impl_->apiMutex);
    impl_->closeAll();
}

BridgeStats SessionBridge::stats() const {
    BridgeStats stats;
    stats.datagramsSent = impl_->datagramsSent.load(std::memory_order_relaxed);
    stats.datagramBytesSent = impl_->datagramBytesSent.load(std::memory_order_relaxed);
    stats.datagramsReceived = impl_->datagramsReceived.load(std::memory_order_relaxed);
    stats.messagesSent = impl_->messagesSent.load(std::memory_order_relaxed);
    stats.messageBytesSent = impl_->messageBytesSent.load(std::memory_order_relaxed);
    stats.messagesReceived = impl_->messagesReceived.load(std::memory_order_relaxed);
    stats.protocolViolations = impl_->protocolViolations.load(std::memory_order_relaxed);
    stats.timeouts = impl_->timeouts.load(std::memory_order_relaxed);
    return stats;
}

} // namespace cynodyr
