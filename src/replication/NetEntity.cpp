#include <cynodyr/replication/NetEntity.h>

namespace cynodyr {

NetEntity &EntityWorld::spawn(const EntityData &data) {
    NetEntityId id;
    do {
        id = NetEntityId::make(allocator_, nextSerial_++);
    } while (entities_.count(id) != 0);
    NetEntity &entity = entities_[id];
    entity.id = id;
    entity.data = data;
    entity.version = 1;
    return entity;
}

NetEntity *EntityWorld::adopt(NetEntityId id, const EntityData &data, std::uint32_t version) {
    if (!id.valid() || entities_.count(id) != 0) {
        return nullptr;
    }
    NetEntity &entity = entities_[id];
    entity.id = id;
    entity.data = data;
    entity.version = version == 0 ? 1 : version;
    return &entity;
}

bool EntityWorld::destroy(NetEntityId id) { return entities_.erase(id) != 0; }

void EntityWorld::clear() { entities_.clear(); }

NetEntity *EntityWorld::find(NetEntityId id) noexcept {
    const auto it = entities_.find(id);
    return it == entities_.end() ? nullptr : &it->second;
}

const NetEntity *EntityWorld::find(NetEntityId id) const noexcept {
    const auto it = entities_.find(id);
    return it == entities_.end() ? nullptr : &it->second;
}

bool EntityWorld::setState(NetEntityId id, const EntityState &state) {
    NetEntity *entity = find(id);
    if (entity == nullptr) {
        return false;
    }
    if (!(entity->data.state == state)) {
        entity->data.state = state;
        touch(*entity);
    }
    return true;
}

void EntityWorld::touch(NetEntity &entity) noexcept {
    ++entity.version;
    if (entity.version == 0) {
        entity.version = 1;
    }
    entity.snapshot_.reset();
}

void EntityWorld::setVersion(NetEntity &entity, std::uint32_t version) noexcept {
    entity.version = version == 0 ? 1 : version;
    entity.snapshot_.reset();
}

std::shared_ptr<const EntitySnapshot> EntityWorld::snapshotOf(const NetEntity &entity) const {
    if (!entity.snapshot_ || entity.snapshot_->version != entity.version) {
        auto snapshot = std::make_shared<EntitySnapshot>();
        snapshot->version = entity.version;
        snapshot->data = entity.data;
        entity.snapshot_ = std::move(snapshot);
    }
    return entity.snapshot_;
}

} // namespace cynodyr
