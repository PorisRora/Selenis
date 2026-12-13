// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/gles_renderer.hpp"
#include "selenis/game_inspection.hpp"
#include "selenis/mounted_emote.hpp"
#include "selenis/serica_feature.hpp"
#include "packaged_game.hpp"
#include "selenis/runtime.hpp"
#include "android_audio_reconnect.hpp"
#include "android_fullscreen_movie.hpp"
#include "android_audio_stream.hpp"
#include <android/log.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <sstream>
#include <system_error>
#include <thread>
#include <utility>

#include "window_repeat_proof.hpp"
namespace {
using namespace selenis;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;
constexpr auto log_tag = "Selenis";
constexpr int sample_rate = 48000;
constexpr int audio_chunk = 480;

std::string utf8(JNIEnv* env, jbyteArray bytes) {
    if (!bytes) return {};
    std::string value(static_cast<std::size_t>(env->GetArrayLength(bytes)), '\0');
    if (!value.empty())
        env->GetByteArrayRegion(bytes, 0, static_cast<jsize>(value.size()), reinterpret_cast<jbyte*>(value.data()));
    return value;
}
std::map<std::string,int> document_handles(JNIEnv* env, jobjectArray names, jintArray fds) {
    std::map<std::string, int> documents;
    if ((names == nullptr) != (fds == nullptr)) throw std::invalid_argument("incomplete document mount");
    if (names) {
        const auto count = env->GetArrayLength(names);
        if (count != env->GetArrayLength(fds) || count > 128) throw std::invalid_argument("invalid document mount");
        for (jsize i = 0; i < count; ++i) {
            const auto name = static_cast<jbyteArray>(env->GetObjectArrayElement(names, i));
            jint fd = -1;
            env->GetIntArrayRegion(fds, i, 1, &fd);
            const auto key = utf8(env, name);
            env->DeleteLocalRef(name);
            if (key.empty() || key == "." || key == ".." || key.find_first_of("/\\\\") != key.npos
                || key.find('\0') != key.npos || fd < 0 || !documents.emplace(key, fd).second)
                throw std::invalid_argument("invalid document pack name or descriptor");
        }
    }
    return documents;
}
jbyteArray java_bytes(JNIEnv* env, std::string_view value) {
    auto data = env->NewByteArray(static_cast<jsize>(value.size()));
    if (data && !value.empty())
        env->SetByteArrayRegion(data, 0, static_cast<jsize>(value.size()), reinterpret_cast<const jbyte*>(value.data()));
    return data;
}
void report_failure(JNIEnv* env, const char* message) {
    __android_log_write(ANDROID_LOG_ERROR, log_tag, message);
    if (env->ExceptionCheck()) return;
    auto exception = env->FindClass("java/lang/IllegalStateException");
    if (exception) env->ThrowNew(exception, message);
}

// Only used after the story commit. The Activity's render thread owns a
// Looper. A host without an Android UI must still keep the saved slot and log.
void show_partial_save_notice(JNIEnv* env, jobject activity) {
    if (env->ExceptionCheck()) return;
    const auto show = [&] {
        const auto context = env->FindClass("android/content/Context");
        if (!context || !env->IsInstanceOf(activity, context)) return;
        const auto toast = env->FindClass("android/widget/Toast");
        if (!toast) return;
        const auto make = env->GetStaticMethodID(toast, "makeText",
            "(Landroid/content/Context;Ljava/lang/CharSequence;I)Landroid/widget/Toast;");
        if (!make) return;
        const auto display = env->GetMethodID(toast, "show", "()V");
        if (!display) return;
        const auto message = env->NewStringUTF("剧情已保存，但全局进度或设置保存失败，请检查存储空间后重试。");
        if (!message) return;
        const auto notice = env->CallStaticObjectMethod(toast, make, activity, message, jint{1});
        if (!env->ExceptionCheck() && notice) env->CallVoidMethod(notice, display);
    };
    show();
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        __android_log_write(ANDROID_LOG_WARN, log_tag, "could not display partial-save notice");
    }
    // All refs are local to this nativeFrame call.
}
class LocalFrame final {
public:
    explicit LocalFrame(JNIEnv* env) : env_(env) {
        if (env_->PushLocalFrame(8) < 0) throw std::runtime_error("cannot allocate JNI local references");
    }
    ~LocalFrame() { env_->PopLocalFrame(nullptr); }
    LocalFrame(const LocalFrame&) = delete;
    LocalFrame& operator=(const LocalFrame&) = delete;
private:
    JNIEnv* env_;
};
enum class TouchPolicy { automatic, on, off };
TouchPolicy touch_policy(JNIEnv* env, jobject activity) {
    LocalFrame locals(env);
    const auto type = env->GetObjectClass(activity);
    if (!type) throw std::runtime_error("cannot read Activity class");
    const auto intent_method = env->GetMethodID(type, "getIntent", "()Landroid/content/Intent;");
    if (!intent_method) throw std::runtime_error("cannot get launch Intent");
    const auto intent = env->CallObjectMethod(activity, intent_method);
    if (!intent || env->ExceptionCheck()) throw std::runtime_error("cannot read launch Intent");
    const auto intent_type = env->GetObjectClass(intent);
    if (!intent_type) throw std::runtime_error("cannot read Intent class");
    const auto extra = env->GetMethodID(intent_type, "getStringExtra", "(Ljava/lang/String;)Ljava/lang/String;");
    if (!extra) throw std::runtime_error("cannot read touch policy");
    const auto key = env->NewStringUTF("org.selenis.player.PC_TOUCH_COMPAT");
    if (!key) throw std::runtime_error("cannot allocate touch policy key");
    const auto value = static_cast<jstring>(env->CallObjectMethod(intent, extra, key));
    if (env->ExceptionCheck()) throw std::runtime_error("cannot read touch policy extra");
    if (!value) return TouchPolicy::automatic;
    const auto size = env->GetStringLength(value);
    jchar chars[4]{};
    if (size < 2 || size > 4) return TouchPolicy::off;
    env->GetStringRegion(value, 0, size, chars);
    if (env->ExceptionCheck()) throw std::runtime_error("cannot read touch policy value");
    if (size == 2 && chars[0] == 'o' && chars[1] == 'n') return TouchPolicy::on;
    if (size == 4 && chars[0] == 'a' && chars[1] == 'u' && chars[2] == 't' && chars[3] == 'o')
        return TouchPolicy::automatic;
    return TouchPolicy::off;
}
struct ReleaseWindow {
    void operator()(ANativeWindow* window) const noexcept { ANativeWindow_release(window); }
};
using Window = std::unique_ptr<ANativeWindow, ReleaseWindow>;

// AAudio performs blocking PCM writes on a device thread. That thread owns only
// the mix lease, never Runtime, Lua, the resource mount, or the GLES context.
class AudioDevice {
public:
    ~AudioDevice() { stop(); }
    bool start() {
        if (stream_) return available_.load();
        stream_ = start_android_output_stream(sample_rate);
        if (!stream_) return false;
        available_ = true;
        try {
            worker_ = std::thread([this] { write_frames(); });
        } catch (const std::system_error& error) {
            __android_log_print(ANDROID_LOG_WARN, log_tag, "AAudio worker unavailable %s", error.what());
            stop();
            return false;
        }
        return true;
    }
    void stop() {
        available_ = false;
        if (worker_.joinable()) worker_.join();
        if (stream_) {
            AAudioStream_requestStop(stream_);
            AAudioStream_close(stream_);
            stream_ = nullptr;
        }
    }
    bool active() const { return available_.load(); }
    bool needs_output() const {
        const auto playback = std::atomic_load(&playback_);
        return !playback || !playback->active();
    }
    void bind(std::shared_ptr<MediaAudioOutput> playback) { std::atomic_store(&playback_, std::move(playback)); }
private:
    void write_frames() noexcept {
        try {
            std::array<std::int16_t, audio_chunk * 2> silence{};
            while (available_) {
                const auto playback = std::atomic_load(&playback_);
                AudioMixResult pcm;
                if (playback && playback->active()) {
                    try { pcm = playback->mix(audio_chunk); }
                    catch (const std::logic_error&) {
                        if (playback->active()) throw;
                    }
                }
                const auto* data = pcm.stereo.size() == silence.size() ? pcm.stereo.data() : silence.data();
                auto left = audio_chunk;
                auto last_progress = Clock::now();
                while (left && available_) {
                    if (pcm.stereo.size() == silence.size() && playback && !playback->active()) break;
                    const auto count = AAudioStream_write(stream_, data, left, 50'000'000);
                    if (count == 0 || count == AAUDIO_ERROR_TIMEOUT) {
                        if (Clock::now() - last_progress < std::chrono::seconds(1)) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            continue;
                        }
                        __android_log_write(ANDROID_LOG_WARN, log_tag, "AAudio write made no progress");
                        available_ = false;
                        break;
                    }
                    if (count < 0) {
                        __android_log_print(ANDROID_LOG_ERROR, log_tag, "AAudio write failed %s", AAudio_convertResultToText(count));
                        available_ = false;
                        break;
                    }
                    left -= count;
                    data += 2 * count;
                    last_progress = Clock::now();
                }
            }
        } catch (const std::exception& error) {
            __android_log_print(ANDROID_LOG_ERROR, log_tag, "media mix failed %s", error.what());
            available_ = false;
        } catch (...) {
            __android_log_write(ANDROID_LOG_ERROR, log_tag, "media mix raised an unknown exception");
            available_ = false;
        }
    }

    std::shared_ptr<MediaAudioOutput> playback_;
    AAudioStream* stream_ = nullptr;
    std::atomic_bool available_{false};
    std::thread worker_;
};

std::shared_ptr<const std::string> platform_font(FreeTypeFontLimits limits) {
    for (const auto* path : {"/system/fonts/NotoSansCJK-Regular.ttc", "/system/fonts/DroidSansFallback.ttf",
                            "/product/fonts/NotoSansCJK-Regular.ttc", "/system/fonts/NotoSansJP-Regular.otf",
                            "/system/fonts/NotoSansCJKjp-Regular.otf", "/system/fonts/Roboto-Regular.ttf",
                            "/system/fonts/RobotoStatic-Regular.ttf", "/system/fonts/NotoSans-Regular.ttf"}) {
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        if (!input) continue;
        const auto count = input.tellg();
        if (count <= 0 || static_cast<std::uint64_t>(count) > limits.max_font_bytes) continue;
        std::string bytes(static_cast<std::size_t>(count), '\0');
        input.seekg(0);
        if (input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())))
            return std::make_shared<const std::string>(std::move(bytes));
    }
    return {};
}
void add_system_services(RuntimeOptions& options, std::shared_ptr<IsolatedFileStore> store) {
    options.enable_readonly_lua_io = true;
    options.enable_lua_system_services = true;
    options.initialize_lua_platform_variables = true;
    options.lua_system_services.wall_time = [] { return static_cast<std::int64_t>(std::time(nullptr)); };
    options.lua_system_services.monotonic_time = [] {
        return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
    };
    options.lua_system_services.calendar_time = lua_system_calendar_time_utc;
    options.lua_system_services.platform_info = [] { return LuaSystemPlatformInfo{"android", std::nullopt}; };
    options.lua_system_services.remove = [store](std::string_view name) {
        return store->remove(name) ? LuaSystemFileResult{true, {}, 0}
            : LuaSystemFileResult{false, "isolated file not found", ENOENT};
    };
    options.lua_system_services.rename = [store](std::string_view from, std::string_view to) {
        return store->rename(from, to) ? LuaSystemFileResult{true, {}, 0}
            : LuaSystemFileResult{false, "isolated file not found", ENOENT};
    };
}

std::optional<std::string> configured_save_directory(JNIEnv* env, jobject activity, const std::string& game) {
    const auto type = env->GetObjectClass(activity);
    const auto get_intent = type ? env->GetMethodID(type, "getIntent", "()Landroid/content/Intent;") : nullptr;
    const auto intent = get_intent ? env->CallObjectMethod(activity, get_intent) : nullptr;
    if (!intent || env->ExceptionCheck()) throw std::runtime_error("cannot read game launch intent");
    const auto intent_type = env->GetObjectClass(intent);
    const auto get_extra = intent_type ? env->GetMethodID(intent_type, "getStringExtra", "(Ljava/lang/String;)Ljava/lang/String;") : nullptr;
    const auto key = get_extra ? env->NewStringUTF("SaveDataPath") : nullptr;
    if (!key) throw std::runtime_error("cannot read SaveDataPath launch setting");
    const auto value = static_cast<jstring>(env->CallObjectMethod(intent, get_extra, key));
    if (env->ExceptionCheck()) throw std::runtime_error("cannot read SaveDataPath launch setting");
    if (!value) {
        // tyn's game-library launch grants the selected game directory to both cores.
        // A scoped or standalone launch keeps the caller's private per-game store.
        const auto has_extra = env->GetMethodID(intent_type,"hasExtra","(Ljava/lang/String;)Z");
        const auto boolean_extra = env->GetMethodID(intent_type,"getBooleanExtra","(Ljava/lang/String;Z)Z");
        const auto library_key = env->NewStringUTF("rootUri");
        const auto scoped_key = env->NewStringUTF("scopedSaveDir");
        if (!has_extra || !boolean_extra || !library_key || !scoped_key)
            throw std::runtime_error("cannot read the launch storage policy");
        const bool library = env->CallBooleanMethod(intent,has_extra,library_key);
        if (env->ExceptionCheck()) throw std::runtime_error("cannot read the game-library launch");
        const bool scoped = env->CallBooleanMethod(intent,boolean_extra,scoped_key,JNI_FALSE);
        if (env->ExceptionCheck()) throw std::runtime_error("cannot read the scoped-save policy");
        if (library && !scoped) return game;
        return std::nullopt;
    }
    if (env->GetStringLength(value) > 1024) throw std::invalid_argument("SaveDataPath exceeds the path limit");
    const auto string_type = env->GetObjectClass(value);
    const auto get_bytes = string_type ? env->GetMethodID(string_type, "getBytes", "(Ljava/lang/String;)[B") : nullptr;
    const auto encoding = get_bytes ? env->NewStringUTF("UTF-8") : nullptr;
    if (!encoding) throw std::runtime_error("cannot encode SaveDataPath");
    const auto bytes = static_cast<jbyteArray>(env->CallObjectMethod(value, get_bytes, encoding));
    if (env->ExceptionCheck() || !bytes) throw std::runtime_error("cannot encode SaveDataPath");
    return utf8(env, bytes);
}

class Player {
    using RepeatProof = selenis::android_player::WindowRepeatProof;
    RepeatProof repeat_;
    selenis::android_player::SubmittedWindow submitted_;
    Clock::time_point last_present_{};
    Clock::time_point next_save_notice_{};
    bool reported_diagnostic_loss_ = false;
    int surface_format_=-1;

public:
    Player(const fs::path& source, const fs::path& save_root, const SaveDataPath& selected_save_path, bool configured, bool allow_serica, const std::map<std::string, int>& documents, TouchPolicy touch_mode)
        : game_(open_packaged_game(source, "ANDROID", {}, documents)),
          store_(configured ? IsolatedFileStore::open_native_saves(selected_save_path.store_root(),selected_save_path.directory())
                            : fs::exists(save_root) ? IsolatedFileStore::reopen_existing(save_root)
                                                   : IsolatedFileStore::create_directory(save_root)),
          host_(std::make_shared<HeadlessHost>()),
#ifdef SELENIS_ANDROID_FORCE_GLES2
          renderer_(std::make_shared<GlesRenderer>(GlesRenderer::Options{GlesRenderer::MissingUserSampler::reject, false})) {
        if (renderer_->identity().context_client_version != 2)
            throw std::runtime_error("forced GLES2 path requires a GLES2 context");
#else
          renderer_(std::make_shared<GlesRenderer>()) {
#endif
        renderer_->set_persistent_thread_context(true);
        RuntimeOptions options;
        options.allow_script_pointer_warp = false;
        options.host_drives_touch_clock = true;
        options.pc_touch_compat = touch_mode == TouchPolicy::on;
        if (touch_mode == TouchPolicy::automatic) {
            const auto inspection = inspect_android_launch(*game_.resources, game_.boot, game_.packs.size(),
                                                            game_.display, false);
            options.pc_touch_compat = inspection.can_launch && inspection.script_os_mode == "forced_windows";
        }
        options.screen_dimensions = ScreenDimensions{game_.display.width, game_.display.height};
        options.system_configuration = game_.startup;
        options.startup_metadata = StartupMetadata{};
        options.asb_identifier_policy = IdentifierPolicy::bounded_bytes;
        options.reference_command_profile = ReferenceCommandProfile::android_arm64_rev3294;
        options.command_error_policy = CommandErrorPolicy::log_and_return;
        #if defined(SELENIS_ANDROID_FRAME_DIAGNOSTICS)
        options.observe_commands = true;
#endif
        options.executable_parameters = [] { return ExecutableParameters{}; };
        options.story_save = [](const SaveIntent&) {};
        options.log_sink = [](const LogEntry& entry) {
            if (entry.level <= 1) __android_log_write(ANDROID_LOG_WARN, log_tag, entry.message.c_str());
        };
        options.enable_resource_fonts = true;
        options.resource_missing_glyph_policy = FreeTypeMissingGlyphPolicy::FaceNotdef;
        options.resource_font_limits.max_total_font_bytes = 128 * 1024 * 1024;
        options.platform_default_font = platform_font(options.resource_font_limits);
        options.enable_resource_video = true;
        options.open_platform_fullscreen_video = [this](const auto& key, auto source, const auto& request,
                                                         auto gain, const auto& limits) {
            return movies_.open(key, std::move(source), request, gain, limits);
        };
        options.enable_scene_raster_cache = true;
        options.surface_limits.max_resources = 1024;
        options.surface_limits.max_pending_jobs = 1024;
        options.surface_limits.encoded_admission_wait = std::chrono::seconds(1);
        options.surface_limits.image.max_rgba_bytes = options.layer_image_limits.image.max_rgba_bytes = 128 * 1024 * 1024;
        options.enable_lua_pluto = true;
        options.lua_pluto_write_format = LuaPlutoWriteFormat::native_data_le64;
        options.lua_io_store = store_;
        options.variable_persistence = VariablePersistenceOptions{store_};
        options.story_slots = RuntimeSlotOptions{};
        options.story_slots->store = store_;
        options.story_slots->write_native_bows = true;
        options.screenshot_output = ScreenshotOutput{store_, {}};
        add_system_services(options, store_);
        options.stage_side_cut_supported = true;
        options.layer_gpu_renderer = renderer_;
        options.layer_shader_compiler = [renderer = renderer_](const LayerShaderSource& shader) {
            return renderer->compile_layer_shader(shader);
        };
        options.transition_frame_renderer = [renderer = renderer_](const DrawList& frame, RenderLimits limits) {
            return renderer->render(frame, limits);
        };
        options.transition_surface_renderer = [renderer=renderer_](const DrawList& frame,RenderLimits limits) {
            return renderer->render_transition_surface(frame,limits);
        };
        options.capture_displayed_frame = [renderer = renderer_](RenderLimits limits) {
            return renderer->capture_displayed(limits);
        };
        const bool serica_permitted = allow_serica && !serica_explicitly_disabled();
        const bool game_has_emote = serica_permitted && has_mounted_psb_resources(*game_.resources);
        const bool serica_ready = game_has_emote && serica_available();
        options.allow_serica_provider = serica_permitted;
        options.defer_serica_provider = serica_permitted && !game_has_emote;
        options.enable_psb_emote = serica_ready;
        provider_status_ = !serica_permitted ? "disabled" : (game_has_emote ? serica_provider_status() : "deferred");
        emote_enabled_ = options.enable_psb_emote;
        __android_log_print(ANDROID_LOG_INFO, log_tag, "Serica provider=%s game_emote=%d",
                            provider_status_, emote_enabled_);
        if (options.enable_psb_emote) options.psb_frame_renderer = renderer_->psb_frame_renderer();
        options.dialog_modal = [](DialogModalRequest) { return true; };
        options.set_save_data_path(selected_save_path, configured);
        runtime_ = std::make_unique<Runtime>(host_, game_.resources, std::move(options));
        const auto& identity = renderer_->identity();
        __android_log_print(ANDROID_LOG_INFO, log_tag,
            "Selenis %s EGL %s | %s | %s; section=%s stage=%dx%d boot=%s store=%s",
            selenis::version, identity.gl_vendor.c_str(), identity.gl_renderer.c_str(), identity.gl_version.c_str(),
            game_.startup.section.c_str(), game_.display.width, game_.display.height,
            game_.boot.c_str(), save_root.filename().c_str());
    }
    ~Player() {
        audio_.stop();
        if (window_) {
            try { renderer_->release_window(); }
            catch (const std::exception& error) { __android_log_write(ANDROID_LOG_ERROR, log_tag, error.what()); }
            catch (...) { __android_log_write(ANDROID_LOG_ERROR, log_tag, "window release failed"); }
        }
    }
    void set_surface(Window window) {
        repeat_.clear();
        if (window_) park_surface(false);
        window_ = std::move(window);
        prior_frame_ms_ = {};
        if (window_) viewport();
    }
    void sync_movie(JNIEnv* env, jobject activity, bool closing = false) {
        movies_.sync(env, activity, movie_foreground_, closing);
    }
    void foreground(bool active) {
        repeat_.clear();
        movie_foreground_ = active;
        prior_frame_ms_ = {};
        audio_reconnect_.foreground(active);
        if (!active) {
            audio_.stop();
            audio_.bind({});
            runtime_->close_audio_output();
            has_audio_lease_ = false;
            runtime_->cancel_touches(input_clock_);
            for (const auto code : {13, 17, 27, 32}) runtime_->cancel_key_press(code);
            park_surface(true);
            return;
        }
        if (!reset_frame_) {
            try { renderer_->set_persistent_thread_context(true); }
            catch (const GlesContextLost&) { reset_frame_ = true; }
        }
        maintain_audio(Clock::now());
    }
    void maintain_audio(Clock::time_point now) {
        if (!audio_reconnect_.begin_attempt(now, audio_.active())) return;
        // The render owner joins the previous writer before replacing its PCM lease.
        audio_.stop();
        audio_.bind({});
        if (has_audio_lease_) {
            runtime_->close_audio_output();
            has_audio_lease_ = false;
        }
        if (!audio_.start())
            __android_log_write(ANDROID_LOG_WARN, log_tag, "AAudio unavailable; simulating PCM until retry");
    }
    std::string debug_info() {
        const auto& gpu = renderer_->identity();
        const auto pos = runtime_->script_position();
        std::ostringstream out;
        out << "Selenis " << selenis::version << "   GLES " << gpu.context_client_version
            << "\n" << gpu.gl_renderer
            << "\nSerica " << provider_status_ << "   E-mote " << (emote_enabled_ ? "on" : "off")
            << "   AAudio " << (audio_.active() ? "on" : "off")
            << "\n" << game_.display.width << "×" << game_.display.height
            << "   PFS " << game_.packs.size() << "   frame " << frame_number_
            << "\n" << (pos.file.empty() ? "—" : pos.file) << "  #" << pos.index
            << "   status " << runtime_->script_status();
        return out.str();
    }
    bool frame(bool& exit_requested, bool& partial_save) {
        if (!window_) return false;
        if (reset_frame_ || redraw_pending_) return restore_gpu_frame();
        const auto began = Clock::now();
        maintain_audio(began);
        const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(began.time_since_epoch());
        const auto dt = prior_frame_ms_ == std::chrono::milliseconds{} ? std::int64_t{0}
            : static_cast<std::int64_t>((stamp - prior_frame_ms_).count());
        prior_frame_ms_ = stamp;
        clock_ += static_cast<std::uint32_t>(std::clamp<std::int64_t>(dt, 0, 1000));
        input_clock_ += static_cast<std::uint64_t>(std::max<std::int64_t>(dt, 0));
        host_->set_milliseconds(clock_);
        InputSnapshot input;
        input.frame_number = ++frame_number_;
        host_->set_input(std::move(input));
        const auto transform = viewport();
        bool did_swap = false;
        const bool device_active = audio_.active();
        try {
            if (!device_active && has_audio_lease_) {
                audio_.bind({});
                runtime_->close_audio_output();
                has_audio_lease_ = false;
            }
            runtime_->advance_input_frame(input_clock_);
            runtime_->pump_surface_results();
            runtime_->step_script_frame(clock_, 256, device_active ? 0 : std::size_t(std::min<std::int64_t>(dt, 250)) * 48);
            if (runtime_->take_exit_request()) {
                exit_requested = true;
                return false;
            }
            if (const auto updated = runtime_->script_clock()) clock_ = *updated;
            host_->set_milliseconds(clock_);
            if (device_active && audio_.needs_output()) {
                runtime_->close_audio_output();
                audio_.bind(std::make_shared<MediaAudioOutput>(runtime_->open_media_audio_output()));
                has_audio_lease_ = true;
            }
            if (device_active) runtime_->prepare_media_audio();
            if (!runtime_->scene_transition_active() && !runtime_->pending_dialog()) runtime_->prepare_text();
            const auto list = runtime_->draw_list(transform.stage_width, transform.stage_height, {0, 0, 0, 1});
            const int format=ANativeWindow_getFormat(window_.get());
            if(format!=surface_format_){repeat_.clear();surface_format_=format;}
            const auto reason=RepeatProof::coverage(list,*renderer_);
            const bool eligible=!emote_enabled_ && runtime_->window_frame_may_repeat()
                && reason==RepeatProof::Reason::eligible;
            const bool same=eligible && (began-last_present_ < std::chrono::milliseconds(250))
                && repeat_.matches(list,transform) && selenis::android_player::WindowOutputAccess::retained(*renderer_,submitted_,window_.get(),transform);
            if(!same){
                did_swap=renderer_->present_window(list,window_.get(),transform);
                if(!did_swap)throw std::runtime_error("EGL could not present to the Android surface");
                runtime_->acknowledge_load_frame();
                if(eligible){
                    repeat_.remember(list,transform);
                    submitted_=selenis::android_player::WindowOutputAccess::submitted(*renderer_);
                }
                else repeat_.clear();
                last_present_=began;
            }

        } catch (const GlesContextLost&) {
            repeat_.clear();
            reset_frame_ = true;
            return restore_gpu_frame();
        } catch (const std::exception& error) {
            repeat_.clear();
            if (renderer_->has_lost_context()) {
                reset_frame_ = true;
                return restore_gpu_frame();
            }
            if (!runtime_->rollback_failed_load_frame()) throw;
            __android_log_print(ANDROID_LOG_WARN, log_tag, "load frame rolled back: %s", error.what());
        }
        for (const auto& diagnostic : runtime_->diagnostics()) {
            __android_log_print(ANDROID_LOG_WARN, log_tag, "diagnostic %s: %s",
                                diagnostic.code.c_str(), diagnostic.message.c_str());
            if (diagnostic.code == "save_global_failed" && began >= next_save_notice_) {
                next_save_notice_ = began + std::chrono::seconds(5);
                partial_save = true;
            }
        }
        const auto lost = runtime_->dropped_diagnostics();
        const auto lost_warnings = runtime_->dropped_warnings();
        if ((lost || lost_warnings) && !reported_diagnostic_loss_) {
            __android_log_print(ANDROID_LOG_WARN, log_tag,
                "runtime reports dropped this frame: diagnostics=%zu warnings=%zu", lost, lost_warnings);
        }
        reported_diagnostic_loss_ = lost || lost_warnings;
        runtime_->clear_diagnostics();
        return did_swap;
    }
    void touch(int action, int id, float x, float y) {
        repeat_.clear();
        if (action == 3) { runtime_->cancel_touches(input_clock_); return; }
        if (!old_view_) return;
        // The runtime hit geometry uses raw stage pixels. Project Android
        // view pixels before feeding both its hit and touch-gesture paths.
        const auto& view = *old_view_;
        const Point point{std::floor((x - view.anchor_x) * view.input_ratio),
                          std::floor((y - view.anchor_y) * view.input_ratio)};
        switch (action) {
            case 0: runtime_->touches_began(id, point, input_clock_); break;
            case 1: runtime_->touches_moved(id, point, input_clock_); break;
            case 2: runtime_->touches_ended(id, point, input_clock_); break;
        }
    }
    void key(int code, bool down) {
        repeat_.clear(); runtime_->report_key_press(code, down); }
    std::optional<DialogModalRequest> pending_dialog() {
        auto dialog = runtime_->pending_dialog();
        if (!dialog || dialog->token == pending_token_) return {};
        if (dialog->token == retry_token_) dialog->message = retry_text_;
        return dialog;
    }
    void dialog_presented(std::uint64_t token) noexcept { pending_token_ = token; }
    void close_dialog(std::uint64_t token, bool confirmed, std::string text) {
        repeat_.clear();
        if (token != pending_token_ || !token) return;
        try {
            runtime_->complete_dialog(token, {confirmed, text});
        } catch (const Cp932InputError&) {
            const auto dialog = runtime_->pending_dialog();
            if (!confirmed || !dialog || !dialog->textfield || dialog->token != token) throw;
            retry_text_ = std::move(text);
            retry_token_ = token;
            pending_token_ = 0;
            return;
        }
        retry_text_.clear();
        retry_token_ = 0;
        pending_token_ = 0;
    }

private:
    bool reset_frame_ = false;
    android_movie::Host movies_;
    bool movie_foreground_ = false;
    bool redraw_pending_ = false;

    void park_surface(bool unbind) {
        if (reset_frame_) return;
        try {
            renderer_->release_window();
            if (unbind) renderer_->set_persistent_thread_context(false);
        } catch (const GlesContextLost&) {
            reset_frame_ = true;
        }
    }

    bool restore_gpu_frame() {
        repeat_.clear();
        prior_frame_ms_ = {};
        try {
            if (reset_frame_) {
                renderer_->recover_context();
                renderer_->set_persistent_thread_context(true);
                if (const auto updated = runtime_->script_clock()) clock_ = *updated;
                host_->set_milliseconds(clock_);
                runtime_->recover_gpu_frame();
                reset_frame_ = false;
                redraw_pending_ = true;
                __android_log_write(ANDROID_LOG_INFO, log_tag, "EGL context rebuilt");
            }
            const auto transform = viewport();
            const auto draw = runtime_->draw_list(transform.stage_width, transform.stage_height, {0, 0, 0, 1});
            if (!renderer_->present_window(draw, window_.get(), transform)) return false;
            runtime_->acknowledge_load_frame();
            redraw_pending_ = false;
            return true;
        } catch (const GlesContextLost&) {
            reset_frame_ = true;
            return false;
        } catch (const std::exception& error) {
            if (renderer_->has_lost_context()) {
                reset_frame_ = true;
                return false;
            }
            if (!runtime_->rollback_failed_load_frame()) throw;
            __android_log_print(ANDROID_LOG_WARN, log_tag, "load frame rolled back: %s", error.what());
            return false;
        }
    }

    StageViewport viewport() {
        const auto width = ANativeWindow_getWidth(window_.get()), height = ANativeWindow_getHeight(window_.get());
        const auto cut = runtime_->peek_variable("ini.SideCut");
        const auto result = stage_viewport(static_cast<unsigned>(game_.display.width), static_cast<unsigned>(game_.display.height),
            static_cast<unsigned>(std::max(width, 1)), static_cast<unsigned>(std::max(height, 1)),
            cut && script_value_text(*cut) == "1");
        if (!old_view_ || old_view_->surface_width != result.surface_width ||
            old_view_->surface_height != result.surface_height || old_view_->input_ratio != result.input_ratio ||
            old_view_->anchor_x != result.anchor_x || old_view_->anchor_y != result.anchor_y) {
            runtime_->resize_video_viewport(result.stage_width, result.stage_height);
            old_view_ = result;
        }
        return result;
    }

    const char* provider_status_ = "disabled";
    bool emote_enabled_ = false;
    PackagedGame game_;
    std::shared_ptr<IsolatedFileStore> store_;
    std::shared_ptr<HeadlessHost> host_;
    Window window_;
    std::shared_ptr<GlesRenderer> renderer_;
    std::unique_ptr<Runtime> runtime_;
    AudioDevice audio_;
    AndroidAudioReconnect audio_reconnect_;
    std::optional<StageViewport> old_view_;
    std::chrono::milliseconds prior_frame_ms_{};
    bool has_audio_lease_ = false;
    // The scheduler uses zero to mean that a timed wait is unarmed.
    std::uint32_t clock_ = 1, frame_number_ = 0;
    std::uint64_t input_clock_ = 0, pending_token_ = 0;
    std::uint64_t retry_token_ = 0;
    std::string retry_text_;
};
Player& player(jlong handle) {
    if (!handle) throw std::invalid_argument("Selenis player is not initialized");
    return *reinterpret_cast<Player*>(handle);
}
template<class Call> void checked(JNIEnv* env, Call call) {
    try { call(); }
    catch (const std::exception& error) { report_failure(env, error.what()); }
    catch (...) { report_failure(env, "unexpected native player failure"); }
}
}

#define SELENIS_METHOD(name) Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_##name

extern "C" JNIEXPORT jboolean JNICALL SELENIS_METHOD(nativeSetSericaPath)(JNIEnv* env, jclass cls, jbyteArray path) {
    // Native callers get the same false result. Only report an unexpected
    // exception, never a normal lease conflict or a private library path.
    const auto rejected = [](const char* site) noexcept -> jboolean {
        static std::atomic_flag warned = ATOMIC_FLAG_INIT;
        if (!warned.test_and_set(std::memory_order_relaxed))
            __android_log_write(ANDROID_LOG_WARN, log_tag, site);
        return JNI_FALSE;
    };
    try {
        // Route direct calls through SelenisPlayerActivity's managed loader state so both
        // SelenisHost.configureSericaPath() and nativeSetSericaPath() enforce identical active-session
        // reservation constraints and keep Java/native state synchronized.
        if (cls) {
            const auto route = env->GetStaticMethodID(cls, "routeDirectNativeSericaPath", "([B)I");
            if (route) {
                const jint action = env->CallStaticIntMethod(cls, route, path);
                if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                    return rejected("SERICA_PATH_CALLBACK");
                }
                if (action == 1) return JNI_TRUE;
                if (action != 2) return JNI_FALSE;
                // action == 2: caller is already inside NativeLoaderState; proceed directly below.
            } else {
                // Only fall through to bare-JNI mode when GetStaticMethodID failed specifically
                // with NoSuchMethodError (pure-JNI host without SelenisPlayerActivity's callback);
                // any other failure (e.g. OutOfMemoryError) fails closed without bypassing guards.
                jthrowable pending = env->ExceptionOccurred();
                if (!pending) return JNI_FALSE;
                env->ExceptionClear();
                jclass no_such_method = env->FindClass("java/lang/NoSuchMethodError");
                const bool missing_callback = no_such_method && env->IsInstanceOf(pending, no_such_method);
                if (env->ExceptionCheck()) env->ExceptionClear();
                if (no_such_method) env->DeleteLocalRef(no_such_method);
                env->DeleteLocalRef(pending);
                if (!missing_callback) return rejected("SERICA_PATH_LOOKUP");
            }
        }
        // null resets to automatic discovery; empty byte[] explicitly disables; non-empty UTF-8 sets explicit absolute path.
        if (!path) return selenis::reset_serica_library_path() ? JNI_TRUE : JNI_FALSE;
        const auto len = env->GetArrayLength(path);
        if (len < 0 || len > 4096) return JNI_FALSE;
        if (len == 0) return selenis::configure_serica_library_path(std::string_view{}) ? JNI_TRUE : JNI_FALSE;
        const auto value = utf8(env, path);
        if (env->ExceptionCheck()) return JNI_FALSE;
        return selenis::configure_serica_library_path(value) ? JNI_TRUE : JNI_FALSE;
    } catch (...) {
        return rejected("SERICA_PATH_CONFIGURATION");
    }
}

extern "C" JNIEXPORT jbyteArray JNICALL SELENIS_METHOD(nativeInspect)(JNIEnv* env, jclass, jbyteArray game, jobjectArray names, jintArray fds) {
    try {
        const auto directory = utf8(env, game);
        if (directory.find('\0') != directory.npos)
            throw std::invalid_argument("game directory contains a NUL byte");
        const auto documents = document_handles(env, names, fds);
        if (env->ExceptionCheck()) return nullptr;
        try {
            const auto mount = open_packaged_game(fs::u8path(directory), "ANDROID", {}, documents);
            return java_bytes(env, inspect_android_launch(*mount.resources, mount.boot, mount.packs.size(),
                                                         mount.display).json());
        } catch (const std::exception& error) {
            GameInspection report;
            report.detail.clear();
            for (const unsigned char c : std::string_view(error.what()).substr(0,256))
                report.detail.push_back(c >= 32 && c < 127 ? static_cast<char>(c) : '?');
            return java_bytes(env, report.json());
        }
    } catch (...) {
        if (env->ExceptionCheck()) return nullptr;
        __android_log_write(ANDROID_LOG_WARN, log_tag, "inspection failed before a detailed verdict");
        // This literal remains usable after native allocation or mount failure.
        return java_bytes(env, R"({"schema_version":1,"can_launch":false,"status":"blocked_invalid_mount","framework":"unknown","script_os_mode":"none","entry":null,"pack_count":0,"has_emote":false,"languages":[],"tables":{"windows":[],"android":[],"other_platforms":[],"missing":[],"missing_required":[],"missing_languages":[]},"reason_code":"INVALID_MOUNT","detail":"Invalid game directory, document handles, archive or system.ini."})");
    }
}
extern "C" JNIEXPORT jlong JNICALL SELENIS_METHOD(nativeCreate)(JNIEnv* env, jobject activity, jbyteArray game, jbyteArray saves, jboolean allow_serica, jobjectArray names, jintArray fds) {
    jlong result = 0;
    checked(env, [&] {
        const auto root = fs::u8path(utf8(env, saves));
        const auto game_path = utf8(env,game);
        const auto setting = configured_save_directory(env, activity, game_path);
        const auto selected = setting ? SaveDataPath::from_host(root,*setting) : SaveDataPath::select(root,"save");
        const auto documents = document_handles(env, names, fds);
        result = reinterpret_cast<jlong>(new Player(fs::u8path(game_path), root, selected, setting.has_value(),
                                                    allow_serica == JNI_TRUE, documents, touch_policy(env, activity)));
    });
    return result;
}
extern "C" JNIEXPORT void JNICALL SELENIS_METHOD(nativeSurface)(JNIEnv* env, jobject, jlong handle, jobject surface) {
    checked(env, [&] {
        Window window(surface ? ANativeWindow_fromSurface(env, surface) : nullptr);
        if (surface && !window) throw std::runtime_error("Android Surface has no native window");
        player(handle).set_surface(std::move(window));
    });
}
extern "C" JNIEXPORT void JNICALL SELENIS_METHOD(nativeForeground)(JNIEnv* env, jobject activity, jlong handle, jboolean active) {
    checked(env, [&] { player(handle).foreground(active); player(handle).sync_movie(env, activity); });
}
extern "C" JNIEXPORT jbyteArray JNICALL SELENIS_METHOD(nativeDebugInfo)(JNIEnv* env, jobject, jlong handle) {
    jbyteArray result = nullptr;
    checked(env, [&] { result = java_bytes(env, player(handle).debug_info()); });
    return result;
}
extern "C" JNIEXPORT jboolean JNICALL SELENIS_METHOD(nativeFrame)(JNIEnv* env, jobject view, jlong handle) {
    bool presented = false;
    checked(env, [&] {
        bool exit_requested = false;
        bool partial_save = false;
        presented = player(handle).frame(exit_requested, partial_save);
        if (partial_save) show_partial_save_notice(env, view);
        if (exit_requested) {
            const auto type = env->GetObjectClass(view);
            if (!type) return;
            const auto method = env->GetMethodID(type, "onNativeExitRequested", "()V");
            env->DeleteLocalRef(type);
            if (method) env->CallVoidMethod(view, method);
            return;
        }
        player(handle).sync_movie(env, view);
        if (env->ExceptionCheck()) return;
        if (const auto dialog = player(handle).pending_dialog()) {
            LocalFrame locals(env);
            const auto type = env->GetObjectClass(view);
            if (!type) throw std::runtime_error("cannot read dialog Activity class");
            const auto method = env->GetMethodID(type, "presentDialog", "(J[B[BZZI)V");
            if (!method) throw std::runtime_error("cannot resolve presentDialog");
            const auto title = java_bytes(env, dialog->title);
            if (!title || env->ExceptionCheck()) throw std::runtime_error("cannot prepare dialog title");
            const auto message = java_bytes(env, dialog->message);
            if (!message || env->ExceptionCheck()) throw std::runtime_error("cannot prepare dialog message");
            env->CallVoidMethod(view, method, static_cast<jlong>(dialog->token), title, message,
                static_cast<jboolean>(dialog->varname.has_value()), static_cast<jboolean>(dialog->textfield.has_value()),
                static_cast<jint>(dialog->textfieldsize));
            if (!env->ExceptionCheck()) player(handle).dialog_presented(dialog->token);
        }
    });
    return presented ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL SELENIS_METHOD(nativeTouch)(JNIEnv* env, jobject, jlong handle, jint action, jint id, jfloat x, jfloat y) {
    checked(env, [&] { player(handle).touch(action, id, x, y); });
}
extern "C" JNIEXPORT void JNICALL SELENIS_METHOD(nativeKey)(JNIEnv* env, jobject, jlong handle, jint code, jboolean down) {
    checked(env, [&] { player(handle).key(code, down); });
}
extern "C" JNIEXPORT void JNICALL SELENIS_METHOD(nativeDialog)(JNIEnv* env, jobject, jlong handle, jlong token, jboolean ok, jbyteArray text) {
    checked(env, [&] {
        auto edited = utf8(env, text);
        if (!env->ExceptionCheck()) player(handle).close_dialog(static_cast<std::uint64_t>(token), ok, std::move(edited));
    });
}
extern "C" JNIEXPORT void JNICALL SELENIS_METHOD(nativeDestroy)(JNIEnv* env, jobject activity, jlong handle) {
    if (!handle) return;
    // Closing a platform overlay must not strand the native session or
    // throw a secondary C++ failure through the render thread's teardown.
    std::unique_ptr<Player> session(reinterpret_cast<Player*>(handle));
    try { session->sync_movie(env, activity, true); }
    catch (...) { __android_log_write(ANDROID_LOG_WARN, log_tag, "movie teardown failed"); }
}
