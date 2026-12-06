// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include "win32_audio.hpp"
#include <algorithm>
#include <cstring>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

namespace selenis {
namespace {
template<class T> struct ComPtr {
    T* value = nullptr;
    ~ComPtr() { if (value) value->Release(); }
    T** put() { return &value; }
    T* operator->() const { return value; }
};
void check(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        std::ostringstream message;
        message << operation << " failed (HRESULT 0x" << std::hex
                << static_cast<std::uint32_t>(result) << ')';
        throw std::runtime_error(message.str());
    }
}
std::string quote(std::string_view text) {
    std::string result = "\"";
    for (const unsigned char c : text) {
        if (c == '"' || c == '\\') { result += '\\'; result += char(c); }
        else if (c >= 32 && c < 127) result += char(c);
        else result += '?';
    }
    return result + '"';
}
}
struct Win32Audio::Impl {
    HANDLE control = nullptr, audio_event = nullptr;
    mutable std::mutex mutex;
    std::thread worker;
    std::shared_ptr<MediaAudioOutput> output;
    bool stopping = false, paused = true, running = false, device_failed = false;
    std::uint64_t frames_written = 0, underflows = 0, silent_frames = 0;
    unsigned device_rate = 0, device_channels = 0, device_bits = 0;
    std::string error;

    Impl() {
        control = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        audio_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!control || !audio_event) {
            if (control) CloseHandle(control);
            if (audio_event) CloseHandle(audio_event);
            throw std::runtime_error("WASAPI event creation failed");
        }
        try { worker = std::thread([this] { run(); }); }
        catch (...) { CloseHandle(control); CloseHandle(audio_event); throw; }
    }
    ~Impl() {
        shutdown();
        if (output) output->close();
        CloseHandle(audio_event);
        CloseHandle(control);
    }
    void shutdown() {
        { std::lock_guard<std::mutex> lock(mutex); stopping = true; }
        SetEvent(control);
        if (worker.joinable()) worker.join();
    }
    void run() noexcept {
        bool com = false;
        try {
            check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "CoInitializeEx");
            com = true;
            {
                ComPtr<IMMDeviceEnumerator> enumerator;
                ComPtr<IMMDevice> device;
                ComPtr<IAudioClient> client;
                ComPtr<IAudioRenderClient> render;
                check(CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                    IID_IMMDeviceEnumerator, reinterpret_cast<void**>(enumerator.put())), "WASAPI enumerator");
                check(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.put()), "WASAPI default endpoint");
                check(device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr,
                    reinterpret_cast<void**>(client.put())), "WASAPI client");
                WAVEFORMATEX* mix = nullptr;
                check(client->GetMixFormat(&mix), "WASAPI device format");
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    device_rate = mix->nSamplesPerSec; device_channels = mix->nChannels;
                    device_bits = mix->wBitsPerSample;
                }
                CoTaskMemFree(mix);
                WAVEFORMATEX format{};
                format.wFormatTag = WAVE_FORMAT_PCM; format.nChannels = 2;
                format.nSamplesPerSec = 48000; format.wBitsPerSample = 16;
                format.nBlockAlign = 4; format.nAvgBytesPerSec = 48000 * 4;
                check(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
                        | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                    0, 0, &format, nullptr), "WASAPI shared initialization");
                check(client->SetEventHandle(audio_event), "WASAPI event binding");
                UINT32 capacity = 0;
                check(client->GetBufferSize(&capacity), "WASAPI buffer size");
                check(client->GetService(IID_IAudioRenderClient,
                    reinterpret_cast<void**>(render.put())), "WASAPI render service");
                bool playing = false;
                HANDLE events[] = {control, audio_event};
                for (;;) {
                    bool stop, play;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        stop = stopping; play = !paused && bool(output);
                    }
                    if (stop) break;
                    if (!play && playing) {
                        check(client->Stop(), "WASAPI stop");
                        check(client->Reset(), "WASAPI reset");
                        playing = false;
                        std::lock_guard<std::mutex> lock(mutex); running = false;
                    }
                    if (play && !playing) {
                        check(client->Start(), "WASAPI start");
                        playing = true;
                        std::lock_guard<std::mutex> lock(mutex); running = true;
                    }
                    const auto result = WaitForMultipleObjects(2, events, FALSE, INFINITE);
                    if (result == WAIT_OBJECT_0) continue;
                    if (result != WAIT_OBJECT_0 + 1) throw std::runtime_error("WASAPI event wait failed");
                    if (!playing) continue;
                    UINT32 padding = 0;
                    check(client->GetCurrentPadding(&padding), "WASAPI padding");
                    if (padding > capacity) throw std::runtime_error("WASAPI padding exceeds buffer size");
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (!padding && frames_written) ++underflows;
                    }
                    auto available = capacity - padding;
                    while (available) {
                        const auto count = std::min<UINT32>(available, 4096);
                        BYTE* data = nullptr;
                        check(render->GetBuffer(count, &data), "WASAPI buffer acquire");
                        bool silent = true;
                        try {
                            std::lock_guard<std::mutex> lock(mutex);
                            if (!paused && output) {
                                const auto mixed = output->mix(count);
                                if (mixed.stereo.size() == std::size_t(count) * 2) {
                                    std::memcpy(data, mixed.stereo.data(), std::size_t(count) * 4);
                                    silent = false;
                                } else {
                                    ++underflows;
                                }
                            }
                            if (silent) silent_frames += count;
                            frames_written += count;
                        } catch (...) {
                            render->ReleaseBuffer(count, AUDCLNT_BUFFERFLAGS_SILENT);
                            throw;
                        }
                        check(render->ReleaseBuffer(count, silent ? AUDCLNT_BUFFERFLAGS_SILENT : 0),
                            "WASAPI buffer release");
                        available -= count;
                    }
                }
                if (playing) client->Stop();
                { std::lock_guard<std::mutex> lock(mutex); running = false; }
            }
            CoUninitialize();
        } catch (const std::exception& failure) {
            { std::lock_guard<std::mutex> lock(mutex);
              running = false; device_failed = true; error = failure.what(); }
            if (com) CoUninitialize();
        }
    }
};
Win32Audio::Win32Audio() : impl_(std::make_unique<Impl>()) {}
Win32Audio::~Win32Audio() = default;
void Win32Audio::install(std::shared_ptr<MediaAudioOutput> output) {
    std::shared_ptr<MediaAudioOutput> previous;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        previous = std::exchange(impl_->output, std::move(output));
        impl_->paused = !impl_->output;
    }
    if (previous) previous->close();
    SetEvent(impl_->control);
}
void Win32Audio::detach() { pause(); install({}); }
void Win32Audio::pause() {
    { std::lock_guard<std::mutex> lock(impl_->mutex); impl_->paused = true; }
    SetEvent(impl_->control);
}
void Win32Audio::shutdown() { impl_->shutdown(); }
bool Win32Audio::attached() const {
    std::lock_guard<std::mutex> lock(impl_->mutex); return bool(impl_->output);
}
bool Win32Audio::needs_output() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return !impl_->device_failed && impl_->output && !impl_->output->active();
}
std::string Win32Audio::status() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::ostringstream out;
    out << "{\"backend\":\"wasapi\",\"attached\":" << (impl_->output?"true":"false")
        << ",\"running\":" << (impl_->running?"true":"false")
        << ",\"frames_written\":" << impl_->frames_written
        << ",\"underflows\":" << impl_->underflows << ",\"underflow_policy\":\"empty_padding_or_short_mix\""
        << ",\"silent_frames\":" << impl_->silent_frames
        << ",\"requested_format\":\"48000 Hz stereo int16\",\"device_format\":{\"sample_rate\":"
        << impl_->device_rate << ",\"channels\":" << impl_->device_channels
        << ",\"bits_per_sample\":" << impl_->device_bits << "},\"error\":"
        << (impl_->error.empty()?"null":quote(impl_->error)) << '}';
    return out.str();
}
}
