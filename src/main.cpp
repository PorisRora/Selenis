// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/runtime.hpp"
#include "selenis/packs.hpp"
#include "selenis/directory_resources.hpp"
#include <fstream>
#include <charconv>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
selenis::RuntimeOptions cli_options(selenis::ReferenceCommandProfile profile, bool resource_io, bool resource_fonts,
    std::optional<selenis::ScreenDimensions> dimensions, const std::optional<std::string>& script_platform,
    std::optional<bool> script_fullscreen, const std::optional<selenis::ExecutableParameters>& parameters,
    std::vector<selenis::SaveIntent>* save_intents, selenis::IdentifierPolicy identifier_policy,
    std::optional<unsigned> surface_slots, selenis::FreeTypeFontLimits font_limits, bool resource_video, bool psb_emote) {
    selenis::RuntimeOptions options;
    if (surface_slots) {
        options.surface_limits.max_resources = *surface_slots;
        options.surface_limits.max_pending_jobs = *surface_slots;
    }
    options.asb_identifier_policy = identifier_policy;
    options.reference_command_profile = profile;
    options.enable_readonly_lua_io = resource_io;
    options.enable_resource_fonts = resource_fonts;
    options.resource_font_limits = font_limits;
    options.enable_resource_video = resource_video;
    options.enable_psb_emote = psb_emote;
    options.screen_dimensions = dimensions;
    if (script_platform) options.platform_string = [name = *script_platform] { return name; };
    if (script_fullscreen) options.fullscreen = [value = *script_fullscreen] { return value; };
    if (parameters) options.executable_parameters = [snapshot = *parameters] { return snapshot; };
    if (save_intents) options.story_save = [save_intents](const selenis::SaveIntent& intent) {
        if (save_intents->size() >= 1024) throw std::length_error("read-only SaveIntent capture exceeds 1024 requests");
        save_intents->push_back(intent);
    };
    options.log_sink = [](const selenis::LogEntry& entry) {
        std::cerr.write(entry.message.data(), static_cast<std::streamsize>(entry.message.size()));
        if (!std::cerr) throw std::runtime_error("CLI log output failed");
    };
    return options;
}
std::string identifier_hex(std::string_view value) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(value.size() * 2);
    for (const unsigned char byte : value) {
        result += digits[byte >> 4]; result += digits[byte & 15];
    }
    return result;
}
int report(selenis::Runtime& runtime, const std::vector<selenis::SaveIntent>* save_intents) {
    if (save_intents)
        std::cout << "readonly-save-intents-captured: " << save_intents->size()
                  << "\nserialized-save-files-written: 0\n";
    const auto reference = runtime.reference_command_stats();
    if (reference.profile != selenis::ReferenceCommandProfile::none) {
        std::cout << "reference-command-profile: android-arm64-rev3294\n"
                  << "reference-no-effect-caption-dispatches: " << reference.caption_no_effect_dispatches << '\n';
        std::cout.flush();
        if (!std::cout) throw std::runtime_error("reference observation output failed");
    }
    for (const auto& item : runtime.diagnostics())
        std::cerr << "Selenis [" << item.code << "] " << item.resource << ": " << item.message << '\n';
    if (runtime.dropped_diagnostics())
        std::cerr << "Selenis: " << runtime.dropped_diagnostics() << " additional diagnostics omitted\n";
    const auto surface_stats = runtime.surface_stats();
    const auto surface_failures = runtime.take_surface_failures();
    std::cout << "surface-bound-resources: " << surface_stats.active_resources
              << "\nsurface-bind-leases: " << surface_stats.active_leases
              << "\nsurface-pending-jobs: " << surface_stats.pending_jobs
              << "\nsurface-cached-pixel-bytes: " << surface_stats.cached_pixel_bytes
              << "\nsurface-reserved-pixel-bytes: " << surface_stats.reserved_pixel_bytes
              << "\nsurface-retained-resources: " << surface_stats.retained_resources
              << "\nsurface-retained-pixel-bytes: " << surface_stats.retained_pixel_bytes << '\n';
    std::cout.flush();
    if (!std::cout) throw std::runtime_error("Surface observation output failed");
    for (const auto& failure : surface_failures)
        std::cerr << "Selenis [surface_failure] " << failure.key << ": " << failure.message << '\n';
    if (surface_stats.dropped_failures)
        std::cerr << "Selenis: " << surface_stats.dropped_failures << " additional Surface failures omitted\n";
    return runtime.diagnostics().empty() && !runtime.dropped_diagnostics()
        && surface_failures.empty() && !surface_stats.dropped_failures ? 0 : 1;
}
std::shared_ptr<const selenis::Resources> file_pack_mounts(char** argv, int begin, int end,
                                                                bool inspect) {
    using namespace selenis;
    if (end - begin < 1 || end - begin > 32)
        throw std::invalid_argument("explicit file pack list requires 1..32 archives");
    FilePackLimits limits;
    limits.max_read_bytes = 64 * 1024 * 1024;
    std::vector<std::shared_ptr<const Resources>> mounts;
    for (int index = begin; index < end; ++index) {
        auto pack = open_pack(std::filesystem::u8path(argv[index]), limits);
        if (inspect) {
            const auto io = pack->stats();
            std::cout << "archive: " << argv[index]
                      << "\nformat: " << (pack->format() == PackFormat::pf8 ? "pf8" : "pf6")
                      << "\narchive-bytes: " << pack->archive_bytes()
                      << "\nindex-bytes: " << pack->index_bytes()
                      << "\nmembers: " << pack->file_count()
                      << "\nmember-bytes: " << pack->byte_count()
                      << "\npayload-read-calls: " << io.payload_read_calls
                      << "\npayload-bytes-read: " << io.payload_bytes_read << '\n';
        }
        mounts.push_back(std::move(pack));
    }
    return std::make_shared<ResourceChain>(std::move(mounts));
}
}
int main(int argc, char** argv) {
    using namespace selenis;
    try {
        auto profile = ReferenceCommandProfile::none;
        auto identifier_policy = IdentifierPolicy::strict_utf8;
        unsigned headless_frames = 0;
        std::optional<unsigned> surface_slots;
        bool resource_io = false, resource_video = false, psb_emote = false;
        bool capture_save_intents = false;
        std::vector<SaveIntent> save_intents;
        std::optional<ScreenDimensions> dimensions;
        std::optional<std::string> script_platform;
        std::optional<bool> script_fullscreen;
        std::vector<std::string> parameter_assignments;
        bool parameters_selected = false, resource_fonts = false;
        std::optional<std::string> media_root;
        FreeTypeFontLimits font_limits;
        bool font_budget_selected = false;
        while (argc > 1 && (std::string_view(argv[1]) == "--reference-command-profile"
                            || std::string_view(argv[1]) == "--asb-identifiers"
                            || std::string_view(argv[1]) == "--headless-frames"
                            || std::string_view(argv[1]) == "--surface-slots"
                            || std::string_view(argv[1]) == "--readonly-lua-io"
                            || std::string_view(argv[1]) == "--resource-fonts"
                            || std::string_view(argv[1]) == "--emote"
                            || std::string_view(argv[1]) == "--video"
                            || std::string_view(argv[1]) == "--font-bytes"
                            || std::string_view(argv[1]) == "--font-faces"
                            || std::string_view(argv[1]) == "--media-root"
                            || std::string_view(argv[1]) == "--capture-readonly-save-intents"
                            || std::string_view(argv[1]) == "--screen-size"
                            || std::string_view(argv[1]) == "--script-platform"
                            || std::string_view(argv[1]) == "--script-fullscreen"
                            || std::string_view(argv[1]) == "--script-exe-parameter"
                            || std::string_view(argv[1]) == "--script-exe-parameters-empty")) {
            if (std::string_view(argv[1]) == "--script-exe-parameters-empty") {
                if (parameters_selected)
                    throw std::invalid_argument("empty executable parameters cannot be combined with another selection");
                parameters_selected = true; ++argv; --argc; continue;
            }
            if (std::string_view(argv[1]) == "--readonly-lua-io") {
                resource_io = true; ++argv; --argc; continue;
            }
            if (std::string_view(argv[1]) == "--resource-fonts") {
                resource_fonts = true; ++argv; --argc; continue;
            }
            if (std::string_view(argv[1]) == "--emote") {
                psb_emote = true; ++argv; --argc; continue;
            }
            if (std::string_view(argv[1]) == "--video") {
                resource_video = true; ++argv; --argc; continue;
            }
            if (std::string_view(argv[1]) == "--capture-readonly-save-intents") {
                capture_save_intents = true; ++argv; --argc; continue;
            }
            if (argc < 4) throw std::invalid_argument("execution prefix requires a value and a command");
            if (std::string_view(argv[1]) == "--asb-identifiers") {
                const std::string_view value(argv[2]);
                if (value == "strict-utf8") identifier_policy = IdentifierPolicy::strict_utf8;
                else if (value == "bounded-bytes") identifier_policy = IdentifierPolicy::bounded_bytes;
                else throw std::invalid_argument("ASB identifiers require strict-utf8 or bounded-bytes");
            } else if (std::string_view(argv[1]) == "--media-root") {
                if (media_root) throw std::invalid_argument("duplicate media root selection");
                media_root = argv[2];
            } else if (std::string_view(argv[1]) == "--font-bytes" || std::string_view(argv[1]) == "--font-faces") {
                const bool bytes = std::string_view(argv[1]) == "--font-bytes";
                const std::string_view value(argv[2]);
                unsigned selected = 0;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), selected);
                if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()
                    || selected < 1 || selected > (bytes ? 128 * 1024 * 1024 : 64))
                    throw std::invalid_argument("font budget outside supported bounds");
                if (bytes) font_limits.max_total_font_bytes = selected;
                else font_limits.max_faces = selected;
                font_budget_selected = true;
            } else if (std::string_view(argv[1]) == "--surface-slots") {
                const std::string_view value(argv[2]);
                unsigned selected = 0;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), selected);
                if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()
                    || selected < 1 || selected > 4096)
                    throw std::invalid_argument("surface slots requires an integer from 1 to 4096");
                surface_slots = selected;
            } else if (std::string_view(argv[1]) == "--script-exe-parameter") {
                if (parameters_selected && parameter_assignments.empty())
                    throw std::invalid_argument("empty executable parameters cannot be combined with another selection");
                if (parameter_assignments.size() >= ExecutableParameters::maximum_entries)
                    throw std::length_error("executable parameters exceed 128 entries");
                parameters_selected = true;
                parameter_assignments.emplace_back(argv[2]);
            } else if (std::string_view(argv[1]) == "--reference-command-profile") {
                if (std::string_view(argv[2]) != "android-arm64-rev3294")
                    throw std::invalid_argument("reference command profile requires android-arm64-rev3294");
                profile = ReferenceCommandProfile::android_arm64_rev3294;
            } else if (std::string_view(argv[1]) == "--script-platform") {
                const std::string_view value(argv[2]);
                if (value.empty() || value.size() > 64)
                    throw std::invalid_argument("script platform requires 1..64 nonspace printable ASCII bytes");
                for (const unsigned char byte : value)
                    if (byte < 0x21 || byte > 0x7e)
                        throw std::invalid_argument("script platform requires 1..64 nonspace printable ASCII bytes");
                script_platform = std::string(value);
            } else if (std::string_view(argv[1]) == "--script-fullscreen") {
                const std::string_view value(argv[2]);
                if (value != "0" && value != "1")
                    throw std::invalid_argument("script fullscreen requires exact 0 or 1");
                script_fullscreen = value == "1";
            } else if (std::string_view(argv[1]) == "--screen-size") {
                const std::string_view value(argv[2]);
                const auto split = value.find('x');
                ScreenDimensions next;
                if (split == value.npos || split == 0 || split + 1 == value.size())
                    throw std::invalid_argument("screen size requires positive int32 WIDTHxHEIGHT");
                const auto width = std::from_chars(value.data(), value.data() + split, next.width);
                const auto height = std::from_chars(value.data() + split + 1, value.data() + value.size(), next.height);
                if (width.ec != std::errc{} || width.ptr != value.data() + split
                    || height.ec != std::errc{} || height.ptr != value.data() + value.size()
                    || next.width <= 0 || next.height <= 0)
                    throw std::invalid_argument("screen size requires positive int32 WIDTHxHEIGHT");
                dimensions = next;
            } else {
                const std::string_view value(argv[2]);
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), headless_frames);
                if (parsed.ec != std::errc{} || parsed.ptr != value.data()+value.size()
                    || !headless_frames || headless_frames > 600)
                    throw std::invalid_argument("headless frames requires an integer from 1 to 600");
            }
            argv += 2;
            argc -= 2;
        }
        std::optional<ExecutableParameters> parameters;
        if (parameters_selected) parameters = ExecutableParameters::parse(parameter_assignments);
        auto* captured = capture_save_intents ? &save_intents : nullptr;
        if (font_budget_selected && !resource_fonts)
            throw std::invalid_argument("font budgets require explicit --resource-fonts");
        if (argc < 2) {
            std::cerr << "Optional execution prefix: --reference-command-profile android-arm64-rev3294\n";
            std::cerr << "ASB identifier policy prefix: --asb-identifiers strict-utf8|bounded-bytes (default strict-utf8)\n";
            std::cerr << "Bounded step driver prefix: --headless-frames 1..600\n";
            std::cerr << "Explicit Surface resource/pending slot prefix: --surface-slots 1..4096 (default 256)\n";
            std::cerr << "Explicit resource IO prefix: --readonly-lua-io\n";
            std::cerr << "Optional mounted FreeType font backend: --resource-fonts\n";
            std::cerr << "Plain PSB v4 CPU model backend: --emote\n";
            std::cerr << "Optional real streamed video backend: --video (requires FFmpeg build)\n";
            std::cerr << "Explicit font budgets: --font-bytes 1..134217728 --font-faces 1..64 (requires --resource-fonts)\n";
            std::cerr << "Optional read-only media subtree: --media-root directory (virtual movie/, after packs)\n";
            std::cerr << "Read-only Stop request capture: --capture-readonly-save-intents\n";
            std::cerr << "Logical Stage metadata prefix: --screen-size WIDTHxHEIGHT\n";
            std::cerr << "Explicit script metadata prefix: --script-platform NAME\n";
            std::cerr << "Explicit window-state metadata prefix: --script-fullscreen 0|1\n";
            std::cerr << "Explicit named script inputs: --script-exe-parameter KEY=VALUE (repeatable) | --script-exe-parameters-empty\n";
            std::cerr << "Usage: selenis --version | --capabilities | script.lua | --root directory entry.lua | --pack archive.pfs entry.lua | --inspect-pack-files archive... | --pack-files archive... entry.lua | --inspect-iet-pack-files archive... resource | --load-iet-pack-files archive... resource | --step-iet-pack-files archive... resource | --inspect-png-pack-files archive... resource | --inspect-asb-root directory resource | --inspect-asb-pack archive.pfs resource | --inspect-iet-root directory resource | --inspect-iet-pack archive.pfs resource | --inspect-png-root directory resource | --inspect-png-pack archive.pfs resource\n";
            return 2;
        }
        const std::string option = argv[1];
        if (headless_frames && option != "--step-iet-pack-files")
            throw std::invalid_argument("headless frames requires --step-iet-pack-files");
        if (option == "--inspect-pack-files") {
            file_pack_mounts(argv, 2, argc, true);
            std::cout << "priority: first listed archive wins\n";
            std::cout.flush();
            if (!std::cout) throw std::runtime_error("pack inspection output failed");
            return 0;
        }
        const bool file_packs = option == "--pack-files" || option == "--inspect-asb-pack-files"
            || option == "--inspect-iet-pack-files" || option == "--load-iet-pack-files"
            || option == "--step-iet-pack-files" || option == "--inspect-png-pack-files";
        if (media_root && !file_packs && option != "--root" && option != "--pack"
            && option != "--inspect-asb-root" && option != "--inspect-asb-pack"
            && option != "--inspect-iet-root" && option != "--inspect-iet-pack"
            && option != "--inspect-png-root" && option != "--inspect-png-pack")
            throw std::invalid_argument("media root requires an explicit resource mount command");
        if ((!file_packs && argc != 2 && argc != 4) || (file_packs && (argc < 4 || argc > 35))) {
            std::cerr << "Usage: selenis option source... entry; invalid number of command arguments\n";
            return 2;
        }
        if (option == "--root" || option == "--pack" || option == "--inspect-asb-root" || option == "--inspect-asb-pack"
            || option == "--inspect-iet-root" || option == "--inspect-iet-pack"
            || option == "--inspect-png-root" || option == "--inspect-png-pack" || file_packs) {
            if (!file_packs && argc != 4) throw std::invalid_argument("mount options require a source and a relative entry resource");
            const auto* entry = argv[argc - 1];
            std::shared_ptr<const Resources> resources;
            if (file_packs) resources = file_pack_mounts(argv, 2, argc - 1, false);
            else if (option == "--root" || option == "--inspect-asb-root" || option == "--inspect-iet-root"
                || option == "--inspect-png-root") resources = snapshot_directory(std::filesystem::u8path(argv[2]));
            else resources = snapshot_pack(std::filesystem::u8path(argv[2]));
            if (media_root) resources = std::make_shared<ResourceChain>(std::vector<std::shared_ptr<const Resources>>{
                std::move(resources), std::make_shared<ReadOnlyDirectoryResources>(std::filesystem::u8path(*media_root), "movie")});
            const bool step_iet = option == "--step-iet-pack-files";
            std::shared_ptr<Host> host = step_iet ? std::shared_ptr<Host>(std::make_shared<HeadlessHost>())
                : std::shared_ptr<Host>(std::make_shared<SystemHost>());
            Runtime runtime(host, std::move(resources), cli_options(profile, resource_io, resource_fonts, dimensions, script_platform, script_fullscreen, parameters, captured, identifier_policy, surface_slots, font_limits, resource_video, psb_emote));
            if (option == "--load-iet-pack-files" || step_iet) {
                const auto program_id = headless_frames ? std::string(entry) : std::string("entry");
                if (headless_frames) static_cast<HeadlessHost&>(*host).set_milliseconds(1);
                const auto info = runtime.load_iet_program(program_id, entry);
                std::cout << "source: " << info.source << "\nblocks: " << info.block_count
                          << "\nlabels: " << info.labels.size() << "\nlua-blocks: " << info.lua_blocks
                          << "\nlua-failures: " << info.lua_failures << '\n';
                if (step_iet) {
                    runtime.start_script(program_id);
                    bool failed = false;
                    std::uint32_t now = 0;
                    unsigned completed = 0, attempted = 0, key_stopped = 0;
                    std::size_t consumed = 0;
                    ScriptStepResult result;
                    try {
                        for (unsigned frame = 0; frame < (headless_frames ? headless_frames : 1); ++frame) {
                            ++attempted;
                            if (headless_frames) {
                                now = 1 + frame * 16;
                                auto* actual_host = static_cast<HeadlessHost*>(host.get());
                                actual_host->set_milliseconds(now);
                                auto input = actual_host->input(); input.frame_number = frame + 1;
                                actual_host->set_input(std::move(input));
                                runtime.advance_input_frame(now);
                                (void)runtime.pump_surface_results();
                            }
                            const auto frame_result = runtime.step_script_frame(now, 256, headless_frames ? 768 : 0);
                            result = frame_result.script;
                            if (frame_result.stopped_by_key_event) ++key_stopped;
                            consumed += result.consumed;
                            ++completed;
                            if (result.finished) break;
                        }
                        std::cout << "consumed: " << consumed << "\nwaiting: " << result.waiting
                                  << "\nfinished: " << result.finished
                                  << "\nbudget-exhausted: " << result.budget_exhausted << '\n';
                    } catch (const std::exception& error) {
                        std::cerr << "IET step stopped: " << error.what() << '\n';
                        failed = true;
                    }
                    const auto position = runtime.script_position();
                    const auto calls = runtime.lua_call_stats();
                    if (headless_frames)
                        std::cout << "headless-driver: explicit-16ms-clock-pcm-and-callbacks\n"
                                  << "headless-frames-attempted: " << attempted
                                  << "\nheadless-frames-completed: " << completed
                                  << "\nraw-key-stopped-frames: " << key_stopped << '\n';
                    std::cout << "script-started: true\nstep-clock: " << now << "\nstep-budget: 256\nnext-file: "
                              << position.file << "\nnext-index: "
                              << position.index << "\nscript-status: " << runtime.script_status()
                              << "\ncalllua-calls: " << calls.calls << "\ncalllua-failures: " << calls.failures
                              << "\ngame-boot-verified: false\n";
                    std::cout.flush();
                    if (!std::cout) throw std::runtime_error("IET stepping output failed");
                    const int diagnostics = report(runtime, captured);
                    return failed ? 1 : diagnostics;
                }
                std::cout << "script-started: false\n";
                std::cout.flush();
                if (!std::cout) throw std::runtime_error("IET loading output failed");
                return report(runtime, captured);
            }
            if (option == "--inspect-png-root" || option == "--inspect-png-pack" || option == "--inspect-png-pack-files") {
                const auto image = runtime.read_png_resource(entry);
                std::cout << "width: " << image.width << "\nheight: " << image.height
                          << "\nformat: RGBA8\nrgba-bytes: " << image.pixels.size() << "\nfirst-pixel:";
                for (std::size_t i = 0; i < 4; ++i) std::cout << ' ' << unsigned(image.pixels.at(i));
                std::cout << '\n'; std::cout.flush();
                if (!std::cout) throw std::runtime_error("PNG inspection output failed");
                return 0;
            }
            const bool inspect_asb = option == "--inspect-asb-root" || option == "--inspect-asb-pack" || option == "--inspect-asb-pack-files";
            const bool inspect_iet = option == "--inspect-iet-root" || option == "--inspect-iet-pack" || option == "--inspect-iet-pack-files";
            if (inspect_asb || inspect_iet) {
                auto blocks = std::vector<ScriptTag>{};
                auto offsets = std::vector<std::size_t>{};
                auto labels = std::map<std::string, std::size_t>{};
                if (inspect_asb) {
                    auto document = runtime.read_asb_resource(entry);
                    std::cout << "source: " << document.source << "\nrecords: " << document.serialized_record_count << '\n';
                    blocks = std::move(document.blocks); offsets = std::move(document.record_offsets); labels = std::move(document.labels);
                } else {
                    auto document = runtime.read_iet_resource(entry);
                    std::cout << "source: " << document.source << '\n';
                    blocks = std::move(document.blocks); offsets = std::move(document.record_offsets); labels = std::move(document.labels);
                }
                std::cout << "blocks: " << blocks.size() << "\nlabels: " << labels.size() << '\n';
                const bool hex_identifiers = inspect_asb && identifier_policy == IdentifierPolicy::bounded_bytes;
                for (std::size_t index = 0; index < blocks.size(); ++index) {
                    const auto& block = blocks[index];
                    std::cout << "block " << index << " offset=" << offsets[index]
                              << " line=" << block.line << (hex_identifiers ? " name-hex=" : " name=")
                              << (hex_identifiers ? identifier_hex(block.name) : block.name)
                              << " parameters=" << block.parameters.size() << '\n';
                }
                for (const auto& label : labels)
                    std::cout << (hex_identifiers ? "label-hex " : "label ")
                              << (hex_identifiers ? identifier_hex(label.first) : label.first) << " -> " << label.second << '\n';
                std::cout.flush();
                if (!std::cout) throw std::runtime_error(inspect_asb ? "ASB inspection output failed" : "IET inspection output failed");
                return 0;
            }
            runtime.run_resource(entry);
            return report(runtime, captured);
        }
        if (argc != 2) throw std::invalid_argument("extra arguments are unsupported");
        if (option == "--version") {
            std::cout << "Selenis " << version << " (independent, incomplete, headless)\n";
            return 0;
        }
        if (option == "--capabilities") {
            std::cout << "implementation: independent core\ncomplete: false\n"
                      << "reference: Android ARM64 Rev.3294, NOT runtime identity\n"
                      << "reference host/player names: " << reference_count("engine") << "/"
                      << reference_count("emote") << "\n"
                      << "implemented host subsets: now, getMousePoint, getTouchPoint, getTouchCount, file, isFileExists, include\n"
                      << "input/frame subsets: getFrameNumber, isPush, isDown, isDownEdge, isUpEdge, isDecide\n"
                      << "input: host-supplied snapshot plus bounded explicit touch ingress and gesture push; device backend/frame loop: unsupported\n"
                      << "input settings subsets: overrideKey, setUseMultiTouch, setUseTouchHold, setFlickSensitivity; external advance clears frame overrides\n"
                      << "resources: read-only memory/priority chain/explicit directory snapshot; include depth 32\n"
                      << "magic paths: setMagicPath {name, target}; per Runtime alias expansion/delete, not native global-state parity\n"
                      << "commands: tag, enqueueTag, setTagFilter; registered C++/Lua handlers, source-gated filters and explicit FIFO pump\n"
                      << "logging: debug and setLogFilter; real sink/retention, debug bypasses host-native log filters; not logcat/encoding parity\n"
                      << "expressions: var and bounded 1..32 dollar passes; int32, bounded valid UTF-8 strings, computed flat ASCII names; six precedence levels, eager resolution; escapes/full grammar unsupported\n"
                      << "variables: per-Runtime main/current scopes, missing read creates main zero; ordinary var and var_exist/length/find/substr/explode/implode/file_exists/file_exist subsets; managed call locals; full systems/saves unsupported\n"
                      << "scripts: getScriptStatus/getScriptWaitReason/getScriptBlock/getScriptSize/getScriptStack/setScriptStack from owned programs; bounded lazy resource loading for queries and jump/call; setScriptStatus silent 0/15 and producer-backed 1/4 writes; flat position updates retain status/FIFO/locals; C++ step/wait and jump/call/return; no full native parser or full stack restore\n"
                      << "script resources: bounded UTF-8 ASB and IET via explicit mounts; ASB/IET load-time Lua with cleared bodies and diagnosed errors; AST/full IET/nested uncached loading/full status/device behavior unsupported\n"
                      << "ASB identifiers: strict-utf8 default or explicit bounded-bytes; bounded ASB inspection uses name-hex/label-hex; values and IET remain strict UTF-8\n"
                      << "events: setEventFilter, setEventHandler; explicit frame/click-wait/debug notifications and host ingress; native status/defer/save/load/input unsupported\n"
                      << "full native command catalog/macros/script scheduler: unsupported\n"
                      << "packs: read-only PF6/PF8 ASCII/empty-storage-path/sparse-footer subset; not full compatibility\n"
                      << "file packs: owned index, on-demand bounded reads, explicit 1..32 archive list; first listed wins; no whole-payload snapshot\n"
                      << "IET loading: explicit owned Lua-body evaluation and registration; UTF-8 subset; no implicit start or game initialization\n"
                      << "encoding: convertEncoding explicit sjis/euc/jis/utf8 through platform iconv; no auto-detection/Babel parity\n"
                      << "random: random() uses an instance MT19937 modulo range 0..65535; startup/state parity unsupported\n"
                      << "PNG comments: loadPngComments reads plain tEXt through LodePNG; compressed text/pixels/error parity unsupported\n"
                      << "CPU images: bounded PNG to owned RGBA8; explicit PNG inspection; no GPU objects\n"
                      << "CPU surfaces: five Lua host method subsets, real cache/leases/worker; explicit C++ publication; no device backend\n"
                      << "font cache: actual prepacked PNG/index restore, opaque-key glyph lookup and C++ Scene consumer; full font selection/rasterization/layout: unsupported\n"
                      << "C++ graphics: bounded scene tree and CPU RGBA oracle; optional standalone EGL/GLES backend, separate from this Lua Runtime\n"
                      << "PCM audio: RIFF PCM8/16/24/32 or float32 to owned PCM16 and serial real samples; seplay, nonempty loops, captured wait se and Integer get_sound_info; resampling/device output/listening: unsupported\n"
                      << "SE controls: immediate sestop retirement; immediate or timed sefade gain/sepan with explicit owner tick and actual PCM; automatic native fade clock/timed stop/master mute: unsupported\n"
                      << "headless driver: explicit --headless-frames 1..600 for pack-file stepping; 16ms project clock, callbacks, fades and PCM; no native frame or device acceptance\n"
                      << "full native rendering/audio/E-mote/AST/full pack compatibility/game boot: unsupported\n";
            return 0;
        }
        if (!option.empty() && option.front() == '-') throw std::invalid_argument("unknown option");
        std::ifstream file(option, std::ios::binary);
        if (!file) throw std::runtime_error("cannot open Lua source");
        std::string source;
        char chunk[4096];
        while (file.read(chunk, sizeof(chunk)) || file.gcount()) {
            source.append(chunk, static_cast<std::size_t>(file.gcount()));
            if (source.size() > maximum_script_bytes) throw std::runtime_error("prototype CLI script exceeds 8 MiB");
        }
        if (file.bad()) throw std::runtime_error("Lua source read failed");
        Runtime runtime(std::make_shared<SystemHost>(), nullptr, cli_options(profile, resource_io, resource_fonts, dimensions, script_platform, script_fullscreen, parameters, captured, identifier_policy, surface_slots, font_limits, resource_video, psb_emote));
        runtime.run(source, argv[1]);
        return report(runtime, captured);
    } catch (const std::exception& error) {
        std::cerr << "Selenis: " << error.what() << '\n'; return 1;
    }
}
