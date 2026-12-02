#include <cynodyr/realtime/PredictionBuffer.h>
#include "Trace.h"

#include <algorithm>
#include <utility>

namespace cynodyr {

bool ISimulationAdapter::statesMatch(std::span<const std::uint8_t> predicted,
                                     std::span<const std::uint8_t> authoritative) const {
    return predicted.size() == authoritative.size() &&
           std::equal(predicted.begin(), predicted.end(), authoritative.begin());
}

PredictionBuffer::PredictionBuffer(ISimulationAdapter &adapter, const PredictionConfig &config)
    : adapter_(&adapter), config_(config) {
    adapter_->saveState(anchorState_);
}

void PredictionBuffer::reset(Tick anchorTick) {
    entries_.clear();
    anchorTick_ = anchorTick;
    adapter_->saveState(anchorState_);
}

Status PredictionBuffer::predict(Tick tick, std::span<const std::uint8_t> input) {
    CYNODYR_SCOPE("PredictionBuffer::predict");
    if (tick <= lastPredictedTick()) {
        return ErrorCode::InvalidArgument;
    }
    if (entries_.size() >= config_.capacity) {
        ++stats_.refused;
        return ErrorCode::BufferFull;
    }
    adapter_->applyInput(input, config_.dtSeconds);
    Entry entry;
    entry.tick = tick;
    entry.input.assign(input.begin(), input.end());
    adapter_->saveState(entry.stateAfter);
    entries_.push_back(std::move(entry));
    ++stats_.predicted;
    return {};
}

ReconcileResult PredictionBuffer::reconcile(Tick ackedTick, std::span<const std::uint8_t> authoritativeState) {
    CYNODYR_SCOPE("PredictionBuffer::reconcile");
    ReconcileResult result;
    if (ackedTick < anchorTick_) {
        result.stale = true;
        return result;
    }
    ++stats_.reconciled;

    // What was predicted for the input the server reports: the newest entry not after it. Inputs
    // the server never received leave a gap; the state then differs and is corrected below.
    while (!entries_.empty() && entries_.front().tick <= ackedTick) {
        anchorState_ = std::move(entries_.front().stateAfter);
        entries_.pop_front();
    }
    anchorTick_ = ackedTick;

    if (adapter_->statesMatch(anchorState_, authoritativeState)) {
        anchorState_.assign(authoritativeState.begin(), authoritativeState.end());
        return result;
    }

    // Misprediction: adopt the authoritative state and replay what the server has not seen yet.
    anchorState_.assign(authoritativeState.begin(), authoritativeState.end());
    adapter_->restoreState(authoritativeState);
    for (Entry &entry : entries_) {
        adapter_->applyInput(entry.input, config_.dtSeconds);
        adapter_->saveState(entry.stateAfter);
    }
    result.corrected = true;
    CYNODYR_EVENT("Prediction/Correction");
    result.replayed = entries_.size();
    ++stats_.corrections;
    stats_.replayedInputs += entries_.size();
    return result;
}

} // namespace cynodyr
