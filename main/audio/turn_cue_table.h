#ifndef AUDIO_TURN_CUE_TABLE_H
#define AUDIO_TURN_CUE_TABLE_H

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "display/text_glyph.h"

// Pure C++23 normalized PCM RMS mapper for 20ms playback sub-blocks.
float ComputeNormalizedRms(const int16_t* samples, size_t count);

struct TurnCueEntry {
    uint32_t turn_id = 0;
    uint32_t cue_id = 0;
    std::string text;
    std::string emotion;
    std::vector<TextGlyph> glyphs;
    uint8_t glyph_bpp = 0;
    bool display_only = false;
    uint32_t hold_ms = 4000;
};

// Thread-safe cue buffer binding server turn.cue metadata to decoded audio frames.
class TurnCueTable {
public:
    TurnCueTable() = default;

    bool Upsert(TurnCueEntry entry);
    std::optional<TurnCueEntry> ConsumeIfNew(uint32_t turn_id, uint32_t cue_id);
    void AbortUpTo(uint32_t turn_id);
    void Clear();
    void Reset();

    uint32_t aborted_turn_id() const;

private:
    mutable std::mutex mutex_;
    std::vector<TurnCueEntry> entries_;
    uint32_t aborted_turn_id_ = 0;
    uint32_t last_consumed_turn_id_ = 0;
    uint32_t last_consumed_cue_id_ = 0;
};

// Pure C++23 tracker for cross-session AudioService turn playback callback gating.
class TurnPlaybackTracker {
public:
    void Reset() {
        last_turn_id_ = 0;
        last_cue_id_ = 0;
    }

    void Advance(uint32_t turn_id, uint32_t cue_id, bool& is_first_turn_frame, bool& is_new_cue) {
        is_first_turn_frame = (turn_id != 0 && turn_id != last_turn_id_);
        is_new_cue = (turn_id != 0 && cue_id != 0 &&
                      (turn_id != last_turn_id_ || cue_id != last_cue_id_));
        if (turn_id != 0) {
            last_turn_id_ = turn_id;
            if (cue_id != 0) {
                last_cue_id_ = cue_id;
            }
        }
    }

    uint32_t last_turn_id() const { return last_turn_id_; }
    uint32_t last_cue_id() const { return last_cue_id_; }

private:
    uint32_t last_turn_id_ = 0;
    uint32_t last_cue_id_ = 0;
};

#endif  // AUDIO_TURN_CUE_TABLE_H
