// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>

namespace selenis::detail {
// All sample positions are in the decoded input rate, before resampling.
// Timestamp endpoints are independently rescaled absolute source ticks.
struct AudioSourceFrameClock {
    std::int64_t tick = 0;
    std::int64_t sample = 0;
    std::int64_t timestamp_sample = 0;
    int samples = 0;
    std::optional<std::int64_t> end_tick, end_sample;
};
struct AudioInputFrameClock {
    AudioSourceFrameClock source;
    std::int64_t start = 0, end = 0;
};
struct AudioInputClockSelection {
    AudioInputFrameClock frame;
    std::int64_t explicit_gap = 0;
    std::int64_t correction = 0;
};
inline std::int64_t audio_clock_add(std::int64_t value, std::int64_t offset) {
    if ((offset > 0 && value > INT64_MAX - offset)
        || (offset < 0 && value < INT64_MIN - offset))
        throw std::length_error("video audio input clock addition overflow");
    return value + offset;
}
inline std::int64_t audio_clock_subtract(std::int64_t value, std::int64_t offset) {
    if ((offset > 0 && value < INT64_MIN + offset)
        || (offset < 0 && value > INT64_MAX + offset))
        throw std::length_error("video audio input clock difference overflow");
    return value - offset;
}
// Bridge policy for a contradictory serial PCM source. Only an observed
// short declared extent on an adjacent source chain can establish correction.
// Later long extents may repay that correction; separately declared gaps are
// retained. This is not a claim about an official engine's player behavior.
inline AudioInputClockSelection select_audio_input_clock(
        const AudioSourceFrameClock& source, const std::optional<AudioInputFrameClock>& previous) {
    if (source.samples <= 0 || source.end_tick.has_value() != source.end_sample.has_value()
        || (source.end_tick && (*source.end_tick <= source.tick || *source.end_sample < source.timestamp_sample)))
        throw std::invalid_argument("video audio input clock frame is invalid");
    AudioInputClockSelection selected;
    selected.frame.source = source;
    selected.frame.start = source.sample;
    if (previous) {
        const auto& prior = previous->source;
        if (source.tick < prior.tick || source.sample < prior.sample
            || (source.tick == prior.tick && source.sample == prior.sample))
            throw std::invalid_argument("video audio source timestamp repeated or moved backwards");
        const auto prior_source_end = audio_clock_add(prior.sample, prior.samples);
        const auto debt = audio_clock_subtract(previous->end, prior_source_end);
        if (debt < 0) throw std::logic_error("video audio input clock correction is negative");
        const bool adjacent_short_extent = prior.end_tick && prior.end_sample
            && source.tick == *prior.end_tick && *prior.end_sample < prior_source_end;
        const bool starts_correction = source.sample < previous->end && adjacent_short_extent;
        if (debt || starts_correction) {
            if (!prior.end_tick || !prior.end_sample)
                throw std::invalid_argument("video audio corrected source clock requires frame duration");
            if (source.tick < *prior.end_tick)
                throw std::invalid_argument("video audio corrected source extents overlap");
            if (source.tick > *prior.end_tick)
                selected.explicit_gap = std::max<std::int64_t>(0,
                    audio_clock_subtract(source.timestamp_sample, *prior.end_sample));
            const auto before_gap = audio_clock_subtract(source.sample, selected.explicit_gap);
            selected.frame.start = audio_clock_add(std::max(previous->end, before_gap), selected.explicit_gap);
        }
    }
    selected.correction = audio_clock_subtract(selected.frame.start, source.sample);
    selected.frame.end = audio_clock_add(selected.frame.start, source.samples);
    return selected;
}

// ASF packet anchors use milliseconds. Place decoded PCM adjacent within
// the supplied codec and timestamp bound. Larger positive anchors open a
// gap and excessive overlaps fail.
inline AudioInputClockSelection select_asf_audio_packet_clock(
        const AudioSourceFrameClock& source, const std::optional<AudioInputFrameClock>& previous,
        std::int64_t maximum_anchor_error) {
    if (source.samples <= 0 || maximum_anchor_error < 0)
        throw std::invalid_argument("ASF audio input clock frame is invalid");
    AudioInputClockSelection selected;
    selected.frame.source = source;
    selected.frame.start = source.sample;
    if (previous) {
        if (source.tick <= previous->source.tick)
            throw std::invalid_argument("video audio source timestamp repeated or moved backwards");
        const auto anchor_delta = audio_clock_subtract(source.timestamp_sample, previous->end);
        if (anchor_delta < -maximum_anchor_error)
            throw std::invalid_argument("ASF audio source samples overlap beyond the packet clock bound");
        if (anchor_delta <= maximum_anchor_error) selected.frame.start = previous->end;
        else {
            selected.frame.start = source.timestamp_sample;
            selected.explicit_gap = anchor_delta;
        }
    }
    selected.correction = audio_clock_subtract(selected.frame.start, source.sample);
    selected.frame.end = audio_clock_add(selected.frame.start, source.samples);
    return selected;
}
}
