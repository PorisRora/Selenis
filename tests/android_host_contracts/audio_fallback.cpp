// SPDX-License-Identifier: GPL-3.0-or-later
#include "android_audio_stream.hpp"
#include "android_audio_reconnect.hpp"
#include <array>
#include <cstdlib>
#include <iostream>

enum class Fault { none, builder, open, partial_open, missing_stream, rate, channels, format, start };
struct AAudioStreamBuilder {
    int mode = -1, rate = -1, channels = -1, format = -1, direction = -1, sharing = -1;
};
struct AAudioStream { Fault fault; bool started = false; };

namespace {
std::array<Fault, 2> faults;
int attempts, builders, streams, starts;

void require(bool ok, const char* reason) {
    if (!ok) { std::cerr << reason << '\n'; std::abort(); }
}
void scenario(Fault low, Fault normal, int expected_attempts, bool succeeds) {
    faults = {low, normal};
    attempts = starts = 0;
    AAudioStream* result = start_android_output_stream(48000);
    require(attempts == expected_attempts, "wrong number of open attempts");
    require(builders == 0, "builder survived call");
    require(bool(result) == succeeds && streams == int(succeeds), "wrong stream ownership");
    require(starts == int(succeeds), "duplicate or missing successful start");
    if (result) {
        require(result->started, "unstarted stream published");
        AAudioStream_close(result);
    }
    require(streams == 0, "stream leak");
}
}

aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder** out) {
    require(attempts < 2 && builders == 0 && streams == 0, "attempt overlapped old stream or builder");
    const auto fault = faults[attempts++];
    if (fault == Fault::builder) return -1;
    *out = new AAudioStreamBuilder;
    ++builders;
    return AAUDIO_OK;
}
aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder* b) { delete b; --builders; return AAUDIO_OK; }
void AAudioStreamBuilder_setDirection(AAudioStreamBuilder* b, int v) { b->direction = v; }
void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder* b, int v) { b->sharing = v; }
void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder* b, int v) { b->mode = v; }
void AAudioStreamBuilder_setFormat(AAudioStreamBuilder* b, int v) { b->format = v; }
void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder* b, int v) { b->channels = v; }
void AAudioStreamBuilder_setSampleRate(AAudioStreamBuilder* b, int v) { b->rate = v; }
aaudio_result_t AAudioStreamBuilder_openStream(AAudioStreamBuilder* b, AAudioStream** out) {
    require(b->mode == (attempts == 1 ? AAUDIO_PERFORMANCE_MODE_LOW_LATENCY : AAUDIO_PERFORMANCE_MODE_NONE),
            "wrong profile order");
    require(b->direction == AAUDIO_DIRECTION_OUTPUT && b->sharing == AAUDIO_SHARING_MODE_SHARED &&
            b->rate == 48000 && b->channels == 2 && b->format == AAUDIO_FORMAT_PCM_I16, "PCM contract changed");
    auto fault = faults[attempts - 1];
    if (fault == Fault::open) return -1;
    if (fault == Fault::missing_stream) return AAUDIO_OK;
    *out = new AAudioStream{fault};
    ++streams;
    return fault == Fault::partial_open ? -1 : AAUDIO_OK;
}
int AAudioStream_getSampleRate(AAudioStream* s) { return s->fault == Fault::rate ? 44100 : 48000; }
int AAudioStream_getChannelCount(AAudioStream* s) { return s->fault == Fault::channels ? 1 : 2; }
aaudio_format_t AAudioStream_getFormat(AAudioStream* s) { return s->fault == Fault::format ? 2 : AAUDIO_FORMAT_PCM_I16; }
aaudio_result_t AAudioStream_requestStart(AAudioStream* s) {
    require(s->fault == Fault::none || s->fault == Fault::start, "invalid PCM was started");
    if (s->fault == Fault::start) return -1;
    s->started = true;
    ++starts;
    return AAUDIO_OK;
}
aaudio_result_t AAudioStream_close(AAudioStream* s) { delete s; --streams; return AAUDIO_OK; }

int main() {
    scenario(Fault::none, Fault::open, 1, true);
    for (auto failure : {Fault::builder, Fault::open, Fault::partial_open, Fault::missing_stream,
                         Fault::rate, Fault::channels, Fault::format, Fault::start}) {
        scenario(failure, Fault::none, 2, true);
        scenario(Fault::open, failure, 2, false);
    }
    AndroidAudioReconnect retry;
    AndroidAudioReconnect::Clock::time_point now{};
    retry.foreground(true);
    require(retry.begin_attempt(now, false), "missing foreground attempt");
    require(!retry.begin_attempt(now, false), "immediate retry after both failures");
    require(!retry.begin_attempt(now + std::chrono::milliseconds(249), false), "early retry");
    require(retry.begin_attempt(now + std::chrono::milliseconds(250), false), "backoff did not expire");
    retry.foreground(false);
    require(!retry.begin_attempt(now + std::chrono::seconds(5), false), "background retry");
    std::cout << "17 stream scenarios and foreground backoff passed\n";
}
