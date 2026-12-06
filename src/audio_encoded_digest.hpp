// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "selenis/audio_vorbis.hpp"
#include "selenis/resources.hpp"

#include <mutex>

namespace selenis {

// For immutable resources keep the original stream instead of making a second
// persistent copy of the encoded bytes. A decoder's existing compressed
// buffer can also satisfy a later identity request without an extra read.
class AudioEncodedDigest {
public:
    AudioEncodedDigest() = default;
    AudioEncodedDigest(std::unique_ptr<ResourceStream>, std::shared_ptr<const void> immutable_owner);
    void remember(const std::shared_ptr<const std::string>& bytes);
    std::shared_ptr<const std::string> owned_bytes() const noexcept { return owned_; }
    const std::string& sha1() const;

private:
    mutable std::unique_ptr<ResourceStream> stream_;
    mutable std::shared_ptr<const void> immutable_owner_;
    std::weak_ptr<const std::string> decoder_bytes_;
    std::shared_ptr<const std::string> owned_;
    mutable std::once_flag computed_;
    mutable std::string value_;
};

namespace detail {
bool prepare_vorbis_playback(std::string& encoded, bool force, std::uint32_t output_rate,
    const AudioDecodeLimits&, PcmSound&, std::shared_ptr<AudioEncodedDigest> identity);
}
}
