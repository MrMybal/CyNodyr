#pragma once

/// @file NetEntity.h
/// What CyNodyr replicates: entities with an owner, an authority, a transform in Large World
/// Coordinates and an opaque game payload; and the EntityWorld that holds the authoritative copy.
///
/// Every change bumps the entity's version. Replication never diffs "against last tick": it diffs
/// the current version against the last version a given receiver acknowledged (see SnapshotCodec.h),
/// through immutable EntitySnapshot objects shared between all receivers.

#include <cynodyr/core/Types.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cynodyr {

/// The simulated state of an entity. `payload` is game-defined (see INetSerializer).
/// `rotation` comes first: cyskalyr::Quat is aligned on 16 bytes, and after the 24 bytes of the
/// position it would add padding (MSVC warning C4324, an error under /WX in every consumer).
/// Positions are in centimetres, velocities in centimetres per second.
struct EntityState {
    cyskalyr::Quat rotation{};
    cyskalyr::DVec3 position{};
    cyskalyr::Vec3 velocity{};
    std::vector<std::uint8_t> payload;

    friend bool operator==(const EntityState &, const EntityState &) = default;
};

namespace EntityFlags {
enum : std::uint32_t {
    None = 0,
    AlwaysRelevant = 1u << 0,        ///< Replicated to every client whatever the distance.
    Persistent = 1u << 1,            ///< Saved to the database; guarded by a DistributedLease on a mesh.
    TransferableAuthority = 1u << 2, ///< A peer may request authority over it (P2P).
    PinnedToNode = 1u << 3,          ///< Never handed off to another SimNode.
};
} // namespace EntityFlags

/// Everything about an entity that is replicated.
struct EntityData {
    TypeId typeId{0};
    NodeId owner{kInvalidNode};     ///< The participant that controls it (its inputs are accepted); 0 = nobody.
    NodeId authority{kInvalidNode}; ///< The participant that simulates it and whose state is the truth.
    std::uint32_t flags{EntityFlags::None};
    std::uint32_t layerMask{1};     ///< Relevance layers it belongs to (see InterestGraph).
    Tick lastInputTick{0};          ///< Last input of the owner applied to `state`: the reconciliation anchor.
    EntityState state{};

    friend bool operator==(const EntityData &, const EntityData &) = default;
};

/// Immutable copy of an entity at one version: a delta baseline.
struct EntitySnapshot {
    std::uint32_t version{0};
    EntityData data{};
};

struct NetEntity {
    NetEntityId id{};
    EntityData data{};
    std::uint32_t version{1}; ///< Bumped on every change; never 0.
    float priority{1.0f};     ///< Replication priority multiplier.

private:
    friend class EntityWorld;
    mutable std::shared_ptr<const EntitySnapshot> snapshot_;
};

/// The set of entities a node holds. Single-threaded: owned by the tick thread.
class EntityWorld {
public:
    /// @param allocator Node id stamped into the ids this world allocates (must fit in 16 bits).
    explicit EntityWorld(NodeId allocator = 1) noexcept : allocator_(allocator) {}

    [[nodiscard]] NodeId allocator() const noexcept { return allocator_; }
    void setAllocator(NodeId allocator) noexcept { allocator_ = allocator; }

    /// Creates an entity under a fresh id.
    NetEntity &spawn(const EntityData &data);

    /// Inserts an entity under an id allocated elsewhere (ghost, handoff, migration, mirror).
    /// @return the entity, or nullptr when the id is invalid or already present.
    NetEntity *adopt(NetEntityId id, const EntityData &data, std::uint32_t version = 1);

    bool destroy(NetEntityId id);
    void clear();

    [[nodiscard]] NetEntity *find(NetEntityId id) noexcept;
    [[nodiscard]] const NetEntity *find(NetEntityId id) const noexcept;
    [[nodiscard]] bool contains(NetEntityId id) const noexcept { return entities_.count(id) != 0; }
    [[nodiscard]] std::size_t size() const noexcept { return entities_.size(); }
    [[nodiscard]] const std::unordered_map<NetEntityId, NetEntity> &entities() const noexcept { return entities_; }

    /// Applies `fn(EntityData &)` and bumps the version. @return false when the entity is unknown.
    template <class Fn>
    bool mutate(NetEntityId id, Fn &&fn) {
        NetEntity *entity = find(id);
        if (entity == nullptr) {
            return false;
        }
        std::forward<Fn>(fn)(entity->data);
        touch(*entity);
        return true;
    }

    /// Replaces the state; the version is bumped only when something actually changed.
    bool setState(NetEntityId id, const EntityState &state);

    /// Records that `entity.data` was modified in place.
    void touch(NetEntity &entity) noexcept;

    /// Forces a version (mirrors and migrations keep the numbering of the source).
    void setVersion(NetEntity &entity, std::uint32_t version) noexcept;

    /// The immutable snapshot of the entity's current version, built once and shared.
    [[nodiscard]] std::shared_ptr<const EntitySnapshot> snapshotOf(const NetEntity &entity) const;

private:
    NodeId allocator_;
    std::uint64_t nextSerial_{1};
    std::unordered_map<NetEntityId, NetEntity> entities_;
};

} // namespace cynodyr
