#pragma once

/// @file PredictionBuffer.h
/// Client-side prediction with server reconciliation.
///
/// The client applies its inputs at once (predict) instead of waiting a round trip. Every
/// authoritative state the server sends is tagged with the last input it applied; reconcile()
/// compares it with what the client predicted for that same input. When they agree nothing happens.
/// When they differ (the server moved the entity for a reason the client could not know) the
/// client rolls back to the authoritative state and replays the inputs sent since: one correction,
/// after which prediction and server agree again.
///
/// Redundant sending of the pending inputs is done by ClientCore::pushInput; forEachPending() gives
/// the same list to an application that carries inputs itself.

#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/realtime/SimulationAdapter.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <vector>

namespace cynodyr {

struct PredictionConfig {
    double dtSeconds{1.0 / 60.0}; ///< Duration of one input step.
    std::size_t capacity{256};    ///< Unacknowledged inputs kept; beyond it prediction pauses.
};

struct ReconcileResult {
    bool stale{false};           ///< The state was older than one already reconciled: ignored.
    bool corrected{false};       ///< A rollback and a replay happened.
    std::size_t replayed{0};     ///< Inputs applied again after the rollback.
};

struct PredictionStats {
    std::uint64_t predicted{0};
    std::uint64_t reconciled{0};
    std::uint64_t corrections{0};
    std::uint64_t replayedInputs{0};
    std::uint64_t refused{0}; ///< predict() calls refused because the buffer was full.
};

class PredictionBuffer {
public:
    /// The adapter must outlive the buffer and hold the entity's initial state already.
    explicit PredictionBuffer(ISimulationAdapter &adapter, const PredictionConfig &config = {});

    /// Applies the input of `tick` to the adapter and remembers it. Ticks strictly increase.
    /// @return Ok, InvalidArgument (tick not increasing) or BufferFull (the server stopped answering).
    Status predict(Tick tick, std::span<const std::uint8_t> input);

    /// Confronts the prediction with the authoritative state reached after the server applied the
    /// input of `ackedTick`.
    ReconcileResult reconcile(Tick ackedTick, std::span<const std::uint8_t> authoritativeState);

    /// Restarts from the adapter's current state (respawn, teleport, new host).
    void reset(Tick anchorTick = 0);

    [[nodiscard]] std::size_t pending() const noexcept { return entries_.size(); }
    [[nodiscard]] Tick anchorTick() const noexcept { return anchorTick_; }
    [[nodiscard]] Tick lastPredictedTick() const noexcept {
        return entries_.empty() ? anchorTick_ : entries_.back().tick;
    }
    [[nodiscard]] const PredictionStats &stats() const noexcept { return stats_; }

    /// Visits the inputs the server has not acknowledged, oldest first: `fn(Tick, span<const uint8_t>)`.
    template <class Fn>
    void forEachPending(Fn &&fn) const {
        for (const Entry &entry : entries_) {
            fn(entry.tick, std::span<const std::uint8_t>(entry.input));
        }
    }

private:
    struct Entry {
        Tick tick;
        std::vector<std::uint8_t> input;
        std::vector<std::uint8_t> stateAfter;
    };
    ISimulationAdapter *adapter_;
    PredictionConfig config_;
    std::deque<Entry> entries_;
    Tick anchorTick_{0};
    std::vector<std::uint8_t> anchorState_; ///< Predicted, then authoritative, state at anchorTick_.
    PredictionStats stats_;
};

} // namespace cynodyr
