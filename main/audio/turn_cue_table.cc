#include "turn_cue_table.h"

#include <algorithm>
#include <cmath>
#include <utility>

float ComputeNormalizedRms(const int16_t* samples, size_t count) {
    if (samples == nullptr || count == 0) {
        return 0.0f;
    }
    double sum_sq = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const double s = static_cast<double>(samples[i]);
        sum_sq += s * s;
    }
    const double mean_sq = sum_sq / static_cast<double>(count);
    const float r = static_cast<float>(std::sqrt(mean_sq) / 32768.0);
    return std::clamp((r - 0.015f) / 0.18f, 0.0f, 1.0f);
}

bool TurnCueTable::Upsert(TurnCueEntry entry) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (entry.turn_id <= aborted_turn_id_) {
        return false;
    }
    for (auto& existing : entries_) {
        if (existing.turn_id == entry.turn_id && existing.cue_id == entry.cue_id) {
            existing = std::move(entry);
            return true;
        }
    }
    entries_.push_back(std::move(entry));
    return true;
}

std::optional<TurnCueEntry> TurnCueTable::ConsumeIfNew(uint32_t turn_id, uint32_t cue_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (turn_id <= aborted_turn_id_ || cue_id == 0) {
        return std::nullopt;
    }
    if (turn_id == last_consumed_turn_id_ && cue_id == last_consumed_cue_id_) {
        return std::nullopt;
    }

    auto it = std::find_if(entries_.begin(), entries_.end(), [turn_id, cue_id](const TurnCueEntry& e) {
        return e.turn_id == turn_id && e.cue_id == cue_id;
    });
    if (it == entries_.end()) {
        return std::nullopt;
    }

    TurnCueEntry result = std::move(*it);
    last_consumed_turn_id_ = turn_id;
    last_consumed_cue_id_ = cue_id;

    entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                  [turn_id, cue_id](const TurnCueEntry& e) {
                                      return e.turn_id < turn_id ||
                                             (e.turn_id == turn_id && e.cue_id <= cue_id);
                                  }),
                   entries_.end());
    return result;
}

void TurnCueTable::AbortUpTo(uint32_t turn_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    aborted_turn_id_ = std::max(aborted_turn_id_, turn_id);
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                  [this](const TurnCueEntry& e) {
                                      return e.turn_id <= aborted_turn_id_;
                                  }),
                   entries_.end());
    if (last_consumed_turn_id_ <= aborted_turn_id_) {
        last_consumed_turn_id_ = 0;
        last_consumed_cue_id_ = 0;
    }
}

void TurnCueTable::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    last_consumed_turn_id_ = 0;
    last_consumed_cue_id_ = 0;
}

void TurnCueTable::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    aborted_turn_id_ = 0;
    last_consumed_turn_id_ = 0;
    last_consumed_cue_id_ = 0;
}

uint32_t TurnCueTable::aborted_turn_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return aborted_turn_id_;
}
