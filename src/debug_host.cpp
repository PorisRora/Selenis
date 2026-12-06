#include "debug_audio.hpp"
#ifdef _WIN32
#include "win32_audio.hpp"
#include "win32_window.hpp"
#include "window_input.hpp"
#endif
// SPDX-License-Identifier: GPL-3.0-or-later
// Explicit debug embedding. The wire accepts typed input/frame commands, never Lua.
#include "selenis/runtime.hpp"
#include "selenis/serica_feature.hpp"
#include "selenis/cpu_renderer.hpp"
#include "selenis/packs.hpp"
#include "selenis/directory_resources.hpp"
#if SELENIS_HAS_SERICA
#include "serica/psb_frame_renderer.hpp"
#endif
#include "selenis/system_configuration.hpp"
#ifdef SELENIS_DEBUG_GLES
#include "selenis/gles_renderer.hpp"
#endif
#include "sha1.hpp"
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <cmath>
#include <deque>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <iostream>
#include <exception>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <string>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <process.h>
#include <io.h>
#include <fcntl.h>
#else
#include <unistd.h>
#endif

using namespace selenis;
namespace {
constexpr std::size_t line_limit = 256;
constexpr std::size_t dialog_text_limit = 16384;
constexpr std::size_t dialog_line_limit = dialog_text_limit * 2 + 64;
constexpr std::size_t max_saves = 128;
constexpr std::uint64_t max_pixels = 1920 * 1080;

LuaSystemPlatformInfo actual_platform_info() {
#ifdef _WIN32
    using VersionQuery = LONG (WINAPI*)(OSVERSIONINFOW*);
    const auto library = GetModuleHandleW(L"ntdll.dll");
    const auto query = library ? reinterpret_cast<VersionQuery>(GetProcAddress(library, "RtlGetVersion")) : nullptr;
    if (!query) throw std::runtime_error("actual Windows version query is unavailable");
    OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    if (query(&version) != 0) throw std::runtime_error("actual Windows version query failed");
    return {"windows", std::to_string(version.dwMajorVersion) + '.' + std::to_string(version.dwMinorVersion)};
#elif defined(__ANDROID__)
    return {"android", std::nullopt};
#else
    return {"linux", std::nullopt};
#endif
}

// Lua's original print uses C stdout. Keep it unchanged and send that output
// to stderr; only this owned duplicate writes protocol bytes to the parent.
class ProtocolBuffer final : public std::streambuf {
public:
    void binary_mode() {
#ifdef _WIN32
        if (_setmode(fd_,_O_BINARY)<0) throw std::runtime_error("cannot set binary protocol mode");
#endif
    }
    ProtocolBuffer() {
        std::fflush(stdout);
#ifdef _WIN32
        fd_ = _dup(1);
        const auto redirected = _dup2(2, 1);
#else
        fd_ = dup(STDOUT_FILENO);
        const auto redirected = dup2(STDERR_FILENO, STDOUT_FILENO);
#endif
        if (fd_ < 0 || redirected < 0) throw std::runtime_error("cannot isolate protocol stdout");
    }
    ~ProtocolBuffer() override {
#ifdef _WIN32
        if (fd_ >= 0) _close(fd_);
#else
        if (fd_ >= 0) close(fd_);
#endif
    }
protected:
    std::streamsize xsputn(const char* data, std::streamsize size) override {
        std::streamsize done = 0;
        while (done < size) {
#ifdef _WIN32
            const auto amount = _write(fd_, data + done, unsigned(size - done));
#else
            const auto amount = write(fd_, data + done, std::size_t(size - done));
#endif
            if (amount < 0 && errno == EINTR) continue;
            if (amount <= 0) break;
            done += amount;
        }
        return done;
    }
    int_type overflow(int_type value) override {
        if (traits_type::eq_int_type(value, traits_type::eof())) return traits_type::not_eof(value);
        const char byte = traits_type::to_char_type(value);
        return xsputn(&byte, 1) == 1 ? value : traits_type::eof();
    }
private:
    int fd_ = -1;
};

// Valid UTF-8 survives JSON; invalid source bytes are visibly replaced, not emitted
// as invalid JSON. Control bytes including embedded NUL are always escaped.
std::string json_string(std::string_view value, std::size_t limit = 4096) {
    std::string out = "\"";
    const auto size = std::min(value.size(), limit);
    constexpr char hex[] = "0123456789abcdef";
    for (std::size_t i = 0; i < size;) {
        const auto c = static_cast<unsigned char>(value[i]);
        if (c == '"' || c == '\\') { out += '\\'; out += char(c); ++i; }
        else if (c < 32) {
            out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; ++i;
        } else if (c < 128) { out += char(c); ++i; }
        else {
            const unsigned count = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3
                : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
            bool valid = count && i + count <= size;
            for (unsigned j = 1; valid && j < count; ++j)
                valid = (static_cast<unsigned char>(value[i+j]) & 0xc0) == 0x80;
            if (valid && count >= 3) {
                const auto second = static_cast<unsigned char>(value[i+1]);
                valid = !(c == 0xe0 && second < 0xa0) && !(c == 0xed && second >= 0xa0)
                    && !(c == 0xf0 && second < 0x90) && !(c == 0xf4 && second >= 0x90);
            }
            if (valid) { out.append(value.substr(i, count)); i += count; }
            else { out += "\\ufffd"; ++i; }
        }
    }
    if (value.size() > limit) out += "...[truncated]";
    return out + '"';
}
std::string base64(const std::vector<unsigned char>& bytes) {
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const auto left = bytes.size() - i;
        const unsigned n = unsigned(bytes[i]) << 16 | (left > 1 ? unsigned(bytes[i+1]) << 8 : 0)
            | (left > 2 ? unsigned(bytes[i+2]) : 0);
        out += alphabet[n >> 18]; out += alphabet[(n >> 12) & 63];
        out += left > 1 ? alphabet[(n >> 6) & 63] : '=';
        out += left > 2 ? alphabet[n & 63] : '=';
    }
    return out;
}
unsigned integer(std::string_view text, unsigned minimum, unsigned maximum) {
    unsigned value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data()+text.size()
        || value < minimum || value > maximum) throw std::invalid_argument("integer outside protocol bounds");
    return value;
}
DialogModalToken dialog_token(std::string_view text) {
    DialogModalToken token = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), token);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()
        || !token || token > DialogModalService::maximum_token)
        throw std::invalid_argument("invalid modal dialog token");
    return token;
}
std::string dialog_text(std::string_view hex) {
    if (hex == "-") return {};
    if (hex.empty() || hex.size() % 2) throw std::invalid_argument("dialog text requires paired UTF8 hex or '-'");
    if (hex.size() > dialog_text_limit * 2) throw std::length_error("dialog text exceeds 16384 UTF8 bytes");
    const auto digit = [](char c) -> unsigned {
        if (c >= '0' && c <= '9') return unsigned(c - '0');
        if (c >= 'a' && c <= 'f') return unsigned(c - 'a') + 10;
        if (c >= 'A' && c <= 'F') return unsigned(c - 'A') + 10;
        throw std::invalid_argument("dialog text requires paired UTF8 hex or '-'");
    };
    std::string text; text.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2)
        text += static_cast<char>((digit(hex[i]) << 4) | digit(hex[i + 1]));
    return text; // Runtime validates the entire UTF8 string before truncation/publication.
}
void video_json(std::ostream& out, const VideoInfo& video) {
    const auto state = video.state == VideoState::playing ? "playing"
        : video.state == VideoState::paused ? "paused"
        : video.state == VideoState::failed ? "failed" : "completed";
    out << "{\"handle\":" << video.handle << ",\"state\":" << json_string(state)
        << ",\"width\":" << video.metadata.width << ",\"height\":" << video.metadata.height
        << ",\"media_time_us\":" << video.media_time_us << ",\"completed_loops\":" << video.completed_loops
        << ",\"gain\":" << video.gain << ",\"has_audio\":" << (video.metadata.has_audio ? "true" : "false")
        << ",\"duration_us\":";
    if (video.metadata.duration_us) out << *video.metadata.duration_us; else out << "null";
    out << '}';
}
void raster_cache_json(std::ostream& out, const SceneRasterCacheStats& cache) {
    out << "{\"hits\":" << cache.hits << ",\"misses\":" << cache.misses
        << ",\"rasterized_passes\":" << cache.rasterized_passes << ",\"retention_skips\":" << cache.retention_skips
        << ",\"entries\":" << cache.entries << ",\"pixel_bytes\":" << cache.pixel_bytes
        << ",\"metadata_bytes\":" << cache.metadata_bytes << '}';
}
double coordinate(const std::string& text, unsigned limit) {
    std::istringstream stream(text); stream.imbue(std::locale::classic());
    double value = -1; stream >> value;
    if (!stream || stream.peek() != std::char_traits<char>::eof() || !std::isfinite(value)
        || value < 0 || value >= limit) throw std::invalid_argument("coordinate outside stage");
    return value;
}
enum class MissingIncludePolicy { halt, observe };
enum class ObserverHaltReason { none, runtime_diagnostic, execution_failure, diagnostic_overflow };
const char* diagnostic_origin(ScriptDiagnosticOrigin origin) noexcept {
    return origin == ScriptDiagnosticOrigin::include_resource ? "include_resource" : "unknown";
}
const char* halt_reason(ObserverHaltReason reason) noexcept {
    switch (reason) {
    case ObserverHaltReason::none: return "none";
    case ObserverHaltReason::runtime_diagnostic: return "runtime_diagnostic";
    case ObserverHaltReason::execution_failure: return "execution_failure";
    case ObserverHaltReason::diagnostic_overflow: return "diagnostic_overflow";
    }
    return "unknown";
}
struct Config {
    IdentifierPolicy asb_identifier_policy = IdentifierPolicy::strict_utf8;
    unsigned width = 640, height = 360;
    std::string root, media_root, emote_prefix, emote_dir, entry, platform, io_write_root, existing_store_root, renderer = "cpu";
    std::string game_directory, ini_section;
    std::optional<std::string> save_data_path;
    std::optional<SystemConfigurationOptions> game_startup;
    std::vector<std::string> packs;
    bool readonly_io = false, profile = false, empty_parameters = false, resource_fonts = false;
    bool system_services = false, lua_pluto = false, resource_video = false, raster_cache = false, psb_emote = false, emote_gpu = false, emote_gpu_es2 = false;
    bool stream_output = false, window = false;
    bool async_audio = false, story_slots = false;
    LuaPlutoWriteFormat pluto_write_format = LuaPlutoWriteFormat::native_data_le64;
    bool pluto_write_format_selected = false;
    FreeTypeMissingGlyphPolicy missing_glyph = FreeTypeMissingGlyphPolicy::Reject;
    std::optional<bool> fullscreen;
    std::optional<unsigned> surface_slots, surface_pixel_mib;
    std::optional<unsigned> raster_cache_mib;
    std::optional<unsigned> audio_pcm_mib, audio_prepare_mib;
    FreeTypeFontLimits font_limits;
    std::string platform_font_path, platform_font_sha1;
    std::shared_ptr<const std::string> platform_font;
    bool font_budget_selected = false;
    std::chrono::milliseconds surface_admission_wait{0};
    bool surface_admission_wait_selected = false;
    WindowNotificationProfile window_notifications = WindowNotificationProfile::none;
    MissingIncludePolicy missing_include_policy = MissingIncludePolicy::halt;
    CommandErrorPolicy command_error_policy = CommandErrorPolicy::strict;
    bool window_notifications_selected = false, missing_include_policy_selected = false;
};
Config configuration(int argc, char** argv) {
    Config c;
    bool game_options_only = true;
    for (int i = 1; i < argc; ++i) {
        const std::string option = argv[i];
        if (option != "--game-dir" && option != "--stream-output" && option != "--window"
            && option != "--async-audio" && option != "--lua-io-write-root" && option != "--store-existing"
            && option != "--save-data-path")
            game_options_only = false;
        if (option == "--readonly-lua-io") c.readonly_io = true;
        else if (option == "--lua-system-services") c.system_services = true;
        else if (option == "--lua-pluto") c.lua_pluto = true;
        else if (option == "--resource-fonts") c.resource_fonts = true;
        else if (option == "--video") c.resource_video = true;
        else if (option == "--emote") c.psb_emote = true;
        else if (option == "--emote-gpu") { c.psb_emote = true; c.emote_gpu = true; }
        else if (option == "--emote-gpu-es2") { c.psb_emote = true; c.emote_gpu = true; c.emote_gpu_es2 = true; }
        else if (option == "--emote-mount") {
            if (i + 2 >= argc || !c.emote_dir.empty())
                throw std::invalid_argument("--emote-mount requires a virtual prefix and one model directory");
            c.emote_prefix = resource_key(argv[++i]);
            c.emote_dir = argv[++i];
            if (c.emote_dir.empty()) throw std::invalid_argument("empty E-mote model directory");
            c.psb_emote = true;
        }
        else if (option == "--raster-cache") c.raster_cache = true;
        else if (option == "--stream-output") c.stream_output = true;
        else if (option == "--async-audio") c.async_audio = true;
        else if (option == "--window" && !c.window) c.window = true;
        else if (option == "--empty-exe-parameters") c.empty_parameters = true;
        else if (option == "--story-slots") c.story_slots = true;
        else {
            if (++i == argc) throw std::invalid_argument("option requires a value");
            const std::string value = argv[i];
            if (option == "--asb-identifiers") {
                if (value == "strict-utf8") c.asb_identifier_policy = IdentifierPolicy::strict_utf8;
                else if (value == "bounded-bytes") c.asb_identifier_policy = IdentifierPolicy::bounded_bytes;
                else throw std::invalid_argument("ASB identifiers require strict-utf8 or bounded-bytes");
            }
            else if (option == "--width") c.width = integer(value, 1, 1920);
            else if (option == "--height") c.height = integer(value, 1, 1080);
            else if (option == "--surface-slots") c.surface_slots = integer(value, 1, 4096);
            else if (option == "--surface-pixel-mib" && !c.surface_pixel_mib)
                c.surface_pixel_mib = integer(value, 64, 2048);
            else if (option == "--raster-cache-mib" && !c.raster_cache_mib)
                c.raster_cache_mib = integer(value, 1, 512);
            else if (option == "--audio-pcm-mib" && !c.audio_pcm_mib) c.audio_pcm_mib = integer(value, 1, 1024);
            else if (option == "--audio-prepare-mib" && !c.audio_prepare_mib) c.audio_prepare_mib = integer(value, 1, 2048);
            else if (option == "--surface-admission-wait-ms" && !c.surface_admission_wait_selected) {
                c.surface_admission_wait = std::chrono::milliseconds(integer(value, 0, 5000));
                c.surface_admission_wait_selected = true;
            }
            else if (option == "--font-bytes") {
                c.font_limits.max_total_font_bytes = integer(value, 1, 128 * 1024 * 1024);
                c.font_budget_selected = true;
            }
            else if (option == "--font-faces") {
                c.font_limits.max_faces = integer(value, 1, 64);
                c.font_budget_selected = true;
            }
            else if (option == "--platform-font" && c.platform_font_path.empty() && !value.empty())
                c.platform_font_path = value;
            else if (option == "--lua-pluto-write-format" && !c.pluto_write_format_selected) {
                if (value == "native-data-le32") c.pluto_write_format = LuaPlutoWriteFormat::native_data_le32;
                else if (value == "native-data-le64") c.pluto_write_format = LuaPlutoWriteFormat::native_data_le64;
                else throw std::invalid_argument("Pluto write format requires bridge, native-data-le32 or native-data-le64");
                c.pluto_write_format_selected = true;
            }
            else if (option == "--font-missing-glyph" && value == "reject") c.missing_glyph = FreeTypeMissingGlyphPolicy::Reject;
            else if (option == "--font-missing-glyph" && value == "notdef") c.missing_glyph = FreeTypeMissingGlyphPolicy::FaceNotdef;
            else if (option == "--renderer" && (value == "cpu" || value == "gles")) c.renderer = value;
            else if (option == "--game-dir" && c.game_directory.empty() && !value.empty()) c.game_directory = value;
            else if (option == "--root" && c.root.empty()) c.root = value;
            else if (option == "--media-root" && c.media_root.empty()) c.media_root = value;
            else if (option == "--lua-io-write-root" && c.io_write_root.empty()) c.io_write_root = value;
            else if (option == "--store-existing" && c.existing_store_root.empty() && !value.empty()) c.existing_store_root = value;
            else if (option == "--save-data-path" && !c.save_data_path && !value.empty()) c.save_data_path = value;
            else if (option == "--pack" && c.packs.size() < 31) c.packs.push_back(value);
            else if (option == "--entry" && c.entry.empty()) c.entry = resource_key(value);
            else if (option == "--script-platform" && (value == "windows" || value == "linux" || value == "android")) c.platform = value;
            else if (option == "--fullscreen") c.fullscreen = integer(value, 0, 1) != 0;
            else if (option == "--reference-profile" && value == "android-arm64-rev3294") c.profile = true;
            else if (option == "--command-error-policy") {
                if (value == "strict") c.command_error_policy = CommandErrorPolicy::strict;
                else if (value == "log-and-return") c.command_error_policy = CommandErrorPolicy::log_and_return;
                else throw std::invalid_argument("command error policy requires strict or log-and-return");
            }
            else if (option == "--window-notifications" && !c.window_notifications_selected
                     && value == "windows-x64-rev3139") {
                c.window_notifications = WindowNotificationProfile::windows_x64_rev3139;
                c.window_notifications_selected = true;
            }
            else if (option == "--missing-include-policy" && !c.missing_include_policy_selected) {
                if (value == "halt") c.missing_include_policy = MissingIncludePolicy::halt;
                else if (value == "observe") c.missing_include_policy = MissingIncludePolicy::observe;
                else throw std::invalid_argument("missing include policy requires halt or observe");
                c.missing_include_policy_selected = true;
            }
            else throw std::invalid_argument("unknown or duplicate startup option");
        }
    }
    if (!c.game_directory.empty()) {
        if (!game_options_only)
            throw std::invalid_argument("--game-dir selects its own mounts, boot script and game options");
        c.window = c.window || !c.stream_output;
#ifdef SELENIS_DEBUG_GLES
        c.renderer = "gles";
#endif
        c.readonly_io = c.system_services = c.lua_pluto = c.resource_fonts = c.resource_video = true;
        c.profile = c.empty_parameters = c.raster_cache = c.story_slots = true;
        c.fullscreen = false;
        c.surface_slots = 1024;
        c.surface_admission_wait = std::chrono::seconds(1);
        // A game can retain distinct encoded loop tracks even while fading
        // their volumes to zero. These are part of the same live audio budget.
        c.audio_pcm_mib = 128;
        c.audio_prepare_mib = 256;
        c.font_limits.max_total_font_bytes = 128 * 1024 * 1024;
        c.missing_glyph = FreeTypeMissingGlyphPolicy::FaceNotdef;
        c.missing_include_policy = MissingIncludePolicy::observe;
        c.command_error_policy = CommandErrorPolicy::log_and_return;
#ifdef _WIN32
        c.window_notifications = WindowNotificationProfile::windows_x64_rev3139;
#endif
    }
    if (std::uint64_t(c.width) * c.height > max_pixels) throw std::length_error("stage pixel budget exceeded");
    if (serica_compiled && c.emote_gpu && c.renderer != "gles") throw std::invalid_argument("--emote-gpu requires --renderer gles");
    if (c.raster_cache_mib && !c.raster_cache) throw std::invalid_argument("--raster-cache-mib requires --raster-cache");
    if ((!c.root.empty() || !c.packs.empty() || !c.media_root.empty() || !c.emote_dir.empty()) != !c.entry.empty())
        throw std::invalid_argument("explicit mounts and relative IET entry must be supplied together");
    if (c.pluto_write_format_selected && !c.lua_pluto)
        throw std::invalid_argument("Pluto write format requires explicit --lua-pluto");
    if (c.font_budget_selected && !c.resource_fonts)
        throw std::invalid_argument("font budgets require explicit --resource-fonts");
    if (!c.platform_font_path.empty()) {
        if (!c.resource_fonts) throw std::invalid_argument("--platform-font requires explicit --resource-fonts");
        std::ifstream input(std::filesystem::u8path(c.platform_font_path), std::ios::binary | std::ios::ate);
        if (!input) throw std::invalid_argument("platform font file could not be opened");
        const auto size = input.tellg();
        if (size <= 0 || static_cast<std::uint64_t>(size) > c.font_limits.max_font_bytes)
            throw std::invalid_argument("platform font file is empty or exceeds its byte limit");
        std::string bytes(static_cast<std::size_t>(size), '\0');
        input.seekg(0);
        if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())))
            throw std::invalid_argument("platform font file could not be read");
        SHA1 hash;
        for (std::size_t offset = 0; offset < bytes.size();) {
            const auto count = std::min<std::size_t>(4096, bytes.size() - offset);
            hash.update(bytes.substr(offset, count)); offset += count;
        }
        c.platform_font_sha1 = hash.final();
        c.platform_font = std::make_shared<const std::string>(std::move(bytes));
    }
    if (!c.io_write_root.empty() && !c.existing_store_root.empty())
        throw std::invalid_argument("--store-existing and --lua-io-write-root are mutually exclusive");
    if (c.save_data_path && c.game_directory.empty() && c.io_write_root.empty() && c.existing_store_root.empty())
        throw std::invalid_argument("--save-data-path requires an owned writable store");
    if (c.story_slots) {
        if (c.game_directory.empty() && c.io_write_root.empty() && c.existing_store_root.empty())
            throw std::invalid_argument("--story-slots requires an owned Lua IO store");
        if (c.lua_pluto && !c.pluto_write_format_selected)
            c.pluto_write_format = LuaPlutoWriteFormat::native_data_le64;
    }
    if (c.window && (c.stream_output || c.async_audio))
        throw std::invalid_argument("--window is mutually exclusive with --stream-output and --async-audio");
#ifndef _WIN32
    if (c.window) throw std::invalid_argument("--window is supported only on Windows");
#endif
    return c;
}
// A game directory supplies one PFS family. Numbered siblings override the
// base in descending order. An unrelated patch archive is a separate family.
std::shared_ptr<const Resources> prepare_game_directory(Config& config) {
    namespace fs = std::filesystem;
    const auto selected = fs::u8path(config.game_directory);
    if (!fs::is_directory(fs::symlink_status(selected)))
        throw std::invalid_argument("--game-dir requires a regular game directory");
    const auto directory = fs::canonical(selected);
    config.game_directory = directory.u8string();

    std::map<std::string, fs::path> files;
    std::vector<std::string> families;
    for (const auto& file : fs::directory_iterator(directory)) {
        const auto name = file.path().filename().u8string();
        auto key = name;
        for (auto& byte : key) if (byte >= 'A' && byte <= 'Z') byte += 'a' - 'A';
        const auto pfs = key.rfind(".pfs");
        if (pfs == key.npos || (pfs + 4 != key.size() && key[pfs + 4] != '.')) continue;
        if (!files.emplace(key, file.path()).second)
            throw std::invalid_argument("ambiguous PFS name in game directory");
        if (key.size() == pfs + 4) families.push_back(key);
    }
    std::string base;
    if (files.count("root.pfs")) base = "root.pfs";
    else if (families.size() == 1) base = families.front();
    else throw std::invalid_argument("game directory requires root.pfs or one unambiguous PFS family");

    const auto prefix = base + '.';
    std::map<unsigned, fs::path, std::greater<unsigned>> volumes;
    for (auto entry = files.lower_bound(prefix); entry != files.end() && entry->first.compare(0, prefix.size(), prefix) == 0; ++entry) {
        const auto number = std::string_view(entry->first).substr(prefix.size());
        if (number.empty() || number.size() > 3 || number.find_first_not_of("0123456789") != number.npos) continue;
        const auto ordinal = static_cast<unsigned>(std::stoi(std::string(number)));
        if (!volumes.emplace(ordinal, entry->second).second)
            throw std::invalid_argument("ambiguous PFS volume number in game directory");
    }
    if (volumes.size() >= 32) throw std::length_error("too many PFS volumes in game directory");
    for (const auto& volume : volumes) config.packs.push_back(volume.second.u8string());
    config.packs.push_back(files.at(base).u8string());

    std::map<std::string, std::string> loose_startup;
    for (const auto* name : {"system.ini", "tag.ini", "macro.iet"}) {
        const auto path = directory / name;
        const auto status = fs::symlink_status(path);
        if (!fs::exists(status)) continue;
        if (!fs::is_regular_file(status) || fs::file_size(path) > maximum_script_bytes)
            throw std::invalid_argument(std::string("loose startup resource must be a regular bounded file: ") + name);
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        if (size < 0 || static_cast<std::uint64_t>(size) > maximum_script_bytes)
            throw std::runtime_error(std::string("cannot size loose startup resource: ") + name);
        std::string data(static_cast<std::size_t>(size), '\0');
        input.seekg(0);
        if (!input.read(data.data(), static_cast<std::streamsize>(data.size())))
            throw std::runtime_error(std::string("cannot read loose startup resource: ") + name);
        loose_startup.emplace(name, std::move(data));
    }
    std::vector<std::shared_ptr<const Resources>> mounts;
    if (!loose_startup.empty()) mounts.push_back(std::make_shared<MemoryResources>(std::move(loose_startup)));
    DirectoryResourceLimits loose_limits;
    loose_limits.max_read_bytes = 64 * 1024 * 1024;
    if (fs::is_directory(directory / "system"))
        mounts.push_back(std::make_shared<ReadOnlyDirectoryResources>(directory / "system", "system", loose_limits));
    if (fs::is_directory(directory / "movie"))
        mounts.push_back(std::make_shared<ReadOnlyDirectoryResources>(directory / "movie", "movie", loose_limits));
    FilePackLimits pack_limits;
    pack_limits.max_read_bytes = 64 * 1024 * 1024;
    const auto models = directory / "image" / "fg";
    if (fs::is_directory(models)) {
        const bool has_models = std::any_of(fs::directory_iterator(models), fs::directory_iterator(),
            [](const auto& file) { return file.path().extension() == ".psb" && file.is_regular_file(); });
        if (has_models) {
            config.emote_dir = models.u8string();
            config.emote_prefix = "image/fg";
            config.psb_emote = true;
            config.emote_gpu = config.renderer == "gles";
            mounts.push_back(std::make_shared<ReadOnlyDirectoryResources>(models, config.emote_prefix, loose_limits));
        }
    }
    for (const auto& pack : config.packs) mounts.push_back(open_pack(fs::u8path(pack), pack_limits));
    auto resources = std::make_shared<ResourceChain>(std::move(mounts));
    SystemConfigurationOptions startup;
    startup.profile = SystemConfigurationProfile::embedding_section;
    startup.source_encoding = SystemIniSourceEncoding::utf8;
    startup.section = "WINDOWS";
    auto ini_result = read_system_configuration(*resources, startup);
    if (!ini_result.document.sections().count(startup.section)) {
        startup.section = "ANDROID";
        if (!ini_result.document.sections().count(startup.section))
            throw std::invalid_argument("game system.ini requires a WINDOWS or ANDROID section");
        ini_result.configuration = read_system_ini_section(ini_result.document, startup.section);
    }
    const auto& game = ini_result.configuration;
    if (game.width < 1 || game.height < 1 || game.width > 1920 || game.height > 1080)
        throw std::invalid_argument("game system.ini dimensions are outside the host viewport");
    config.width = static_cast<unsigned>(game.width);
    config.height = static_cast<unsigned>(game.height);
    config.entry = resource_key(game.boot);
    config.ini_section = startup.section;
    config.game_startup = std::move(startup);
    // Native packages can retain byte-valued ASB identifiers independent of
    // the configured IET charset. All display text still uses its own codec.
    config.asb_identifier_policy = IdentifierPolicy::bounded_bytes;
    return resources;
}
std::string demo(unsigned width, unsigned height) {
    std::ostringstream s;
    s << "; Original debug scene. No font, game assets or official execution.\n"
      << "[keyconfig role=0 keys=13,32,138]\n"
      << "[lyc id=1 width=" << width << " height=" << height << " color=181d23]\n"
      << "[lyprop id=1 left=0 top=0]\n"
      << "[lyc id=2 width=" << std::max(1u, width/3) << " height=" << std::max(1u, height/3) << " color=36b8a1]\n"
      << "[lyprop id=2 left=" << width/8 << " top=" << height/3 << "]\n"
      << "[lyc id=3 width=" << std::max(1u, width/10) << " height=" << std::max(1u, height/2) << " color=e5c948]\n"
      << "[lyprop id=3 left=" << width*3/4 << " top=" << height/4 << "]\n"
      << "[wait time=3600000 input=1]\n"
      << "[lyprop id=2 left=" << width/3 << " colormultiply=ff8080]\n"
      << "[wait time=800 input=0]\n"
      << "[lyprop id=3 alpha=100]\n"
      << "[wait time=3600000 input=1]\n"
      << "[lyprop id=2 left=" << width/8 << " colormultiply=ffffff]\n"
      << "[lyprop id=3 alpha=255]\n[jump label=again]\n";
    auto source = s.str();
    const auto wait = source.find("[wait time=3600000");
    source.insert(wait, "*again\n");
    return source;
}
struct Error {
    std::string code, stage, source, message;
    std::size_t index = 0;
    std::uint32_t clock = 0;
    std::optional<CommandObservation> command;
    ScriptDiagnosticOrigin origin = ScriptDiagnosticOrigin::unknown;
};
void command_json(std::ostream& out, const std::optional<CommandObservation>& request) {
    if (!request) { out << "null"; return; }
    out << "{\"sequence\":" << request->sequence << ",\"name\":" << json_string(request->tag.name)
        << ",\"source\":" << json_string(request->tag.source) << ",\"line\":" << request->tag.line
        << ",\"parameter_count\":" << request->parameter_count
        << ",\"truncated\":" << (request->truncated ? "true" : "false") << ",\"parameters\":{";
    bool comma = false;
    for (const auto& field : request->tag.parameters) {
        if (comma) out << ',';
        out << json_string(field.first) << ':' << json_string(field.second);
        comma = true;
    }
    out << "}}";
}
void error_json(std::ostream& out, const std::optional<Error>& error) {
    if (!error) { out << "null"; return; }
    out << "{\"code\":" << json_string(error->code) << ",\"stage\":" << json_string(error->stage)
        << ",\"source\":" << json_string(error->source) << ",\"index\":" << error->index
        << ",\"clock_ms\":" << error->clock << ",\"message\":" << json_string(error->message)
        << ",\"origin\":" << json_string(diagnostic_origin(error->origin)) << ",\"request\":";
    command_json(out, error->command); out << '}';
}
void surface_stats_json(std::ostream& out, const SurfaceStats& stats) {
    out << "{\"active_resources\":" << stats.active_resources
        << ",\"idle_resources\":" << stats.idle_resources
        << ",\"active_leases\":" << stats.active_leases
        << ",\"retained_resources\":" << stats.retained_resources
        << ",\"retained_pixel_bytes\":" << stats.retained_pixel_bytes
        << ",\"cached_pixel_bytes\":" << stats.cached_pixel_bytes
        << ",\"idle_pixel_bytes\":" << stats.idle_pixel_bytes
        << ",\"pending_jobs\":" << stats.pending_jobs
        << ",\"queued_jobs\":" << stats.queued_jobs
        << ",\"decoding_jobs\":" << stats.decoding_jobs
        << ",\"completed_jobs\":" << stats.completed_jobs
        << ",\"cancelled_jobs\":" << stats.cancelled_jobs
        << ",\"encoded_bytes\":" << stats.encoded_bytes
        << ",\"reserved_pixel_bytes\":" << stats.reserved_pixel_bytes
        << ",\"failures\":" << stats.failures
        << ",\"dropped_failures\":" << stats.dropped_failures
        << ",\"stopped\":" << (stats.stopped ? "true" : "false")
        << ",\"completed_ready_jobs\":" << stats.completed_ready_jobs
        << ",\"completed_retry_jobs\":" << stats.completed_retry_jobs
        << ",\"completed_error_jobs\":" << stats.completed_error_jobs << '}';
}
const char* surface_admission(SurfaceEncodedAdmission phase) noexcept {
    switch (phase) {
    case SurfaceEncodedAdmission::async_queue: return "async_queue";
    case SurfaceEncodedAdmission::candidate_retry: return "candidate_retry";
    case SurfaceEncodedAdmission::synchronous_decode: return "synchronous_decode";
    }
    return "unknown";
}
const char* surface_rejection(SurfaceEncodedRejectionReason reason) noexcept {
    switch (reason) {
    case SurfaceEncodedRejectionReason::would_block: return "would_block";
    case SurfaceEncodedRejectionReason::oversized_candidate: return "oversized_candidate";
    case SurfaceEncodedRejectionReason::timeout: return "timeout";
    }
    return "unknown";
}
void surface_diagnostics_json(std::ostream& out, const SurfaceDiagnostics& diagnostics) {
    const auto& limits = diagnostics.limits;
    out << "{\"limits\":{\"max_resources\":" << limits.max_resources
        << ",\"max_pending_jobs\":" << limits.max_pending_jobs
        << ",\"max_encoded_bytes\":" << limits.max_encoded_bytes
        << ",\"max_pixel_bytes\":" << limits.max_pixel_bytes
        << ",\"max_idle_pixel_bytes\":" << limits.max_idle_pixel_bytes
        << ",\"max_failures\":" << limits.max_failures
        << ",\"max_request_encoded_bytes\":" << limits.max_request_encoded_bytes
        << ",\"encoded_admission_wait_ms\":" << limits.encoded_admission_wait.count()
        << ",\"image\":{\"max_file_bytes\":" << limits.image.max_file_bytes
        << ",\"max_dimension\":" << limits.image.max_dimension
        << ",\"max_rgba_bytes\":" << limits.image.max_rgba_bytes
        << ",\"max_chunks\":" << limits.image.max_chunks
        << ",\"max_icc_bytes\":" << limits.image.max_icc_bytes << "}},\"stats\":";
    surface_stats_json(out, diagnostics.stats);
    out << ",\"dropped_diagnostics\":" << diagnostics.dropped_diagnostics
        << ",\"encoded_admission_waits\":" << diagnostics.encoded_admission_waits
        << ",\"encoded_admission_wait_milliseconds\":" << diagnostics.encoded_admission_wait_milliseconds
        << ",\"last_encoded_rejection\":";
    if (diagnostics.last_encoded_rejection) {
        const auto& rejection = *diagnostics.last_encoded_rejection;
        out << "{\"key\":" << json_string(rejection.key)
            << ",\"key_truncated\":" << (rejection.key_truncated ? "true" : "false")
            << ",\"generation\":" << rejection.generation
            << ",\"admission\":" << json_string(surface_admission(rejection.admission))
            << ",\"reason\":" << json_string(surface_rejection(rejection.reason))
            << ",\"candidate_size\":" << rejection.candidate_size
            << ",\"candidate_capacity\":" << rejection.candidate_capacity
            << ",\"used_encoded_bytes\":" << rejection.used_encoded_bytes
            << ",\"max_encoded_bytes\":" << rejection.max_encoded_bytes
            << ",\"waited_ms\":" << rejection.waited_ms << ",\"state\":";
        surface_stats_json(out, rejection.state);
        out << '}';
    } else out << "null";
    out << '}';
}
struct TouchEvent { std::string kind; Point point; };
struct WindowNotificationObservation {
    WindowAction action;
    WindowNotificationResult result;
    std::uint32_t clock_ms;
    std::int32_t status_before, status_after;
};
const char* window_result(WindowNotificationResult result) noexcept {
    switch (result) {
    case WindowNotificationResult::consumed: return "consumed";
    case WindowNotificationResult::pass_through: return "pass_through";
    case WindowNotificationResult::unsupported: return "unsupported";
    }
    return "unknown";
}
// Host policy for story slots: the collection is identified by ordered mount
// kinds, basenames and pack byte sizes, and the parser by its selected
// options. These are not content hashes or official save identities.
SlotDigest host_digest(std::string_view domain, const std::vector<std::string>& parts) {
    SHA1 hash;
    hash.update(std::string(domain));
    for (const auto& part : parts) { hash.update(std::to_string(part.size()) + ":"); hash.update(part); }
    const auto hex = hash.final();
    if (hex.size() != 40) throw std::logic_error("unexpected host SHA-1 output");
    SlotDigest result{};
    for (std::size_t i = 0; i < result.size(); ++i)
        result[i] = static_cast<unsigned char>(std::stoul(hex.substr(2 * i, 2), nullptr, 16));
    return result;
}
SlotCompatibility host_slot_compatibility(const Config& config) {
    std::vector<std::string> mounts;
    if (!config.game_directory.empty()) mounts.push_back("game:" + config.game_directory);
    if (!config.root.empty()) mounts.push_back("root:" + std::filesystem::u8path(config.root).filename().u8string());
    for (const auto& pack : config.packs) {
        const auto path = std::filesystem::u8path(pack);
        mounts.push_back("pack:" + path.filename().u8string() + ":" + std::to_string(std::filesystem::file_size(path)));
    }
    if (!config.media_root.empty())
        mounts.push_back("media:" + std::filesystem::u8path(config.media_root).filename().u8string());
    if (!config.emote_dir.empty())
        mounts.push_back("emote:" + config.emote_prefix + ":" + std::filesystem::u8path(config.emote_dir).filename().u8string());
    SlotCompatibility value;
    value.resource_collection_sha1 = host_digest("selenis-debug-host/resources/v1", mounts);
    value.parser_id = value.parser_version = value.encoding_id = value.encoding_version = 1;
    value.parser_configuration_sha1 = host_digest("selenis-debug-host/parser/v1", {
        config.asb_identifier_policy == IdentifierPolicy::bounded_bytes ? "bounded-bytes" : "strict-utf8",
        config.entry, "", "",
        config.missing_include_policy == MissingIncludePolicy::observe ? "observe" : "halt"});
    return value;
}
bool within(const std::filesystem::path& child, const std::filesystem::path& parent) {
    auto candidate = child;
    for (;;) {
        if (std::filesystem::exists(candidate) && std::filesystem::equivalent(candidate, parent)) return true;
        const auto next = candidate.parent_path();
        if (next.empty() || next == candidate) return false;
        candidate = next;
    }
}
std::shared_ptr<IsolatedFileStore> isolated_store(const Config& config) {
    if (config.io_write_root.empty() && config.existing_store_root.empty()) return {};
    const bool existing = !config.existing_store_root.empty();
    const auto requested = std::filesystem::absolute(std::filesystem::u8path(
        existing ? config.existing_store_root : config.io_write_root)).lexically_normal();
    const auto root = std::filesystem::canonical(requested.parent_path()) / requested.filename();
    if (!config.game_directory.empty() && within(root, std::filesystem::u8path(config.game_directory)))
        throw std::invalid_argument("isolated write root must be outside the original game directory");
    if (!config.root.empty() && within(root, std::filesystem::canonical(std::filesystem::u8path(config.root))))
        throw std::invalid_argument("isolated write root must be outside readonly resource roots");
    if (!config.media_root.empty() && within(root, std::filesystem::canonical(std::filesystem::u8path(config.media_root))))
        throw std::invalid_argument("isolated write root must be outside readonly media roots");
    for (const auto& pack : config.packs)
        if (within(root, std::filesystem::canonical(std::filesystem::u8path(pack)).parent_path()))
            throw std::invalid_argument("isolated write root must be outside readonly pack directories");
    return existing ? IsolatedFileStore::reopen_existing(requested)
                    : IsolatedFileStore::create_directory(requested);
}
#ifdef _WIN32
void select_game_store(Config& config) {
    if (config.game_directory.empty() || !config.io_write_root.empty() || !config.existing_store_root.empty()) return;
    namespace fs = std::filesystem;
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (!length) throw std::runtime_error("LOCALAPPDATA is required for the default game store");
    std::wstring path(length, L'\0');
    const auto copied = GetEnvironmentVariableW(L"LOCALAPPDATA", path.data(), length);
    if (!copied || copied >= length) throw std::runtime_error("cannot read LOCALAPPDATA");
    path.resize(copied);
    SHA1 hash;
    hash.update(config.game_directory);
    const fs::path local_app_data(path);
    if (!local_app_data.is_absolute()) throw std::invalid_argument("LOCALAPPDATA must be an absolute path");
    const auto parent = local_app_data.lexically_normal() / "Selenis" / "games";
    if (within(parent, fs::u8path(config.game_directory)))
        throw std::invalid_argument("default game store must be outside the original game directory");
    fs::create_directories(parent);
    const auto store = parent / hash.final();
    if (fs::exists(fs::symlink_status(store))) config.existing_store_root = store.u8string();
    else config.io_write_root = store.u8string();
}
#endif
// Opt-in local presentation transport. Metadata, lossless RGBA and PCM have
// separate bounded lengths; the ordinary JSON-line protocol stays unchanged.
void write_packet(std::ostream& out, bool stream, const std::string& metadata,
                  const std::vector<unsigned char>& pixels = {},
                  const std::vector<unsigned char>& audio = {}) {
    if (!stream) { out << metadata << '\n' << std::flush; return; }
    if (metadata.size()>4*1024*1024 || pixels.size()>max_pixels*4 || audio.size()>48000*4)
        throw std::length_error("stream packet exceeds its presentation bounds");
    out.write("SELDBG1\0",8);
    for (const auto length : {metadata.size(),pixels.size(),audio.size()})
        for (unsigned byte=0;byte<4;++byte) out.put(char((length>>(byte*8))&255));
    out.write(metadata.data(),std::streamsize(metadata.size()));
    if (!pixels.empty()) out.write(reinterpret_cast<const char*>(pixels.data()),std::streamsize(pixels.size()));
    if (!audio.empty()) out.write(reinterpret_cast<const char*>(audio.data()),std::streamsize(audio.size()));
    out.flush();
}
class DebugHost {
public:
    using ObserverClock = std::chrono::steady_clock;
    static std::uint64_t elapsed_us(ObserverClock::time_point start) {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(ObserverClock::now() - start).count());
    }
    class ScopedObserverTiming {
    public:
        explicit ScopedObserverTiming(std::uint64_t& destination) noexcept
            : destination_(destination), started_(ObserverClock::now()) {}
        ~ScopedObserverTiming() noexcept { destination_ = elapsed_us(started_); }
        ScopedObserverTiming(const ScopedObserverTiming&) = delete;
        ScopedObserverTiming& operator=(const ScopedObserverTiming&) = delete;
    private:
        std::uint64_t& destination_;
        ObserverClock::time_point started_;
    };
    explicit DebugHost(Config config, HostAudioSink* audio = nullptr,
                       std::shared_ptr<const Resources> game_resources = {})
        : config_(std::move(config)), audio_(audio), resources_(std::move(game_resources)) {
        if (config_.renderer == "gles") {
#ifdef SELENIS_DEBUG_GLES
#ifdef _WIN32
            const auto missing_user_sampler = config_.game_directory.empty()
                ? GlesRenderer::MissingUserSampler::reject : GlesRenderer::MissingUserSampler::transparent_black;
            gles_ = std::make_shared<GlesRenderer>(missing_user_sampler);
#else
            gles_ = std::make_shared<GlesRenderer>();
#endif
            gles_->set_persistent_thread_context(true);
#ifdef _WIN32
            if (config_.window) {
                const auto& identity = gles_->identity();
                std::cerr << "window_renderer " << identity.gl_vendor << " | "
                          << identity.gl_renderer << " | " << identity.gl_version
                          << " | EGL client " << identity.context_client_version << '\n';
            }
#endif
#else
            throw std::invalid_argument("GLES debug renderer was not built");
#endif
        }
        if (!resources_) {
            std::vector<std::shared_ptr<const Resources>> mounts;
            if (!config_.root.empty()) mounts.push_back(snapshot_directory(std::filesystem::u8path(config_.root)));
            FilePackLimits pack_limits;
            pack_limits.max_read_bytes = 64 * 1024 * 1024;
            for (const auto& path : config_.packs) mounts.push_back(open_pack(std::filesystem::u8path(path), pack_limits));
            if (!config_.media_root.empty()) mounts.push_back(std::make_shared<ReadOnlyDirectoryResources>(
                std::filesystem::u8path(config_.media_root), "movie"));
            if (!config_.emote_dir.empty()) mounts.push_back(std::make_shared<ReadOnlyDirectoryResources>(
                std::filesystem::u8path(config_.emote_dir), config_.emote_prefix));
            if (mounts.empty()) {
                config_.entry = "debug-demo.iet";
                resources_ = std::make_shared<MemoryResources>(std::map<std::string,std::string>{{config_.entry, demo(config_.width, config_.height)}});
            } else resources_ = std::make_shared<ResourceChain>(std::move(mounts));
        }
        if (!config_.existing_store_root.empty() || !config_.io_write_root.empty()) {
            const auto& root = config_.existing_store_root.empty() ? config_.io_write_root : config_.existing_store_root;
            const auto base = std::filesystem::absolute(std::filesystem::u8path(root));
            selected_save_path_ = config_.save_data_path ? SaveDataPath::from_host(base,*config_.save_data_path)
                                                        : SaveDataPath::select(base,"save");
        } else if (config_.save_data_path) {
            throw std::invalid_argument("--save-data-path requires an owned writable store");
        }
        io_store_ = config_.save_data_path
            ? IsolatedFileStore::open_native_saves(selected_save_path_->store_root(),selected_save_path_->directory())
            : isolated_store(config_);
        reset();
    }
    ~DebugHost() { if (audio_) audio_->detach(); }
    void reset() {
        if (audio_) audio_->detach();
        runtime_.reset(); host_ = std::make_shared<HeadlessHost>();
        clock_ = frames_ = 0; text_prepared_frame_ = UINT32_MAX; input_ = {}; touches_.clear(); touch_down_ = false;
        saves_.clear(); save_intents_total_ = save_intents_discarded_ = 0;
        seen_diagnostics_ = 0; seen_dropped_ = 0;
        surface_failures_.clear(); dropped_surface_failures_ = 0;
        frame_work_us_ = text_work_us_ = render_work_us_ = step_us_ = render_backend_us_ = 0;
        stream_pixels_.clear(); stream_audio_.clear(); stream_pixels_ready_=false;
        first_error_.reset(); last_error_.reset(); first_diagnostic_.reset(); first_execution_error_.reset();
        halt_reason_ = ObserverHaltReason::none; observed_missing_includes_ = 0;
        last_window_notification_.reset(); window_notification_count_ = 0;
        halted_ = ready_ = false;
        document_ = {}; last_frame_ = {}; frame_result_available_ = false;
        dialog_request_.reset();
        RuntimeOptions options;
        options.stage_side_cut_supported = config_.window;
        if (config_.window) {
            options.capture_displayed_frame = [this](RenderLimits limits) -> std::optional<StageFrameCapture> {
                return window_capture_ ? window_capture_(limits) : std::nullopt;
            };
        }
        options.command_error_policy = config_.command_error_policy;
#if defined(_WIN32) && defined(SELENIS_DEBUG_GLES)
        options.use_default_for_missing_layer_shader = !config_.game_directory.empty() && bool(gles_);
#endif
        options.log_sink = [](const LogEntry& entry) {
            std::cerr << "[runtime:" << entry.level << "] " << entry.message;
        };
        if (config_.audio_pcm_mib)
            options.audio_limits.maximum_pcm_bytes = std::size_t(*config_.audio_pcm_mib) * 1024 * 1024;
        if (config_.audio_prepare_mib)
            options.audio_limits.maximum_preparation_bytes = std::size_t(*config_.audio_prepare_mib) * 1024 * 1024;
        options.observe_commands = true;
        options.window_notification_profile = config_.window_notifications;
        options.surface_limits.encoded_admission_wait = config_.surface_admission_wait;
        if (!config_.game_directory.empty()) {
            // Long Vorbis intros use bounded playback windows and can exceed
            // the generic duration limit without growing decoded PCM storage.
            options.audio_limits.decode.maximum_frames = 32 * 1024 * 1024;
            // Packaged games can use a single CG larger than the generic image
            // default. Preload and layer creation must agree on the decoded size.
            constexpr std::size_t game_image_bytes = 128 * 1024 * 1024;
            options.surface_limits.image.max_rgba_bytes = game_image_bytes;
            options.layer_image_limits.image.max_rgba_bytes = game_image_bytes;
#if defined(_WIN64) && defined(SELENIS_DEBUG_GLES)
            // Allow the measured peak of live CGs and new intermediate targets
            // during desktop game transitions, including both snapshot owners.
            if (gles_) {
                options.layer_scene_limits.render.max_texture_bytes = 768 * 1024 * 1024;
                options.surface_limits.defer_packed_reads = true;
            }
#endif
        }
        if (config_.surface_pixel_mib) {
            options.surface_limits.max_pixel_bytes = std::size_t(*config_.surface_pixel_mib) * 1024 * 1024;
            options.surface_limits.max_idle_pixel_bytes = std::min(
                options.surface_limits.max_idle_pixel_bytes, options.surface_limits.max_pixel_bytes);
        }
        if (config_.surface_slots) {
            options.surface_limits.max_resources = *config_.surface_slots;
            options.surface_limits.max_pending_jobs = *config_.surface_slots;
        }
        options.asb_identifier_policy = config_.asb_identifier_policy;
        options.screen_dimensions = ScreenDimensions{std::int32_t(config_.width), std::int32_t(config_.height)};
        if (config_.game_startup) {
            options.system_configuration = config_.game_startup;
            options.startup_metadata = StartupMetadata{};
        }
        options.enable_readonly_lua_io = config_.readonly_io;
        options.lua_io_store = io_store_;
        if (io_store_) {
            VariablePersistenceOptions vp_opts{io_store_};
            options.variable_persistence = std::move(vp_opts);
            options.screenshot_output = ScreenshotOutput{io_store_, {}};
            if (config_.story_slots) {
                // Story slots share the owned namespace that s.savepath names.
                RuntimeSlotOptions slots;
                slots.compatibility = host_slot_compatibility(config_);
                slots.store = io_store_;
                slots.preparation_bytes = std::size_t(2048) * 1024 * 1024;
                slots.write_native_bows = true;
                options.story_slots = std::move(slots);
            }
        }
        options.enable_lua_system_services = config_.system_services;
        options.initialize_lua_platform_variables = config_.system_services;
        options.enable_lua_pluto = config_.lua_pluto;
        options.lua_pluto_write_format = config_.pluto_write_format;
        options.lua_system_services.wall_time = [] { return static_cast<std::int64_t>(std::time(nullptr)); };
        if (config_.system_services) {
            options.lua_system_services.monotonic_time = [] {
                return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            };
            options.lua_system_services.calendar_time = lua_system_calendar_time_utc;
            options.lua_system_services.platform_info = actual_platform_info;
            if (io_store_) {
                options.lua_system_services.remove = [store = io_store_](std::string_view key) {
                    return store->remove(key) ? LuaSystemFileResult{true, {}, 0}
                        : LuaSystemFileResult{false, "isolated file not found", ENOENT};
                };
                options.lua_system_services.rename = [store = io_store_](std::string_view from, std::string_view to) {
                    return store->rename(from, to) ? LuaSystemFileResult{true, {}, 0}
                        : LuaSystemFileResult{false, "isolated file not found", ENOENT};
                };
            }
        }
        options.enable_resource_fonts = config_.resource_fonts;
        options.platform_default_font = config_.platform_font;
        options.resource_missing_glyph_policy = config_.missing_glyph;
        options.resource_font_limits = config_.font_limits;
        options.enable_resource_video = config_.resource_video;
        options.enable_psb_emote = serica_compiled && config_.psb_emote;
        options.enable_scene_raster_cache = config_.raster_cache;
        if (config_.raster_cache_mib)
            options.scene_raster_cache_limits.max_pixel_bytes = std::size_t(*config_.raster_cache_mib)*1024*1024;
#ifdef SELENIS_DEBUG_GLES
        if (gles_) {
            if (!config_.window) {
                options.capture_displayed_frame = [renderer = gles_](RenderLimits limits) {
                    return renderer->capture_displayed(limits);
                };
            }
            if (serica_compiled && config_.emote_gpu) {
                if (!emote_renderer_) emote_renderer_ = gles_->psb_frame_renderer({},!config_.emote_gpu_es2);
                options.psb_frame_renderer = emote_renderer_;
            }
            options.layer_gpu_renderer = gles_;
            options.transition_frame_renderer = [renderer = gles_](const DrawList& draw, RenderLimits limits) {
                return renderer->render(draw, limits);
            };
            options.transition_surface_renderer = [renderer = gles_](const DrawList& draw, RenderLimits limits) {
                return renderer->render_transition_surface(draw, limits);
            };
            options.layer_shader_compiler = [renderer = gles_](const LayerShaderSource& source) {
                return renderer->compile_layer_shader(source);
            };
        }
#endif
        options.dialog_modal = [this](DialogModalRequest request) {
            if (dialog_request_ || request.title.size() + request.message.size() > 65536) return false;
            dialog_request_ = std::move(request);
            return true;
        };
        if (config_.profile) options.reference_command_profile = ReferenceCommandProfile::android_arm64_rev3294;
        if (!config_.platform.empty()) options.platform_string = [this] { return config_.platform; };
        if (config_.fullscreen) options.fullscreen = [this] { return *config_.fullscreen; };
        if (config_.empty_parameters) options.executable_parameters = [] { return ExecutableParameters{}; };
        options.story_save = [this](const SaveIntent& intent) {
            saves_.push_back(intent); // Capture only: no serialization or writes.
            if (save_intents_total_ != std::numeric_limits<std::uint64_t>::max()) ++save_intents_total_;
            // Copy the newest owning diagnostic before discarding the oldest.
            // History capacity must never reject an actual save request.
            if (saves_.size() > max_saves) {
                saves_.pop_front();
                if (save_intents_discarded_ != std::numeric_limits<std::uint64_t>::max()) ++save_intents_discarded_;
            }
        };
        if (selected_save_path_) options.set_save_data_path(*selected_save_path_, config_.save_data_path.has_value());
        runtime_ = std::make_unique<Runtime>(host_, resources_, std::move(options));
        // Read the linked Runtime's actual identity before any game filters are
        // installed. This fixed bootstrap is never reachable as a wire command.
        runtime_->register_command("__selenis_debug_identity", [this](const ScriptTag& tag) {
            core_version_ = tag.parameters.at("version");
        });
        runtime_->run("engine:tag{'__selenis_debug_identity',version=selenis.info().version}", "debug-host-identity");
        runtime_->register_command("__selenis_debug_identity", {});
        try {
            if (!config_.game_startup) {
                document_ = runtime_->read_iet_resource(config_.entry);
                runtime_->load_iet_program(config_.entry, config_.entry);
                runtime_->start_boot_script(config_.entry);
            }
            ready_ = true;
            collect_diagnostics("load");
        } catch (const std::exception& e) { fail("load", e.what()); }
    }
    void tick(unsigned ms, unsigned budget) {
        if (!ready_ || halted_) throw std::logic_error("session requires reset or error acknowledgement");
        if (clock_ > UINT32_MAX - ms) throw std::length_error("debug clock wrap is unsupported");
        clock_ += ms; ++frames_; input_.frame_number = frames_;
        frame_result_available_ = false;
        host_->set_milliseconds(clock_); host_->set_input(input_);
        try {
            for (const auto& event : touches_) {
                if (event.kind == "down") runtime_->touches_began(1, event.point, clock_);
                else if (event.kind == "move") runtime_->touches_moved(1, event.point, clock_);
                else if (event.kind == "up") runtime_->touches_ended(1, event.point, clock_);
                if (event.kind == "position") {
                    runtime_->report_mouse_position({static_cast<std::int32_t>(event.point.x),
                                                     static_cast<std::int32_t>(event.point.y)});
                }
            }
            touches_.clear();
            runtime_->advance_input_frame(clock_);
            runtime_->pump_surface_results();
            const auto frame_start = ObserverClock::now();
            {
                const ScopedObserverTiming step_timing(step_us_);
                last_frame_ = runtime_->step_script_frame(clock_, budget,
                    (config_.stream_output || config_.window) ? 0 : std::size_t(ms) * 48);
                if (const auto runtime_clock = runtime_->script_clock();
                    runtime_clock && *runtime_clock != clock_) {
                    clock_ = *runtime_clock;
                    host_->set_milliseconds(clock_);
                }
            }
            if (config_.stream_output && (!audio_ || !audio_->attached())) {
                // The same serial Runtime owns actual output consumption.
                // Completion is delivered by its next common frame. This
                // does not claim an independent producer during long tags.
                stream_audio_.clear();
                auto remaining=std::size_t(ms)*48;
                stream_audio_.reserve(remaining*4);
                while (remaining) {
                    const auto count=std::min(remaining,std::size_t(4096));
                    const auto pcm=runtime_->audio_mix(count);
                    for (const auto sample:pcm.stereo) {
                        const auto bits=static_cast<std::uint16_t>(sample);
                        stream_audio_.push_back(static_cast<unsigned char>(bits&255));
                        stream_audio_.push_back(static_cast<unsigned char>(bits>>8));
                    }
                    remaining-=count;
                }
            }
            if (audio_) {
                stream_audio_.clear(); // Warmup is consumed silently before attachment.
                if (audio_->needs_output()) {
                    runtime_->close_audio_output();
                    audio_->install(std::make_shared<MediaAudioOutput>(runtime_->open_media_audio_output()));
                }
                if (audio_->attached()) runtime_->prepare_media_audio();
                if (runtime_->pending_dialog() || static_cast<int>(runtime_->script_status()) == 15) audio_->pause();
            }
            frame_work_us_ = elapsed_us(frame_start);
            frame_result_available_ = true;
            // Layout/face ownership is part of a frame even when pixels
            // are not transmitted. A later snapshot never advances time.
            const auto text_start = ObserverClock::now();
            if (!runtime_->scene_transition_active() && !runtime_->pending_dialog()) {
                runtime_->prepare_text();
                text_prepared_frame_ = frames_;
            }
            text_work_us_ = elapsed_us(text_start);
            collect_diagnostics("frame");
        } catch (const std::exception& e) {
            stream_audio_.clear();
            if (!recover_load_frame(e.what())) {
                collect_diagnostics("frame");
                fail("frame", e.what());
            }
        }
        if (runtime_->pending_dialog()) {
            input_.keys.clear(); touches_.clear(); touch_down_ = false;
            host_->set_input(input_);
        }
        // Edges persist until exactly one frame consumes them, even down/up
        // received while paused. Held states survive subsequent frames.
        for (auto& key : input_.keys) {
            key.second.push = key.second.down_edge = key.second.up_edge = key.second.decide = false;
        }
    }
    void input_key(unsigned number, bool down) {
        if (runtime_->pending_dialog()) return;
        key(number, down); host_->set_input(input_);
    }
#ifdef _WIN32
    void input_window_key(unsigned number, bool down) {
        if (number == window_input::physical_control_key) {
            if (down) {
                // Keep the same binding through release even if a load restores the key table.
                const auto bindings = runtime_->configured_keys(14);
                window_control_code_ = bindings.count(window_input::touch_hold_key)
                    && !bindings.count(window_input::physical_control_key)
                    ? window_input::touch_hold_key : window_input::physical_control_key;
            }
            number = window_control_code_;
        }
        input_key(number, down);
    }
    void input_window_mouse(std::optional<Point> position, KeyState primary) {
        if (runtime_->pending_dialog()) return;
        if (position) {
            const RawLayerPoint raw{static_cast<std::int32_t>(position->x),
                                    static_cast<std::int32_t>(position->y)};
            runtime_->report_mouse_position(raw);
            input_.mouse = *position;
            input_.raw_mouse = raw;
        }
        input_.keys[window_input::primary_mouse_key] = primary;
    }
#endif
    void input_pointer(std::string_view action, Point point, unsigned button) {
        if (runtime_->pending_dialog()) return;
        const bool queues_touch = button == 0 && (action == "down" || touch_down_);
        const bool queues_position = action == "move" && !queues_touch;
        if ((queues_touch || queues_position) && touches_.size() >= 128)
            throw std::length_error("pointer event budget exceeded; cancel input");
        input_.mouse = point;
        input_.raw_mouse = {static_cast<std::int32_t>(point.x), static_cast<std::int32_t>(point.y)};
        if (action != "move") {
            // The typed left pointer reports its edge through touch ingress.
            key(button == 0 ? 138 : button == 1 ? 144 : 139, action == "down",button != 0);
        }
        if (queues_touch) {
            touches_.push_back({std::string(action), point});
            if (action != "move") touch_down_ = action == "down";
        } else if (queues_position) touches_.push_back({"position",point});
        host_->set_input(input_);
    }
    std::optional<PixelFrame> render_frame(std::size_t& draw_commands) {
        const ScopedObserverTiming frame_timing(render_work_us_);
        render_backend_us_ = 0; // This render attempt may fail before entering a backend.
        std::optional<PixelFrame> rendered;
        try {
            if (text_prepared_frame_ != frames_ && !runtime_->scene_transition_active() && !runtime_->pending_dialog()) {
                runtime_->prepare_text();
                text_prepared_frame_ = frames_;
            }
            const auto list = runtime_->draw_list(config_.width, config_.height, {0.04, 0.05, 0.06, 1});
            {
                const ScopedObserverTiming backend_timing(render_backend_us_);
#ifdef SELENIS_DEBUG_GLES
                if (gles_) rendered = config_.window ? gles_->render(list) : gles_->render_displayed(list);
                else
#endif
                    rendered = render_cpu(list);
            }
            draw_commands = list.commands.size();
            if (!config_.window) runtime_->acknowledge_load_frame();
        } catch (const std::exception& e) {
            if (!recover_load_frame(e.what())) fail("render", e.what());
        }
        return rendered;
    }
    bool render_and_present_window(void* native_window, const StageViewport& viewport) {
#ifdef SELENIS_DEBUG_GLES
        if (!gles_) return false;
        const ScopedObserverTiming frame_timing(render_work_us_);
        render_backend_us_ = 0;
        try {
            if (text_prepared_frame_ != frames_ && !runtime_->scene_transition_active() && !runtime_->pending_dialog()) {
                runtime_->prepare_text();
                text_prepared_frame_ = frames_;
            }
            const auto list = runtime_->draw_list(config_.width, config_.height, {0.04, 0.05, 0.06, 1});
            const ScopedObserverTiming backend_timing(render_backend_us_);
            const auto presented = gles_->present_window(list, native_window, viewport);
            if (presented) runtime_->acknowledge_load_frame();
            else recover_load_frame("GLES did not present the load frame");
            return presented;
        } catch (const std::exception& e) {
            if (!recover_load_frame(e.what())) fail("render", e.what());
            return false;
        }
#else
        (void)native_window; (void)viewport;
        return false;
#endif
    }
    std::optional<StageFrameCapture> capture_gpu_frame(RenderLimits limits) {
#ifdef SELENIS_DEBUG_GLES
        if (gles_) return gles_->capture_displayed(limits);
#else
        (void)limits;
#endif
        return {};
    }
    void set_window_capture(std::function<std::optional<StageFrameCapture>(RenderLimits)> source) {
        window_capture_ = std::move(source);
    }
    bool stage_side_cut() const {
        const auto setting = runtime_->peek_variable("ini.SideCut");
        return setting && script_value_text(*setting) == "1";
    }
    std::optional<DialogModalRequest> pending_dialog() const { return runtime_->pending_dialog(); }
    std::string first_error_message() const {
        return first_error_ ? first_error_->code + ": " + first_error_->message : std::string{};
    }
    void window_presented() { runtime_->acknowledge_load_frame(); }
    void window_failure(std::string message) {
        if (!recover_load_frame(message)) fail("window", std::move(message));
    }
    void window_dialog_result(DialogModalToken token, bool confirmed, std::string text = {}) {
        const auto pending = runtime_->pending_dialog();
        if (!pending || pending->token != token) return;
        const bool completed = (pending->varname || pending->textfield)
            ? runtime_->complete_dialog(token, DialogModalResult{confirmed, std::move(text)})
            : runtime_->complete_dialog(token);
        if (!completed) return;
        dialog_request_.reset();
        input_.keys.clear(); touches_.clear(); touch_down_ = false;
        host_->set_input(input_);
        if (audio_) {
            audio_->detach();
            runtime_->close_audio_output();
            audio_->install(std::make_shared<MediaAudioOutput>(runtime_->open_media_audio_output()));
            runtime_->prepare_media_audio();
        }
    }
    void command(const std::vector<std::string>& args) {
        if (args == std::vector<std::string>{"audio", "attach"}) {
            if (!audio_) throw std::logic_error("independent audio transport is disabled");
            if (!ready_ || halted_ || runtime_->pending_dialog()) throw std::logic_error("session cannot attach audio");
            if (!audio_->attached()) audio_->install(std::make_shared<MediaAudioOutput>(runtime_->open_media_audio_output()));
            runtime_->prepare_media_audio();
            return;
        }
        if (args == std::vector<std::string>{"audio", "detach"}) {
            if (!audio_) throw std::logic_error("independent audio transport is disabled");
            audio_->detach(); return;
        }
        if (args == std::vector<std::string>{"snapshot"}) return;
        // Diagnostic only: the response to this command also carries layer_dump.
        if (args == std::vector<std::string>{"layers"}) { dump_layers_ = true; return; }
        if (args == std::vector<std::string>{"logs"}) { dump_logs_ = true; return; }
        if (args == std::vector<std::string>{"reset"}) { reset(); return; }
        if (args == std::vector<std::string>{"cancel"}) {
            runtime_->cancel_touches(clock_);
            input_.keys.clear(); touches_.clear(); touch_down_ = false;
            host_->set_input(input_); return;
        }
        if (args == std::vector<std::string>{"ack"}) {
            if (!ready_) throw std::logic_error("load failed: reset after correcting resources");
            last_error_.reset(); halted_ = false; halt_reason_ = ObserverHaltReason::none; return;
        }
        if (args == std::vector<std::string>{"window", "close"}) {
            if (config_.window_notifications != WindowNotificationProfile::windows_x64_rev3139)
                throw std::logic_error("window notifications require explicit windows-x64-rev3139 profile");
            if (!ready_ || halted_)
                throw std::logic_error("window notification requires a ready nonhalted session");
            const auto before = runtime_->script_status();
            try {
                const auto result = runtime_->notify_window_action(WindowAction::close);
                last_window_notification_ = WindowNotificationObservation{
                    WindowAction::close, result, clock_, before, runtime_->script_status()};
                if (window_notification_count_ != std::numeric_limits<std::size_t>::max())
                    ++window_notification_count_;
                collect_diagnostics("window");
            } catch (const std::exception& error) {
                collect_diagnostics("window"); fail("window", error.what());
            }
            return;
        }
        if (args.size() == 2 && args[0] == "dialog") {
            const auto token = dialog_token(args[1]);
            if (!runtime_->complete_dialog(token)) throw std::invalid_argument("stale modal dialog token");
            dialog_request_.reset();
            input_.keys.clear(); touches_.clear(); touch_down_ = false;
            host_->set_input(input_);
            return;
        }
        if (args.size() == 4 && args[0] == "dialog_result") {
            const auto token = dialog_token(args[1]);
            const auto pending = runtime_->pending_dialog();
            // A delayed editor response must never bind to a replacement request.
            // Ignore it before decoding/validating bytes belonging to the old UI.
            if (!pending || pending->token != token) return;
            if (args[2] != "0" && args[2] != "1")
                throw std::invalid_argument("dialog confirmed requires 0 or 1");
            DialogModalResult result{args[2] == "1", dialog_text(args[3])};
            if (!runtime_->complete_dialog(token, std::move(result))) return;
            dialog_request_.reset();
            input_.keys.clear(); touches_.clear(); touch_down_ = false;
            host_->set_input(input_);
            return;
        }
        if (args.size() == 3 && (args[0] == "step" || args[0] == "tick")) {
            const auto ms = integer(args[1], 1, 1000), budget = integer(args[2], 1, 256);
            tick(ms,budget);
            return;
        }
        if (args.size() == 3 && args[0] == "key" && (args[2] == "down" || args[2] == "up")) {
            if (runtime_->pending_dialog()) return;
            input_key(integer(args[1], 0, 319), args[2] == "down"); return;
        }
        if (args.size() == 5 && args[0] == "pointer" && (args[1] == "move" || args[1] == "down" || args[1] == "up")) {
            if (runtime_->pending_dialog()) return;
            const Point point{coordinate(args[2], config_.width), coordinate(args[3], config_.height)};
            const auto button = integer(args[4], 0, 2);
            input_pointer(args[1],point,button); return;
        }
        if (args.size() == 2 && (args[0] == "save_story" || args[0] == "load_story")) {
            if (!ready_ || halted_ || runtime_->pending_dialog())
                throw std::logic_error("story slot commands require a ready nonhalted session outside a dialog");
            if (args[0] == "save_story") {
                const auto result = runtime_->save_story(args[1]);
                if (result.disposition != SlotPublishDisposition::committed)
                    throw std::runtime_error("story save was not committed: " + result.detail);
            } else {
                runtime_->load_story(args[1]);
                if (!runtime_->scene_transition_active() && !runtime_->pending_dialog()) {
                    runtime_->prepare_text();
                    text_prepared_frame_ = frames_;
                }
            }
            return;
        }
        throw std::invalid_argument("unknown typed command or invalid argument count");
    }
    std::string snapshot(bool ok, std::string_view protocol_error, bool pixels) {
        stream_pixels_ready_=false;
        collect_diagnostics("observe");
        std::optional<PixelFrame> rendered;
        std::size_t draw_commands = 0;
        if (pixels) rendered = render_frame(draw_commands);
        std::ostringstream out; out.imbue(std::locale::classic());
        out << "{\"protocol\":\"selenis.debug-host/v1\",\"sequence\":" << ++sequence_
            << ",\"ok\":" << (ok ? "true" : "false") << ",\"command_error\":";
        if (protocol_error.empty()) out << "null"; else out << json_string(protocol_error);
        const auto p = runtime_->script_position();
        const auto deadline = runtime_->script_deadline();
        const auto status = runtime_->script_status();
        const auto publication = runtime_->layer_publication_status();
        out << ",\"version\":" << json_string(core_version_) << ",\"host_compiled_version\":" << json_string(version)
            << ",\"entry\":" << json_string(config_.entry)
            << ",\"startup_ini_section\":" << json_string(config_.ini_section)
            << ",\"renderer\":" << json_string(config_.renderer)
            << ",\"raster_cache_mib\":" << config_.raster_cache_mib.value_or(32)
            << ",\"ready\":" << (ready_ ? "true" : "false") << ",\"halted\":" << (halted_ ? "true" : "false")
            << ",\"observer_halt_reason\":" << json_string(halt_reason(halt_reason_))
            << ",\"missing_include_policy\":" << json_string(config_.missing_include_policy == MissingIncludePolicy::observe ? "observe" : "halt")
            << ",\"observed_missing_includes\":" << observed_missing_includes_
            << ",\"observed_missing_include_paths\":[";
        std::size_t missing_paths = 0;
        if (config_.missing_include_policy == MissingIncludePolicy::observe) {
            for (const auto& diagnostic : runtime_->diagnostics()) {
                if (diagnostic.origin != ScriptDiagnosticOrigin::include_resource
                    || diagnostic.code != "resource_not_found") continue;
                if (missing_paths == 128) break;
                if (missing_paths++) out << ',';
                out << json_string(diagnostic.resource);
            }
        }
        out << "],\"command_error_policy\":" << json_string(config_.command_error_policy == CommandErrorPolicy::strict ? "strict" : "log-and-return")
            << ",\"runtime_warning_count\":" << runtime_->warnings().size() + runtime_->dropped_warnings()
            << ",\"dropped_runtime_warnings\":" << runtime_->dropped_warnings()
            << ",\"runtime_warnings\":[";
        bool warning_comma = false;
        for (const auto& warning : runtime_->warnings()) {
            if (warning_comma) out << ',';
            warning_comma = true;
            out << "{\"code\":" << json_string(warning.code) << ",\"source\":" << json_string(warning.resource)
                << ",\"message\":" << json_string(warning.message) << '}';
        }
        out << "],\"protected_native_persistence_files\":[";
        bool protected_file_comma = false;
        for (const auto& path : runtime_->protected_native_persistence_files()) {
            if (protected_file_comma) out << ',';
            protected_file_comma = true;
            out << json_string(path);
        }
        out << "],\"observed_missing_include_paths_truncated\":"
            << (observed_missing_includes_ > missing_paths ? "true" : "false")
            << ",\"clock_ms\":" << clock_ << ",\"frame_number\":" << frames_
            << ",\"observer_timing_us\":{\"frame_work\":" << frame_work_us_
            << ",\"text_work\":" << text_work_us_ << ",\"last_render\":" << render_work_us_
            << ",\"step_us\":" << step_us_ << ",\"render_frame_us\":" << render_work_us_
            << ",\"render_backend_us\":" << render_backend_us_ << '}'
            << ",\"caret\":{\"file\":" << json_string(p.file) << ",\"index\":" << p.index << ",\"line\":";
        if (p.file == config_.entry && p.index < document_.blocks.size()) out << document_.blocks[p.index].line;
        else out << "null";
        out << "},\"emote_gpu\":";
#if SELENIS_HAS_SERICA
        if (emote_renderer_) {
            const auto s=emote_renderer_->stats();
            out << "{\"backend\":" << json_string(s.backend)
                << ",\"frames\":" << s.frames << ",\"draws\":" << s.draws << ",\"triangles\":" << s.triangles
                << ",\"atlas_uploads\":" << s.atlas_uploads << ",\"atlas_upload_bytes\":" << s.atlas_upload_bytes
                << ",\"vertex_uploads\":" << s.vertex_uploads << ",\"vertex_upload_bytes\":" << s.vertex_upload_bytes
                << ",\"readback_bytes\":" << s.readback_bytes << ",\"framebuffer_reuses\":" << s.framebuffer_reuses
                << ",\"resident_bytes\":" << s.resident_bytes << ",\"last_draw_ms\":" << s.last_draw_ms
                << ",\"last_readback_ms\":" << s.last_readback_ms << '}';
        } else out << "null";
#else
        out << "null";
#endif
        out << ",\"gles\":";
#ifdef SELENIS_DEBUG_GLES
        if (gles_) {
            const auto s=gles_->stats();
            out << "{\"context_client_version\":" << gles_->identity().context_client_version
                << ",\"frames\":" << s.frames << ",\"image_uploads\":" << s.image_uploads
                << ",\"image_upload_bytes\":" << s.image_upload_bytes << ",\"image_cache_hits\":" << s.image_cache_hits
                << ",\"mask_uploads\":" << s.mask_uploads << ",\"mask_upload_bytes\":" << s.mask_upload_bytes
                << ",\"framebuffer_reuses\":" << s.framebuffer_reuses << ",\"resident_image_bytes\":" << s.resident_image_bytes
                << ",\"resident_texture_count\":" << s.resident_texture_count << ",\"last_prepare_ms\":" << s.last_prepare_ms
                << ",\"last_upload_ms\":" << s.last_upload_ms << ",\"last_draw_ms\":" << s.last_draw_ms
                << ",\"last_readback_ms\":" << s.last_readback_ms << ",\"last_flip_ms\":" << s.last_flip_ms << '}';
        } else
#endif
            out << "null";
        out << ",\"status\":" << status << ",\"wait\":{\"kind\":"
            << json_string(!ready_ ? "not-started" : status == 1 ? "click-or-reason" : status == 3 ? "owned-Stop"
                : status == 4 ? "timed-or-reason" : status == 9 ? "modal-dialog" : status == 15 ? "finished" : "running")
            << ",\"deadline_ms\":";
        if (deadline) out << *deadline; else out << "null";
        out << ",\"complete_reason_available\":false},\"dialog\":";
        const auto dialog = runtime_->pending_dialog();
        if (dialog) {
            out << "{\"token\":" << dialog->token << ",\"title\":" << json_string(dialog->title, 65536)
                << ",\"message\":" << json_string(dialog->message, 65536)
                << ",\"source\":" << json_string(dialog->source) << ",\"line\":" << dialog->line
                << ",\"varname\":";
            if (dialog->varname) out << json_string(*dialog->varname); else out << "null";
            out << ",\"textfield\":";
            if (dialog->textfield) out << json_string(*dialog->textfield); else out << "null";
            out << ",\"textfieldsize\":" << dialog->textfieldsize << '}';
        } else out << "null";
        out << ",\"pending_fifo\":" << runtime_->pending_commands()
            << ",\"ordinary_layers\":{\"display_view\":\"current\",\"command_view\":"
            << json_string(config_.profile ? "next" : "immediate-project")
            << ",\"current_nodes\":" << runtime_->layer_tree_snapshot().size()
            << ",\"next_nodes\":" << runtime_->layer_tree_snapshot(true).size() << '}'
            << ",\"layer_publication\":{\"buffered\":" << (publication.buffered ? "true" : "false")
            << ",\"pending\":" << (publication.pending ? "true" : "false")
            << ",\"editing\":" << (publication.editing ? "true" : "false")
            << ",\"transition_active\":" << (publication.transition_active ? "true" : "false")
            << ",\"deferred_events\":" << publication.deferred_events
            << ",\"deferred_replay\":" << (publication.deferred_replay ? "true" : "false") << '}'
            << ",\"pending_events\":" << runtime_->pending_events() << ",\"frame_result_available\":" << (frame_result_available_ ? "true" : "false")
            << ",\"consumed\":";
        if (frame_result_available_) out << last_frame_.script.consumed; else out << "null";
        out
            << ",\"budget_exhausted\":" << (last_frame_.script.budget_exhausted ? "true" : "false")
            << ",\"stopped_by_key_event\":" << (last_frame_.stopped_by_key_event ? "true" : "false")
            << ",\"first_error\":";
        error_json(out, first_error_); out << ",\"last_error\":"; error_json(out, last_error_);
        out << ",\"first_diagnostic\":"; error_json(out, first_diagnostic_);
        out << ",\"first_execution_error\":"; error_json(out, first_execution_error_);
        out << ",\"window_notifications\":{\"profile\":"
            << json_string(config_.window_notifications == WindowNotificationProfile::windows_x64_rev3139
                ? "windows-x64-rev3139" : "none")
            << ",\"count\":" << window_notification_count_ << ",\"last\":";
        if (last_window_notification_) {
            const auto& notification = *last_window_notification_;
            out << "{\"action\":" << static_cast<std::int32_t>(notification.action)
                << ",\"result\":" << json_string(window_result(notification.result))
                << ",\"clock_ms\":" << notification.clock_ms
                << ",\"status_before\":" << notification.status_before
                << ",\"status_after\":" << notification.status_after << '}';
        } else out << "null";
        out << '}';
        out << ",\"diagnostic_count\":" << runtime_->diagnostics().size()
            << ",\"dropped_diagnostics\":" << runtime_->dropped_diagnostics() << ",\"last_request\":";
        command_json(out, runtime_->last_command_observation());
        const auto audio_memory = runtime_->audio_stats();
        out << ",\"audio_memory\":{\"tracks\":" << audio_memory.tracks
            << ",\"pcm_bytes\":" << audio_memory.pcm_bytes << ",\"encoded_bytes\":" << audio_memory.encoded_bytes
            << ",\"decoder_bytes\":" << audio_memory.decoder_bytes << ",\"decoder_read_failures\":"
            << audio_memory.decoder_read_failures << '}';
        const auto surfaces = runtime_->surface_diagnostics();
        out << ",\"surfaces\":";
        surface_stats_json(out, surfaces.stats);
        out << ",\"surface_diagnostics\":";
        surface_diagnostics_json(out, surfaces);
        out << ",\"surface_failures\":[";
        for (std::size_t i = 0; i < surface_failures_.size(); ++i) {
            if (i) out << ',';
            out << "{\"key\":" << json_string(surface_failures_[i].key)
                << ",\"message\":" << json_string(surface_failures_[i].message) << '}';
        }
        out << "],\"dropped_surface_failures\":" << dropped_surface_failures_ << ",\"platform_font\":";
        if (config_.platform_font)
            out << "{\"path\":" << json_string(config_.platform_font_path)
                << ",\"sha1\":" << json_string(config_.platform_font_sha1)
                << ",\"encoded_bytes\":" << config_.platform_font->size() << '}';
        else out << "null";
        out << ",\"fonts\":";
        const auto fonts = runtime_->resource_font_stats();
        if (fonts) {
            out << "{\"faces\":" << fonts->faces << ",\"font_bytes\":" << fonts->font_bytes
                << ",\"selected_faces\":" << fonts->selected_faces << ",\"selected_font_bytes\":" << fonts->selected_font_bytes
                << ",\"glyphs\":" << fonts->glyphs << ",\"rgba_bytes\":" << fonts->rgba_bytes
                << ",\"max_faces\":" << config_.font_limits.max_faces
                << ",\"max_font_bytes\":" << config_.font_limits.max_total_font_bytes << '}';
        } else out << "null";
        const auto video = runtime_->video_stats();
        out << ",\"video_enabled\":" << (config_.resource_video ? "true" : "false")
            << ",\"video_stats\":{\"tracks\":" << video.tracks << ",\"pending_frames\":" << video.pending_frames
            << ",\"image_bytes\":" << video.image_bytes << ",\"pcm_bytes\":" << video.pcm_bytes
            << ",\"dropped_frames\":" << video.dropped_frames << "},\"video_tracks\":[";
        bool video_comma = false;
        for (bool pending : {false, true}) {
            for (const auto& layer : runtime_->layer_tree_snapshot(pending)) {
                const auto info = runtime_->video_info(layer.name, pending);
                if (!info) continue;
                if (video_comma) out << ',';
                video_comma = true;
                out << "{\"layer\":" << json_string(layer.name) << ",\"view\":"
                    << json_string(pending ? "next" : "current") << ",\"video\":";
                video_json(out, *info); out << '}';
            }
        }
        out << "],\"fullscreen_video\":";
        if (const auto fullscreen = runtime_->fullscreen_video_info()) video_json(out, *fullscreen);
        else out << "null";
        out << ",\"raster_cache_enabled\":" << (config_.raster_cache ? "true" : "false")
            << ",\"raster_cache\":{\"current\":";
        raster_cache_json(out, runtime_->scene_raster_cache_stats());
        out << ",\"next\":";
        raster_cache_json(out, runtime_->scene_raster_cache_stats(true));
        out << '}';
        out << ",\"save_intents\":[";
        for (std::size_t i = 0; i < saves_.size(); ++i) {
            const auto& s = saves_[i]; if (i) out << ',';
            out << "{\"file\":" << json_string(s.file) << ",\"source\":" << json_string(s.source)
                << ",\"line\":" << s.line << ",\"autosave_mode\":" << s.autosave_mode
                << ",\"trigger\":" << int(s.trigger) << ",\"native_first_flag\":" << (s.native_first_flag ? "true" : "false")
                << ",\"native_second_flag\":" << (s.native_second_flag ? "true" : "false") << '}';
        }
        out << "],\"save_intents_total\":" << save_intents_total_
            << ",\"save_intents_discarded\":" << save_intents_discarded_
            << ",\"save_intents_capture_only\":true,\"save_files_written\":0,\"input\":{\"x\":" << input_.mouse.x << ",\"y\":" << input_.mouse.y
            << ",\"queued_touches\":" << std::count_if(touches_.begin(),touches_.end(),[](const TouchEvent& event){return event.kind != "position";}) << ",\"held_keys\":[";
        bool comma = false;
        for (const auto& k : input_.keys) if (k.second.down) { if (comma) out << ','; out << k.first; comma = true; }
        out << "]},\"stack\":[";
        const auto stack = runtime_->inspect_script_stack();
        for (std::size_t i = 0; i < std::min<std::size_t>(stack.frames.size(), 33); ++i) {
            const auto& f = stack.frames[i]; if (i) out << ',';
            out << "{\"file\":" << json_string(f.file) << ",\"index\":" << f.index
                << ",\"fifo_count\":" << f.reserved_commands.size() << ",\"fifo\":[";
            for (std::size_t j = 0; j < std::min<std::size_t>(f.reserved_commands.size(), 8); ++j) {
                if (j) out << ',';
                const auto& tag = f.reserved_commands[j];
                out << "{\"name\":" << json_string(tag.name) << ",\"source\":" << json_string(tag.source) << ",\"line\":" << tag.line << '}';
            }
            out << "]}";
        }
        out << "],\"frame\":";
        if (rendered) {
                const auto& frame = *rendered;
                out << "{\"width\":" << frame.width << ",\"height\":" << frame.height
                    << ",\"clock_ms\":" << clock_ << ",\"frame_number\":" << frames_
                    << ",\"format\":\"RGBA8\",\"opaque\":true,\"draw_commands\":" << draw_commands;
                if (config_.stream_output) {
                    if (stream_pixels_!=frame.pixels) {
#ifdef SELENIS_DEBUG_GLES
                        if (gles_ && !stream_pixels_.empty()) gles_->recycle_frame_pixels(std::move(stream_pixels_));
#endif
                        stream_pixels_=std::move(rendered->pixels);
                        ++stream_pixel_revision_;stream_pixels_ready_=true;
                    } else {
#ifdef SELENIS_DEBUG_GLES
                        if (gles_) gles_->recycle_frame_pixels(std::move(rendered->pixels));
#endif
                    }
                    out << ",\"pixel_revision\":" << stream_pixel_revision_
                        << ",\"byte_length\":" << (stream_pixels_ready_ ? stream_pixels_.size() : 0);
                } else {
                    out << ",\"pixels_base64\":" << json_string(base64(frame.pixels), std::size_t(max_pixels)*6);
#ifdef SELENIS_DEBUG_GLES
                    if (gles_) gles_->recycle_frame_pixels(std::move(rendered->pixels));
#endif
                }
                out << '}';
        } else out << "null";
        if (audio_) out << ",\"audio_transport\":" << audio_->status();
        if (config_.stream_output)
            out << ",\"audio_output\":{\"sample_rate\":48000,\"channels\":2,\"frames\":"
                << stream_audio_.size()/4 << '}';
        if (dump_layers_) { dump_layers_ = false; layer_dump_json(out); }
        if (dump_logs_) { dump_logs_ = false; log_dump_json(out); }
        out << '}'; return out.str();
    }
    // Held values of both ordinary-layer banks, read through the existing debug
    // views. No draw, resource load or owner creation; bounded per bank.
    void layer_dump_json(std::ostream& out) const {
        constexpr std::size_t max_rows = 2048;
        const auto number = [&](double value) { if (std::isfinite(value)) out << value; else out << "null"; };
        out << ",\"layer_dump\":{";
        bool truncated = false;
        for (bool pending : {false, true}) {
            out << (pending ? ",\"next\":[" : "\"current\":[");
            const auto tree = runtime_->layer_tree_snapshot(pending);
            truncated = truncated || tree.size() > max_rows;
            for (std::size_t row = 0; row < std::min(tree.size(), max_rows); ++row) {
                const auto& layer = tree[row];
                if (row) out << ',';
                out << "{\"name\":" << json_string(layer.name) << ",\"id\":" << layer.id
                    << ",\"parent\":" << layer.parent << ",\"sibling\":" << layer.sibling
                    << ",\"kind\":" << json_string(layer.kind == LayerTreeKind::group ? "group" : "wrapped");
                try {
                    const auto view = runtime_->layer_property_view(layer.name, pending);
                    const auto* value = view ? view->value_readonly() : nullptr;
                    if (!value) { out << ",\"property\":null}"; continue; }
                    const auto& node = value->node;
                    const auto& matrix = node.properties.transform;
                    out << ",\"visible\":" << (node.properties.visible ? "true" : "false") << ",\"opacity\":";
                    number(node.properties.opacity);
                    out << ",\"node\":" << json_string(node.kind == SceneNodeKind::group ? "group"
                            : node.kind == SceneNodeKind::solid ? "solid"
                            : node.kind == SceneNodeKind::image ? "image" : "emote_pending")
                        << ",\"position\":["; number(value->transform.position.x); out << ','; number(value->transform.position.y);
                    out << "],\"scale\":["; number(value->transform.scale.x); out << ','; number(value->transform.scale.y);
                    out << "],\"matrix\":[";
                    bool comma = false;
                    for (const double part : {matrix.a, matrix.b, matrix.c, matrix.d, matrix.tx, matrix.ty}) {
                        if (comma) out << ','; comma = true; number(part);
                    }
                    out << "],\"bounds\":["; number(node.bounds.x); out << ','; number(node.bounds.y); out << ',';
                    number(node.bounds.width); out << ','; number(node.bounds.height);
                    out << "],\"image\":";
                    if (node.image) {
                        std::ostringstream identity; identity << static_cast<const void*>(node.image.get());
                        out << "{\"width\":" << node.image->width << ",\"height\":" << node.image->height
                            << ",\"identity\":" << json_string(identity.str()) << '}';
                    } else out << "null";
                    out << ",\"source_owner\":" << (node.source_owner ? "true" : "false")
                        << ",\"intermediate\":" << (node.intermediate.enabled ? "true" : "false")
                        << ",\"shader\":" << (node.shader ? "true" : "false")
                        << ",\"blend\":" << static_cast<int>(node.style.mode) << '}';
                } catch (const std::exception& error) {
                    out << ",\"property_error\":" << json_string(error.what()) << '}';
                }
            }
            out << ']';
        }
        out << ",\"truncated\":" << (truncated ? "true" : "false") << '}';
    }
    // Retained host log ring and the newest diagnostics, as already held by Runtime.
    void log_dump_json(std::ostream& out) const {
        out << ",\"log_dump\":{\"dropped_logs\":" << runtime_->dropped_logs() << ",\"logs\":[";
        bool comma = false;
        for (const auto& entry : runtime_->logs()) {
            if (comma) out << ','; comma = true;
            out << "{\"level\":" << entry.level << ",\"message\":" << json_string(entry.message, 512) << '}';
        }
        out << "],\"diagnostics\":[";
        const auto& rows = runtime_->diagnostics(); comma = false;
        for (std::size_t row = rows.size() > 64 ? rows.size() - 64 : 0; row < rows.size(); ++row) {
            if (comma) out << ','; comma = true;
            out << "{\"code\":" << json_string(rows[row].code) << ",\"resource\":" << json_string(rows[row].resource, 256)
                << ",\"message\":" << json_string(rows[row].message, 512) << ",\"command\":";
            if (rows[row].command) out << json_string(rows[row].command->tag.name); else out << "null";
            out << '}';
        }
        out << "]}";
    }
    bool dump_layers_ = false, dump_logs_ = false;
    void write_snapshot(std::ostream& out,bool ok,std::string_view error,bool pixels) {
        const auto metadata=snapshot(ok,error,pixels);
        if (config_.stream_output && stream_pixels_ready_)
            write_packet(out,true,metadata,stream_pixels_,stream_audio_);
        else write_packet(out,config_.stream_output,metadata,{},stream_audio_);
        stream_audio_.clear();stream_pixels_ready_=false;
    }
private:
    void key(unsigned number, bool down,bool publish = true) {
        auto candidate=input_;
        auto& state = candidate.keys[std::int32_t(number)];
        if (down && !state.down) state.push = state.down_edge = state.decide = true;
        if (!down && state.down) state.up_edge = true;
        state.down = down;
        // Ordinary keyboard keys retain the Host snapshot edge contract.
        // Touch/gesture virtual keys use their existing core bank, including
        // explicit typed reports after touch cancellation has claimed them.
        const bool touch_key = number==138 || number==139 || number==140 || number==143
            || (number>=151 && number<=154);
        if (publish && touch_key) runtime_->report_key_press(std::int32_t(number),down);
        input_=std::move(candidate);
    }
    bool recover_load_frame(std::string_view error) {
        if (!runtime_->rollback_failed_load_frame()) return false;
        text_prepared_frame_ = UINT32_MAX;
        std::cerr << "[BOWS load restored previous scene] " << error << '\n';
        return true;
    }
    void fail(std::string stage, std::string message, std::string code = "runtime_error", std::string source = {},
              const std::optional<CommandObservation>* request = nullptr,
              ObserverHaltReason reason = ObserverHaltReason::execution_failure,
              ScriptDiagnosticOrigin origin = ScriptDiagnosticOrigin::unknown) {
        const auto p = runtime_->script_position();
        Error e{std::move(code), std::move(stage), source.empty() ? p.file : std::move(source), std::move(message), p.index, clock_,
                request ? *request : runtime_->last_command_observation(), origin};
        if (!first_error_) first_error_ = e;
        if (reason == ObserverHaltReason::execution_failure && !first_execution_error_)
            first_execution_error_ = e;
        last_error_ = std::move(e); halted_ = true; halt_reason_ = reason;
        if (audio_) audio_->pause();
    }
    void collect_diagnostics(const char* stage) {
        const auto& diagnostics = runtime_->diagnostics();
        for (; seen_diagnostics_ < diagnostics.size(); ++seen_diagnostics_) {
            const auto& d = diagnostics[seen_diagnostics_];
            if (!first_diagnostic_) {
                const auto position = runtime_->script_position();
                first_diagnostic_ = Error{d.code, stage, d.resource, d.message, position.index,
                                          clock_, d.command, d.origin};
            }
            const bool observed_missing = config_.missing_include_policy == MissingIncludePolicy::observe
                && d.origin == ScriptDiagnosticOrigin::include_resource && d.code == "resource_not_found";
            if (observed_missing) {
                if (observed_missing_includes_ != std::numeric_limits<std::size_t>::max())
                    ++observed_missing_includes_;
            } else if (config_.command_error_policy != CommandErrorPolicy::log_and_return)
                fail(stage, d.message, d.code, d.resource, &d.command,
                        ObserverHaltReason::runtime_diagnostic, d.origin);
        }
        if (runtime_->dropped_diagnostics() > seen_dropped_) {
            seen_dropped_ = runtime_->dropped_diagnostics();
            if (config_.command_error_policy != CommandErrorPolicy::log_and_return)
                fail(stage, "additional runtime diagnostics dropped", "diagnostic_overflow", {}, nullptr,
                 ObserverHaltReason::diagnostic_overflow);
        }
        for (const auto& failure : runtime_->take_surface_failures()) {
            if (surface_failures_.size() < 128)
                surface_failures_.push_back({failure.key.substr(0, 1024), failure.generation,
                    failure.stage, failure.message.substr(0, 4096)});
            else if (dropped_surface_failures_ != std::numeric_limits<std::size_t>::max())
                ++dropped_surface_failures_;
        }
    }
    Config config_;
    std::optional<SaveDataPath> selected_save_path_;
    std::function<std::optional<StageFrameCapture>(RenderLimits)> window_capture_;
    HostAudioSink* audio_ = nullptr;
    std::string core_version_;
    std::shared_ptr<const Resources> resources_;
    std::shared_ptr<IsolatedFileStore> io_store_;
    std::shared_ptr<HeadlessHost> host_;
#ifdef SELENIS_DEBUG_GLES
    std::shared_ptr<GlesRenderer> gles_;
#endif
    // Retire Runtime's renderer subscriptions before the host releases GLES.
    std::shared_ptr<serica::PsbFrameRenderer> emote_renderer_;
    std::unique_ptr<Runtime> runtime_;
    IetDocument document_;
    InputSnapshot input_;
#ifdef _WIN32
    unsigned window_control_code_ = window_input::physical_control_key;
#endif
    std::vector<TouchEvent> touches_;
    std::deque<SaveIntent> saves_;
    std::uint64_t save_intents_total_ = 0, save_intents_discarded_ = 0;
    std::vector<SurfaceFailure> surface_failures_;
    std::optional<Error> first_error_, last_error_, first_diagnostic_, first_execution_error_;
    ObserverHaltReason halt_reason_ = ObserverHaltReason::none;
    std::size_t observed_missing_includes_ = 0, window_notification_count_ = 0;
    std::optional<WindowNotificationObservation> last_window_notification_;
    std::optional<DialogModalRequest> dialog_request_;
    ScriptFrameResult last_frame_;
    std::uint32_t clock_ = 0, frames_ = 0, text_prepared_frame_ = UINT32_MAX;
    std::uint64_t sequence_ = 0;
    std::uint64_t frame_work_us_ = 0, text_work_us_ = 0, render_work_us_ = 0;
    std::uint64_t step_us_ = 0, render_backend_us_ = 0;
    std::vector<unsigned char> stream_pixels_,stream_audio_;
    std::uint64_t stream_pixel_revision_=0;
    bool stream_pixels_ready_=false;
    std::size_t seen_diagnostics_ = 0, seen_dropped_ = 0;
    std::size_t dropped_surface_failures_ = 0;
    bool ready_ = false, halted_ = false, touch_down_ = false;
    bool frame_result_available_ = false;
};
// Drain an oversized command without ever allocating an unbounded line.
bool bounded_line(std::istream& in, std::string& line, bool& oversized) {
    line.clear(); oversized = false; char c;
    while (in.get(c)) {
        if (c == '\n') return true;
        if (line.size() < dialog_line_limit) line += c; else oversized = true;
    }
    return !line.empty() || oversized;
}
}
int run_host(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << "Usage: selenis_debug_host [options]\n"
                  << "  --game-dir DIR         start a packaged game from its system.ini\n"
                  << "  --emote                enable the PSB v4 CPU player\n"
                  << "  --emote-gpu            enable E-mote GPU mesh rendering (requires GLES)\n"
                  << "  --emote-gpu-es2        force standard GLES 2.0 backdrop mesh rendering\n"
                  << "  --raster-cache         retain exact intermediate results within a bounded cache\n"
                  << "  --raster-cache-mib N   explicit cache pixel budget, 1..512 MiB (default 32)\n"
                  << "  --emote-mount PREFIX DIR  mount loose models read-only and enable E-mote\n"
                  << "  --surface-pixel-mib N  Surface pixel budget, 64..2048 MiB (default 512)\n"
                  << "  --audio-pcm-mib N      PCM budget, 1..1024 MiB (host policy)\n"
                  << "  --audio-prepare-mib N  preparation budget, 1..2048 MiB (host policy)\n"
                  << "  --story-slots          BOWS v1003 story slots in the host save directory\n"
                  << "  --save-data-path DIR   select the game-visible directory inside the owned store (default save)\n"
                  << "  --window               native Windows window\n";
        return 0;
    }
    ProtocolBuffer protocol;
    std::ostream wire(&protocol);
    bool stream=std::any_of(argv+1,argv+argc,[](const char* option){return std::string_view(option)=="--stream-output";});
    try {
        Config requested;
        std::exception_ptr option_error;
        try { requested=configuration(argc,argv);stream=requested.stream_output; }
        catch (...) { option_error=std::current_exception(); }
        if (stream) protocol.binary_mode();
        std::shared_ptr<const Resources> game_resources;
#ifdef _WIN32
        if (!option_error && requested.window) {
            if (!requested.game_directory.empty()) {
                game_resources = prepare_game_directory(requested);
                select_game_store(requested);
            }
            const auto width = requested.width, height = requested.height;
            const auto entry = requested.entry.empty() ? std::string("debug-demo.iet") : requested.entry;
            Win32Audio audio;
            DebugHost host(std::move(requested), &audio, std::move(game_resources));
            if (host.first_error_message().empty()) {
                try { host.command({"audio","attach"}); }
                catch (const std::exception& error) { host.window_failure(error.what()); }
            }
            WindowCallbacks callbacks;
            callbacks.tick = [&](unsigned ms) { host.tick(ms,256); };
            callbacks.key = [&](unsigned key, bool down) { host.input_window_key(key,down); };
            callbacks.primary_mouse = [&](std::optional<Point> position, KeyState primary) {
                host.input_window_mouse(position, primary);
            };
            callbacks.cancel_input = [&] { host.command({"cancel"}); };
            callbacks.render = [&] { std::size_t count = 0; return host.render_frame(count); };
            callbacks.presented = [&] { host.window_presented(); };
            callbacks.render_and_present = [&](void* hwnd, const StageViewport& viewport) {
                return host.render_and_present_window(hwnd, viewport);
            };
            callbacks.capture_gpu_frame = [&](RenderLimits limits) { return host.capture_gpu_frame(limits); };
            callbacks.set_capture_source = [&](WindowFrameSource source) { host.set_window_capture(std::move(source)); };
            callbacks.dialog = [&] { return host.pending_dialog(); };
            callbacks.complete_dialog = [&](DialogModalToken token, bool confirmed, std::string text) {
                host.window_dialog_result(token, confirmed, std::move(text));
            };
            callbacks.first_error = [&] { return host.first_error_message(); };
            callbacks.fail = [&](std::string message) { host.window_failure(std::move(message)); };
            callbacks.shutdown = [&] { audio.detach(); audio.shutdown(); host.command({"cancel"}); };
            int result;
            try { result = run_win32_window(width,height,host.stage_side_cut(),entry,std::move(callbacks)); }
            catch (...) { audio.detach(); audio.shutdown(); throw; }
            std::cerr << "win32_audio_status " << audio.status() << '\n';
            return result;
        }
        const auto pid = _getpid();
#else
        const auto pid = getpid();
#endif
        std::unique_ptr<DebugAudio> audio;
        if (!option_error && requested.async_audio) {
            if (!stream) throw std::invalid_argument("--async-audio requires --stream-output");
            audio = std::make_unique<DebugAudio>();
        }
        // A pre-load greeting lets a Windows WSL supervisor stop this exact
        // process even if a loader-time Lua block fails to return.
        write_packet(wire,stream,"{\"protocol\":\"selenis.debug-host/v1\",\"ok\":true,\"hello\":true,\"native_pid\":"
                  +std::to_string(pid)+",\"version\":"+json_string(version)
                  +(audio?",\"audio_transport\":"+audio->greeting():"")+"}");
        if (option_error) std::rethrow_exception(option_error);
        if (!requested.game_directory.empty()) {
            game_resources = prepare_game_directory(requested);
#ifdef _WIN32
            select_game_store(requested);
#else
            if (requested.io_write_root.empty() && requested.existing_store_root.empty())
                throw std::invalid_argument("--game-dir stream mode requires an isolated store on this platform");
#endif
        }
        DebugHost host(std::move(requested),audio.get(),std::move(game_resources));
        host.write_snapshot(wire,true,{},true);
        std::string line; bool oversized;
        while (bounded_line(std::cin, line, oversized)) {
            std::vector<std::string> args;
            std::istringstream tokens(line); std::string token;
            while (tokens >> token) args.push_back(std::move(token));
            const bool dialog_result = !args.empty() && args[0] == "dialog_result";
            const auto limit = dialog_result ? dialog_line_limit : line_limit;
            oversized = oversized || line.size() > limit;
            if (!oversized && args == std::vector<std::string>{"shutdown"}) {
                host.command({"cancel"}); write_packet(wire,stream,"{\"protocol\":\"selenis.debug-host/v1\",\"ok\":true,\"shutdown\":true}");
                return 0;
            }
            bool ok = true; std::string error;
            try {
                if (oversized) throw std::length_error("command line exceeds " + std::to_string(limit) + " bytes");
                host.command(args);
            } catch (const std::exception& e) { ok = false; error = e.what(); }
            const bool pixels = !args.empty() && (args[0] == "snapshot" || args[0] == "step" || args[0] == "reset");
            host.write_snapshot(wire,ok,error,pixels);
            if (!wire) return 1;
        }
        host.command({"cancel"}); return 0;
    } catch (const std::exception& e) {
#ifdef _WIN32
        if (!stream && std::any_of(argv+1,argv+argc,[](const char* option){
                return std::string_view(option) == "--window" || std::string_view(option) == "--game-dir";
            })) std::cerr << "window_startup_error: " << e.what() << '\n';
#endif
        write_packet(wire,stream,"{\"protocol\":\"selenis.debug-host/v1\",\"ok\":false,\"startup_error\":"+json_string(e.what())+"}");
        return 2;
    }
}

int main(int argc, char** argv) {
#ifdef _WIN32
    // Preserve directory names that cannot be represented in the Windows ANSI code page.
    try {
        const auto release_args = [](wchar_t** args) { LocalFree(args); };
        const std::unique_ptr<wchar_t*, decltype(release_args)> wide_args(
            CommandLineToArgvW(GetCommandLineW(), &argc), release_args);
        if (!wide_args) throw std::runtime_error("cannot read the Windows command line");
        std::vector<std::string> utf8_args;
        utf8_args.reserve(argc);
        for (int i = 0; i < argc; ++i) {
            const auto argument = wide_args.get()[i];
            const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argument, -1, nullptr, 0, nullptr, nullptr);
            if (!size) throw std::invalid_argument("Windows argument is not valid Unicode");
            std::string utf8(static_cast<std::size_t>(size), '\0');
            if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argument, -1, utf8.data(), size, nullptr, nullptr) != size)
                throw std::runtime_error("cannot convert Windows argument to UTF-8");
            utf8.pop_back();
            utf8_args.push_back(std::move(utf8));
        }
        std::vector<char*> arguments;
        arguments.reserve(utf8_args.size() + 1);
        for (auto& value : utf8_args) arguments.push_back(value.data());
        arguments.push_back(nullptr);
        return run_host(argc, arguments.data());
    } catch (const std::exception& error) {
        std::cerr << "startup_error: " << error.what() << '\n';
        return 2;
    }
#else
    return run_host(argc, argv);
#endif
}
