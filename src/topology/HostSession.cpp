#include <cynodyr/topology/HostSession.h>

#include <string>
#include <utility>

namespace cynodyr {

HostSession::~HostSession() = default;

Result<std::unique_ptr<HostSession>> HostSession::startServer(std::shared_ptr<cytransport::ITransportBackend> backend,
                                                             const ServerConfig &config, std::string_view listenAddress,
                                                             const SessionBridgeOptions &bridgeOptions) {
    auto server = GameServer::create(std::move(backend), config, bridgeOptions);
    if (!server) {
        return server.code();
    }
    if (const Status status = server.value()->listen(listenAddress); !status) {
        return status;
    }
    std::unique_ptr<HostSession> session(new HostSession(Topology::DedicatedServer));
    session->server_ = std::move(server).value();
    return session;
}

Result<std::unique_ptr<HostSession>> HostSession::connectClient(std::shared_ptr<cytransport::ITransportBackend> backend,
                                                               const PeerId &server, std::string_view serverAddress,
                                                               std::span<const std::uint8_t> joinPayload,
                                                               const ClientConfig &config,
                                                               const SessionBridgeOptions &bridgeOptions) {
    auto client = GameClient::create(std::move(backend), config, bridgeOptions);
    if (!client) {
        return client.code();
    }
    if (const Status status = client.value()->connect(server, serverAddress, joinPayload); !status) {
        return status;
    }
    std::unique_ptr<HostSession> session(new HostSession(Topology::Client));
    session->client_ = std::move(client).value();
    return session;
}

Result<std::unique_ptr<HostSession>> HostSession::hostPeerSession(std::shared_ptr<cytransport::ITransportBackend> backend,
                                                                 const P2pConfig &config, std::string_view listenAddress,
                                                                 std::string_view advertisedAddress) {
    auto peer = PeerNode::create(std::move(backend), config);
    if (!peer) {
        return peer.code();
    }
    if (const Status status = peer.value()->listen(listenAddress); !status) {
        return status;
    }
    peer.value()->setAdvertisedAddress(std::string(advertisedAddress));
    if (const Status status = peer.value()->host(); !status) {
        return status;
    }
    std::unique_ptr<HostSession> session(new HostSession(Topology::PeerToPeer));
    session->peer_ = std::move(peer).value();
    return session;
}

Result<std::unique_ptr<HostSession>> HostSession::joinPeerSession(std::shared_ptr<cytransport::ITransportBackend> backend,
                                                                 const PeerId &host, std::string_view hostAddress,
                                                                 const P2pConfig &config, std::string_view listenAddress,
                                                                 std::string_view advertisedAddress) {
    auto peer = PeerNode::create(std::move(backend), config);
    if (!peer) {
        return peer.code();
    }
    if (const Status status = peer.value()->listen(listenAddress); !status) {
        return status;
    }
    peer.value()->setAdvertisedAddress(std::string(advertisedAddress));
    if (const Status status = peer.value()->join(host, hostAddress); !status) {
        return status;
    }
    std::unique_ptr<HostSession> session(new HostSession(Topology::PeerToPeer));
    session->peer_ = std::move(peer).value();
    return session;
}

void HostSession::tick(TimeUs now, const std::function<void(Tick tick)> &simulate) {
    if (server_) {
        server_->tick(now, simulate);
        return;
    }
    if (client_) {
        client_->tick(now);
    } else if (peer_) {
        peer_->tick(now);
    }
    if (simulate) {
        simulate(sessionTick());
    }
}

bool HostSession::ready() const noexcept {
    if (server_) {
        return true;
    }
    if (client_) {
        return client_->core().joined();
    }
    return peer_ && peer_->ready();
}

bool HostSession::isSessionAuthority() const noexcept { return server_ != nullptr || (peer_ && peer_->isHost()); }

NodeId HostSession::localNode() const noexcept {
    if (server_) {
        return server_->core().config().nodeId;
    }
    if (client_) {
        return client_->core().localNode();
    }
    return peer_ ? peer_->localNode() : kInvalidNode;
}

Tick HostSession::sessionTick() const noexcept {
    if (server_) {
        return server_->core().tick();
    }
    if (client_) {
        return client_->core().lastServerTick();
    }
    return peer_ ? peer_->sessionTick() : 0;
}

std::size_t HostSession::entityCount() const noexcept {
    if (server_) {
        return server_->world().size();
    }
    if (client_) {
        return client_->core().replicas().size();
    }
    return peer_ ? peer_->entityCount() : 0;
}

void HostSession::forEachEntity(const std::function<void(NetEntityId id, const EntityData &data)> &fn) const {
    if (server_) {
        for (const auto &[id, entity] : server_->world().entities()) {
            fn(id, entity.data);
        }
    } else if (client_) {
        for (const auto &[id, replica] : client_->core().replicas()) {
            fn(id, replica.data);
        }
    } else if (peer_) {
        peer_->forEachEntity(fn);
    }
}

bool HostSession::getEntity(NetEntityId id, EntityData &out) const {
    if (server_) {
        const NetEntity *entity = server_->world().find(id);
        if (entity != nullptr) {
            out = entity->data;
        }
        return entity != nullptr;
    }
    if (client_) {
        const Replica *replica = client_->core().find(id);
        if (replica != nullptr) {
            out = replica->data;
        }
        return replica != nullptr;
    }
    return peer_ && peer_->getEntity(id, out);
}

bool HostSession::hasAuthority(NetEntityId id) const noexcept {
    if (server_) {
        const NetEntity *entity = server_->world().find(id);
        return entity != nullptr && entity->data.authority == server_->core().config().nodeId;
    }
    if (client_) {
        return client_->core().hasAuthority(id);
    }
    return peer_ && peer_->hasAuthority(id);
}

Status HostSession::setState(NetEntityId id, const EntityState &state) {
    if (server_) {
        if (!hasAuthority(id)) {
            return server_->world().contains(id) ? ErrorCode::PermissionDenied : ErrorCode::NotFound;
        }
        (void)server_->world().setState(id, state);
        return {};
    }
    if (client_) {
        return client_->core().setAuthorityState(id, state);
    }
    return peer_ ? peer_->setState(id, state) : Status{ErrorCode::Disconnected};
}

} // namespace cynodyr
