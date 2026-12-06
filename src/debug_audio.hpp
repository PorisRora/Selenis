// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "host_audio_sink.hpp"
#include <memory>
#include <string>
namespace selenis {
// Local preview transport. Owns a PCM consumer thread and a separate bounded,
// nonblocking loopback socket thread. Neither has access to Runtime or stdout.
class DebugAudio : public HostAudioSink {
public:
    DebugAudio();
    ~DebugAudio();
    DebugAudio(const DebugAudio&) = delete;
    DebugAudio& operator=(const DebugAudio&) = delete;
    std::string greeting() const;
    std::string status() const override;
    void install(std::shared_ptr<MediaAudioOutput> output) override;
    void detach() override;
    void pause() override;
    bool attached() const override;
    bool needs_output() const override;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
