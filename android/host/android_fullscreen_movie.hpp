// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/runtime.hpp"
#include <android/log.h>
#include <jni.h>
#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <mutex>

namespace android_movie {
using namespace selenis;
struct Playback {
    mutable std::mutex mutex;
    VideoInfo info;
    std::shared_ptr<const ResourceStream> source;
    VideoAspectPolicy aspect;
    VideoDecodeLimits limits;
};
// The render thread owns the handle. Binder reads hold a shared lease so
// skipping or destroying the Activity cannot invalidate an in-flight read.
inline std::mutex registry_mutex;
inline std::map<jlong, std::weak_ptr<Playback>> registry;
inline jlong sequence = 0;
inline std::shared_ptr<Playback> find(jlong token) {
    const std::lock_guard<std::mutex> lock(registry_mutex);
    const auto it = registry.find(token);
    return it == registry.end() ? nullptr : it->second.lock();
}
struct Presentation { std::shared_ptr<Playback> state; };
class Session final : public PlatformFullscreenVideo {
public:
    Session(jlong token, std::shared_ptr<Presentation> owner) : token_(token), owner_(std::move(owner)) {}
    ~Session() override {
        const std::lock_guard<std::mutex> lock(registry_mutex);
        registry.erase(token_);
    }
    VideoInfo info() const override {
        const std::lock_guard<std::mutex> lock(owner_->state->mutex);
        return owner_->state->info;
    }
private:
    jlong token_;
    std::shared_ptr<Presentation> owner_;
};
inline void report(jlong token, int event, int width, int height, bool audio, jlong duration, jlong position) {
    const auto state = find(token);
    if (!state) return;
    const std::lock_guard<std::mutex> lock(state->mutex);
    auto& info = state->info;
    if (info.state == VideoState::failed || info.state == VideoState::completed) return;
    if (position >= 0 && position <= INT64_MAX / 1000) info.media_time_us = static_cast<std::uint64_t>(position) * 1000;
    if (event == 1) {
        if (width <= 0 || height <= 0 || static_cast<unsigned>(std::max(width,height)) > state->limits.max_dimension
            || std::uint64_t(width) * height > state->limits.max_rgba_bytes / 4) {
            info.state = VideoState::failed;
            return;
        }
        info.metadata.width = static_cast<unsigned>(width);
        info.metadata.height = static_cast<unsigned>(height);
        info.metadata.has_audio = audio;
        if (duration > 0 && duration <= INT64_MAX / 1000) info.metadata.duration_us = std::uint64_t(duration) * 1000;
    } else if (event == 2) info.state = VideoState::completed;
    else if (event == 3) info.state = VideoState::failed;
    else if (event == 4) info.state = VideoState::paused;
    else if (event == 5) info.state = VideoState::playing;
}
class Host {
public:
    std::unique_ptr<PlatformFullscreenVideo> open(const std::string& key,
        std::shared_ptr<const ResourceStream> source, const VideoCommandRequest& request,
        std::int32_t gain, const VideoDecodeLimits& limits) {
        const auto pos = key.find_last_of('.');
        if (pos == std::string::npos || !source->size() || source->size() > INT64_MAX) return {};
        auto extension = key.substr(pos);
        for (auto& c : extension) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        if (extension != ".mp4" && extension != ".m4v" && extension != ".3gp" && extension != ".webm") return {};
        auto state = std::make_shared<Playback>();
        state->source = std::move(source);
        state->info.state = VideoState::playing;
        state->info.gain = gain;
        state->aspect = request.aspect_policy;
        state->limits = limits;
        jlong token;
        {
            const std::lock_guard<std::mutex> lock(registry_mutex);
            if (sequence == std::numeric_limits<jlong>::max()) throw std::length_error("movie handle sequence exhausted");
            token = ++sequence;
            state->info.handle = static_cast<std::uint64_t>(token);
        }
        auto presentation = std::make_shared<Presentation>(Presentation{state});
        auto result = std::make_unique<Session>(token, presentation);
        {
            const std::lock_guard<std::mutex> lock(registry_mutex);
            registry.emplace(token, state);
        }
        pending_ = presentation;
        return result;
    }
    void sync(JNIEnv* env, jobject activity, bool foreground, bool closing = false) {
        const auto presentation = closing ? nullptr : pending_.lock();
        const auto state = presentation ? presentation->state : nullptr;
        const auto token = state ? static_cast<jlong>(state->info.handle) : 0;
        if (token == shown_ && (!token || foreground == foreground_)) return;
        // JNI is called only on start/close/lifecycle; no GL or Java call in
        // steady game frames. Java posts to the Activity without blocking it.
        const auto type = env->FindClass("com/tyranor/runtime/selenis/FullscreenMovie");
        const auto method = type ? env->GetStaticMethodID(type,"update","(Landroid/app/Activity;JIZZ)V") : nullptr;
        if (method) {
            env->CallStaticVoidMethod(type, method, activity, token, state ? state->info.gain : 0,
                jboolean(state && state->aspect == VideoAspectPolicy::stretch), jboolean(foreground));
        }
        if (type) env->DeleteLocalRef(type);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            __android_log_write(ANDROID_LOG_WARN,"SelenisMovie","system video view unavailable, selecting FFmpeg");
            report(token, 3, 0, 0, false, -1, -1);
        }
        shown_ = token;
        foreground_ = foreground;
    }
private:
    std::weak_ptr<Presentation> pending_;
    jlong shown_ = 0;
    bool foreground_ = false;
};
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_tyranor_runtime_selenis_FullscreenMovie_sourceSize(JNIEnv*, jclass, jlong token) {
    try {
        const auto state = android_movie::find(token);
        return state ? static_cast<jlong>(state->source->size()) : -1;
    } catch (...) {
        __android_log_write(ANDROID_LOG_WARN, "SelenisMovie", "cannot query media source size");
        return -1;
    }
}
extern "C" JNIEXPORT jint JNICALL
Java_com_tyranor_runtime_selenis_FullscreenMovie_sourceRead(JNIEnv* env, jclass, jlong token,
        jlong position, jbyteArray buffer, jint offset, jint size) {
    try {
        if (!buffer || position < 0 || size < 0 || offset < 0 || offset > env->GetArrayLength(buffer) - size)
            throw std::invalid_argument("invalid media read extent");
        if (!size) return 0;
        const auto state = android_movie::find(token);
        if (!state) throw std::runtime_error("media source is closed");
        const auto& src = *state->source;
        if (static_cast<std::uint64_t>(position) >= src.size()) return -1;
        std::array<jbyte,32768> bytes;
        const auto count = std::min({static_cast<std::size_t>(size), bytes.size(), src.max_read_bytes()});
        std::size_t n;
        {
            const std::lock_guard<std::mutex> lock(state->mutex);
            n = src.read_at(position, bytes.data(), count);
        }
        env->SetByteArrayRegion(buffer, offset, static_cast<jsize>(n), bytes.data());
        return static_cast<jint>(n);
    } catch (const std::exception& error) {
        if (env->ExceptionCheck()) return -1;
        const auto type = env->FindClass("java/io/IOException");
        if (type) env->ThrowNew(type, error.what());
    } catch (...) {
        if (env->ExceptionCheck()) return -1;
        const auto type = env->FindClass("java/io/IOException");
        if (type) env->ThrowNew(type, "unexpected media source read failure");
    }
    return -1;
}
extern "C" JNIEXPORT void JNICALL
Java_com_tyranor_runtime_selenis_FullscreenMovie_nativeEvent(JNIEnv*,jclass,jlong token,jint event,
        jint width,jint height,jboolean audio,jlong duration,jlong position) {
    try { android_movie::report(token,event,width,height,audio,duration,position); }
    catch (...) { __android_log_write(ANDROID_LOG_ERROR, "SelenisMovie", "cannot deliver media event"); }
}
