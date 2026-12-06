// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/audio_fades.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace selenis {
static_assert(std::is_nothrow_move_assignable_v<AudioFades>,
              "audio fade continuation publication requires nonthrowing move assignment");
AudioFades::AudioFades(std::size_t maximum_fades) : maximum_fades_(maximum_fades) {
    if (maximum_fades > 4096)
        throw std::invalid_argument("audio fade budget exceeds project maximum 4096");
}
std::size_t AudioFades::metadata_bytes() const noexcept {
    return sizeof(*this) + fades_.capacity() * sizeof(Fade);
}
AudioFadeId AudioFades::schedule(AudioHandle handle, AudioFadeParameter parameter,
                         std::int32_t from, std::int32_t to, std::uint32_t duration,
                         AudioFadeCompletion completion) {
    if (!handle || (parameter != AudioFadeParameter::gain && parameter != AudioFadeParameter::pan
                   && parameter != AudioFadeParameter::stop_gain))
        throw std::invalid_argument("audio fade requires a nonzero handle and known parameter");
    if (parameter == AudioFadeParameter::stop_gain) {
        if (from < 0 || from > 1000 || to != 0
            || (completion != AudioFadeCompletion::stop && completion != AudioFadeCompletion::retire))
            throw std::invalid_argument("timed stop requires attenuation 0..1000 toward zero and stop/retire completion");
    } else if (completion != AudioFadeCompletion::keep_playing)
        throw std::invalid_argument("gain/pan fades cannot stop or retire a track");
    if (!duration || duration > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()))
        throw std::invalid_argument("audio fade requires positive int32 duration");
    if (!next_id_) throw std::overflow_error("audio fade registration ID space exhausted");
    auto staged = fades_;
    auto found = std::find_if(staged.begin(), staged.end(), [&](const Fade& fade) {
        return fade.handle == handle && fade.parameter == parameter;
    });
    const Fade replacement{handle, parameter, from, to, duration, 0, 0, completion,
                           next_id_, AudioFadePhase::reserved, from};
    if (found == staged.end()) {
        if (staged.size() >= maximum_fades_)
            throw std::length_error("audio fade count budget exceeded");
        staged.push_back(replacement);
    } else *found = replacement;
    const auto new_epoch = fades_.empty();
    fades_.swap(staged);
    if (new_epoch) now_.reset();
    const auto id = next_id_;
    next_id_ = id == std::numeric_limits<AudioFadeId>::max() ? 0 : id + 1;
    return id;
}
std::optional<AudioFadeRegistration> AudioFades::query(AudioFadeId id) const noexcept {
    if (!id) return std::nullopt;
    for (const auto phase : {AudioFadePhase::active, AudioFadePhase::reserved})
        for (const auto& fade : fades_)
            if (fade.id == id && fade.phase == phase)
                return AudioFadeRegistration{fade.id, fade.handle, fade.parameter,
                    fade.from, fade.to, fade.current, fade.duration, fade.start, fade.end,
                    fade.completion, fade.phase};
    return std::nullopt;
}
void AudioFades::prepare_registration_adoption(const AudioFades& live) {
    if (!fades_.empty() || now_)
        throw std::logic_error("audio fade adoption requires an empty candidate");
    if (!next_id_ || !live.next_id_) next_id_ = 0;
    else next_id_ = std::max(next_id_, live.next_id_);
}
bool AudioFades::edit_target(AudioFadeId id, std::int32_t to) {
    if (!id) return false;
    for (const auto phase : {AudioFadePhase::active, AudioFadePhase::reserved})
        for (auto& fade : fades_)
            if (fade.id == id && fade.phase == phase) {
                if (fade.parameter == AudioFadeParameter::stop_gain && to != 0)
                    throw std::invalid_argument("timed-stop registration requires a zero endpoint");
                fade.to = to;
                return true;
            }
    return false;
}
void AudioFades::cancel(AudioHandle handle, AudioFadeParameter parameter) noexcept {
    fades_.erase(std::remove_if(fades_.begin(), fades_.end(), [&](const Fade& fade) {
        return fade.handle == handle && fade.parameter == parameter;
    }), fades_.end());
    if (fades_.empty()) now_.reset();
}
void AudioFades::cancel(AudioHandle handle) noexcept {
    fades_.erase(std::remove_if(fades_.begin(), fades_.end(), [&](const Fade& fade) {
        return fade.handle == handle;
    }), fades_.end());
    if (fades_.empty()) now_.reset();
}
void AudioFades::clear() noexcept {
    fades_.clear();
    now_.reset();
}
std::vector<AudioFadeSample> AudioFades::advance(std::uint32_t now) {
    if (fades_.empty()) return {};
    if (now_ && now < *now_) throw std::invalid_argument("audio fade clock decreased");
    auto staged = fades_;
    std::vector<AudioFadeSample> result;
    result.reserve(staged.size());
    for (auto& fade : staged) {
        if (!fade.start) {
            if (fade.duration > std::numeric_limits<std::uint32_t>::max() - now)
                throw std::overflow_error("audio fade deadline wraps the supported clock");
            fade.start = now;
            fade.end = now + fade.duration;
        }
        const bool finished = now > fade.start && now >= fade.end;
        auto value = fade.from;
        if (finished) value = fade.to;
        else if (now > fade.start) {
            const auto slope = (static_cast<double>(fade.to) - fade.from) / fade.duration;
            const auto interpolated = std::fma(slope, static_cast<double>(now - fade.start),
                                               static_cast<double>(fade.from));
            value = static_cast<std::int32_t>(interpolated);
        }
        fade.current = value;
        fade.phase = AudioFadePhase::active;
        result.push_back({fade.handle, fade.parameter, value, finished, fade.completion, fade.id});
    }
    staged.erase(std::remove_if(staged.begin(), staged.end(), [now](const Fade& fade) {
        return now > fade.start && now >= fade.end;
    }), staged.end());
    fades_.swap(staged);
    if (fades_.empty()) now_.reset();
    else now_ = now;
    return result;
}
}
