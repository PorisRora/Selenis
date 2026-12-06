// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <aaudio/AAudio.h>
#include <cstdint>
#include <initializer_list>
#include <memory>

// Runs on the AudioDevice owner thread, before the single PCM writer starts.
static inline AAudioStream* start_android_output_stream(std::int32_t sample_rate) noexcept {
    for (auto mode : {AAUDIO_PERFORMANCE_MODE_LOW_LATENCY, AAUDIO_PERFORMANCE_MODE_NONE}) {
        AAudioStreamBuilder* raw = nullptr;
        const auto created = AAudio_createStreamBuilder(&raw);
        std::unique_ptr<AAudioStreamBuilder, decltype(&AAudioStreamBuilder_delete)> builder(
            raw, AAudioStreamBuilder_delete);
        if (created != AAUDIO_OK || !builder) continue;

        AAudioStreamBuilder_setDirection(builder.get(), AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setSharingMode(builder.get(), AAUDIO_SHARING_MODE_SHARED);
        AAudioStreamBuilder_setPerformanceMode(builder.get(), mode);
        AAudioStreamBuilder_setFormat(builder.get(), AAUDIO_FORMAT_PCM_I16);
        AAudioStreamBuilder_setChannelCount(builder.get(), 2);
        AAudioStreamBuilder_setSampleRate(builder.get(), sample_rate);

        AAudioStream* stream = nullptr;
        const auto opened = AAudioStreamBuilder_openStream(builder.get(), &stream);
        if (opened == AAUDIO_OK && stream &&
            AAudioStream_getSampleRate(stream) == sample_rate &&
            AAudioStream_getChannelCount(stream) == 2 &&
            AAudioStream_getFormat(stream) == AAUDIO_FORMAT_PCM_I16 &&
            AAudioStream_requestStart(stream) == AAUDIO_OK) {
            return stream;
        }
        if (stream) AAudioStream_close(stream);
    }
    return nullptr;
}
