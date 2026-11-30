#pragma once

/// @file SimulationAdapter.h
/// The seam between CyNodyr's prediction and the game's simulation. CyNodyr never simulates: it
/// stores inputs and states, and asks the adapter to step, save and restore. A physics engine
/// (Cyphys) or a gameplay framework (CyOrbe) implements it for the entities a client predicts.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace cynodyr {

class ISimulationAdapter {
public:
    virtual ~ISimulationAdapter() = default;

    /// Advances the predicted state by one input over `dtSeconds`. Must be deterministic: the same
    /// state and input give the same result on the client and on the server.
    virtual void applyInput(std::span<const std::uint8_t> input, double dtSeconds) = 0;

    /// Serializes the predicted state (replacing the contents of `out`). The format is the one the
    /// server replicates for the entity, so that both can be compared.
    virtual void saveState(std::vector<std::uint8_t> &out) const = 0;

    /// Replaces the predicted state with one produced by saveState(), here or on the server.
    virtual void restoreState(std::span<const std::uint8_t> state) = 0;

    /// True when a predicted state is close enough to the authoritative one that no correction is
    /// needed. The default requires byte equality, which a deterministic simulation achieves; a
    /// simulation that is not bit-exact across machines overrides it with a tolerance.
    [[nodiscard]] virtual bool statesMatch(std::span<const std::uint8_t> predicted,
                                           std::span<const std::uint8_t> authoritative) const;
};

} // namespace cynodyr
