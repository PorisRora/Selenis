// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/video_decoder.hpp"
#include <exception>

namespace selenis::detail {
// Only decoder input rejections are eligible for the gameplay warning policy.
bool rejected_video_input(const std::exception& error) noexcept;
enum class VideoResourceUse { ordinary, named_layer };
std::unique_ptr<VideoDecoder> open_resource_video_decoder(std::unique_ptr<ResourceStream> stream,
    VideoDecodeLimits limits, std::unique_ptr<ResourceStream> alpha_stream, VideoAlphaEndPolicy alpha_end,
    VideoResourceUse use);

class VideoPixelPool;
// Resource decoders own their input streams. Only a backend that explicitly
// supports a serial handoff can be driven by the layer decode worker.
class ResourceVideoDecoder : public VideoDecoder {
public:
    virtual bool threaded_layer() const noexcept = 0;
    virtual bool has_alpha_companion() const noexcept { return false; }
    virtual void use_pixel_pool(std::shared_ptr<VideoPixelPool>) {}
};
}
