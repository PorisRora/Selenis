// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

// Test declarations for the subset used by android_audio_stream.hpp.
// The Android target always builds against the NDK header.
struct AAudioStreamBuilder;
struct AAudioStream;
using aaudio_result_t = std::int32_t;
using aaudio_format_t = std::int32_t;
using aaudio_performance_mode_t = std::int32_t;
constexpr std::int32_t AAUDIO_OK = 0;
constexpr std::int32_t AAUDIO_DIRECTION_OUTPUT = 0;
constexpr std::int32_t AAUDIO_SHARING_MODE_SHARED = 1;
constexpr std::int32_t AAUDIO_FORMAT_PCM_I16 = 1;
constexpr std::int32_t AAUDIO_PERFORMANCE_MODE_NONE = 10;
constexpr std::int32_t AAUDIO_PERFORMANCE_MODE_LOW_LATENCY = 12;

aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder**);
aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder*);
void AAudioStreamBuilder_setDirection(AAudioStreamBuilder*, std::int32_t);
void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder*, std::int32_t);
void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder*, aaudio_performance_mode_t);
void AAudioStreamBuilder_setFormat(AAudioStreamBuilder*, aaudio_format_t);
void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder*, std::int32_t);
void AAudioStreamBuilder_setSampleRate(AAudioStreamBuilder*, std::int32_t);
aaudio_result_t AAudioStreamBuilder_openStream(AAudioStreamBuilder*, AAudioStream**);
std::int32_t AAudioStream_getSampleRate(AAudioStream*);
std::int32_t AAudioStream_getChannelCount(AAudioStream*);
aaudio_format_t AAudioStream_getFormat(AAudioStream*);
aaudio_result_t AAudioStream_requestStart(AAudioStream*);
aaudio_result_t AAudioStream_close(AAudioStream*);
