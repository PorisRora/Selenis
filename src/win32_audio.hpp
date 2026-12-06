// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "host_audio_sink.hpp"
#include <memory>

namespace selenis {
class Win32Audio final : public HostAudioSink {
public:
    Win32Audio();
    ~Win32Audio() override;
    void install(std::shared_ptr<MediaAudioOutput>) override;
    void detach() override;
    void pause() override;
    bool attached() const override;
    bool needs_output() const override;
    std::string status() const override;
    void shutdown();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
