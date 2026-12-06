// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/startup_state.hpp"
#include <algorithm>
#include <array>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
constexpr std::array<std::string_view, 17> platform_keys = {
    "s.windowsversion", "s.windowstouch", "s.status.windowbutton", "s.windowsfeaturelevel",
    "s.llp64", "s.arm64ec", "s.iphonemodel", "s.iphoneversion", "s.iphonelanguage", "s.iphone64",
    "s.androidmodel", "s.androidversion", "s.versioncode", "s.versionname",
    "s.enterbuttonassign", "s.macosmodel", "s.macosversion"};
bool platform_key(StartupPlatform platform, std::string_view key) {
    if (platform == StartupPlatform::windows)
        return key == "s.windowsversion" || key == "s.windowstouch" || key == "s.status.windowbutton"
            || key == "s.windowsfeaturelevel" || key == "s.llp64" || key == "s.arm64ec" || key == "s.enterbuttonassign";
    if (platform == StartupPlatform::android)
        return key == "s.androidmodel" || key == "s.androidversion" || key == "s.versioncode" || key == "s.versionname";
    if (platform == StartupPlatform::darwin) return key == "s.macosmodel" || key == "s.macosversion";
    return false;
}
template<class T> void optional_value(VariableStore& staged, const char* key, const std::optional<T>& value) {
    if (value) staged.set(key, *value);
    else staged.erase(key);
}
}
void initialize_startup_defaults(VariableStore& variables) {
    auto staged = variables;
    for (const auto key : {"s.bgmvol", "s.sevol", "s.videovol", "s.automodewait"}) staged.set(key, std::int32_t{1000});
    variables = std::move(staged);
}
void set_fixed_system_variables(VariableStore& variables, const StartupMetadata& metadata) {
    if (metadata.platform != StartupPlatform::not_selected && metadata.platform != StartupPlatform::windows
        && metadata.platform != StartupPlatform::android && metadata.platform != StartupPlatform::darwin
        && metadata.platform != StartupPlatform::linux_host)
        throw std::invalid_argument("startup metadata platform is invalid");
    if ((metadata.minimum_support_version && *metadata.minimum_support_version < 0)
        || (metadata.save_data_version && *metadata.save_data_version < 0))
        throw std::invalid_argument("startup project version metadata is negative");
    validate_script_value(metadata.engine_version);
    for (const auto& field : metadata.platform_values)
        if (!platform_key(metadata.platform, field.first))
            throw std::invalid_argument("startup metadata key does not belong to its selected platform: " + field.first);
    auto staged = variables;
    for (const auto key : platform_keys) staged.erase(key);
    staged.set("s.engineversion", metadata.engine_version);
    optional_value(staged, "s.builddate", metadata.build_date);
    optional_value(staged, "s.minimumsupportversion", metadata.minimum_support_version);
    optional_value(staged, "s.savedataversion", metadata.save_data_version);
    optional_value(staged, "s.datapath", metadata.data_path);
    optional_value(staged, "s.savepath", metadata.save_path);
    optional_value(staged, "s.copyright", metadata.copyright);
    for (const auto key : {"s.status.automode", "s.status.commandskip", "s.status.controlskip", "s.status.alreadyread", "s.status.avoid"})
        staged.set(key, std::int32_t{0});
    staged.set("s.lp64", std::int32_t{sizeof(void*) == 8 && sizeof(long) == 8 ? 1 : 0});
    for (const auto& field : metadata.platform_values) staged.set(field.first, field.second);
    staged.set("s.status.screendirection", metadata.screen_direction);
    staged.set("s.status.screendirectionprevious", metadata.screen_direction);
    staged.set("s.status.statusbar", std::int32_t{0});
    variables = std::move(staged);
}
void clear_startup_user_variables(VariableStore& variables) {
    const auto main = variables.export_main();
    auto staged = variables;
    for (const auto& entry : main.entries)
        if (entry.first.compare(0, 2, "g.") != 0 && entry.first.compare(0, 2, "s.") != 0)
            staged.erase(entry.first, VariableTarget::main);
    variables = std::move(staged);
}
}
