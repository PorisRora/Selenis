// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/media_audio.hpp"
#include <memory>
#include <string>

namespace selenis {
class HostAudioSink {
public:
    virtual ~HostAudioSink() = default;
    virtual void install(std::shared_ptr<MediaAudioOutput>) = 0;
    virtual void detach() = 0;
    virtual void pause() = 0;
    virtual bool attached() const = 0;
    virtual bool needs_output() const = 0;
    virtual std::string status() const = 0;
};
}
