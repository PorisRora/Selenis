// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/game_inspection.hpp"
#include "selenis/runtime.hpp"
#include "selenis/serica_feature.hpp"
#include <atomic>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>

using namespace selenis;

namespace {
void expect(bool value, const char* why) {
    if (!value) throw std::runtime_error(why);
}

class TrackingResources final : public Resources {
public:
    TrackingResources(std::map<std::string, std::string> files, bool throw_on_psb)
        : files_(std::move(files)), throw_on_psb_(throw_on_psb) {}

    bool contains(std::string_view key) const override {
        return files_.find(std::string(key)) != files_.end();
    }

    std::optional<std::string> read(std::string_view key) const override {
        if (key == "image/fg/hero.psb") {
            ++psb_opens;
            if (throw_on_psb_) throw std::runtime_error("simulated SAF PSB read error");
        }
        const auto it = files_.find(std::string(key));
        if (it == files_.end()) return std::nullopt;
        return it->second;
    }

    std::unique_ptr<ResourceStream> open(std::string_view key, ResourceStreamLimits limits) const override {
        if (key == "image/fg/hero.psb") {
            ++psb_opens;
            if (throw_on_psb_) throw std::runtime_error("simulated SAF PSB open error");
        }
        const auto it = files_.find(std::string(key));
        if (it == files_.end()) return nullptr;
        return MemoryResources({{it->first, it->second}}).open(key, limits);
    }

    bool any_indexed_file(const std::function<bool(std::string_view)>& predicate) const override {
        for (const auto& entry : files_) {
            if (predicate(entry.first)) return true;
        }
        return false;
    }

    mutable std::atomic<int> psb_opens{0};

private:
    std::map<std::string, std::string> files_;
    bool throw_on_psb_;
};

void test_deferred_provider_preserves_nil_visibility() {
    auto host = std::make_shared<HeadlessHost>();
    RuntimeOptions options;
    options.allow_serica_provider = true;
    options.defer_serica_provider = true;
    options.enable_psb_emote = false;
    Runtime rt(host, nullptr, options);
    if (serica_compiled) {
        rt.run(R"lua(
            assert(engine.getEmoteVersion == nil, "deferred 2D session must keep engine.getEmoteVersion == nil")
            assert(engine.createEmoteLayer == nil, "deferred 2D session must keep engine.createEmoteLayer == nil")
            assert(engine.getEmoteLayer == nil, "deferred 2D session must keep engine.getEmoteLayer == nil")
        )lua");
    } else {
        rt.run(R"lua(
            assert(type(engine.getEmoteVersion) == "function" and engine:getEmoteVersion() == "")
        )lua");
    }
}

void test_disabled_provider_exposes_unavailable_stubs() {
    auto host = std::make_shared<HeadlessHost>();
    RuntimeOptions options;
    options.allow_serica_provider = false;
    options.defer_serica_provider = false;
    options.enable_psb_emote = false;
    Runtime rt(host, nullptr, options);
    rt.run(R"lua(
        assert(type(engine.getEmoteVersion) == "function" and engine:getEmoteVersion() == "")
        assert(type(engine.createEmoteLayer) == "function")
        assert(type(engine.getEmoteLayer) == "function")
    )lua");
}

void test_defer_cannot_override_explicit_disallow() {
    auto host = std::make_shared<HeadlessHost>();
    RuntimeOptions options;
    options.allow_serica_provider = false;
    options.defer_serica_provider = true;
    options.enable_psb_emote = false;
    Runtime rt(host, nullptr, options);
    rt.run(R"lua(
        assert(type(engine.getEmoteVersion) == "function" and engine:getEmoteVersion() == "")
    )lua");
}

void test_enabled_provider_exposes_live_version() {
    if (!serica_compiled || !serica_available()) return;
    auto host = std::make_shared<HeadlessHost>();
    RuntimeOptions options;
    options.allow_serica_provider = true;
    options.defer_serica_provider = false;
    options.enable_psb_emote = true;
    Runtime rt(host, nullptr, options);
    rt.run(R"lua(
        assert(type(engine.getEmoteVersion) == "function")
        local ver = engine:getEmoteVersion()
        assert(type(ver) == "string" and #ver > 0, "live E-mote session must return non-empty version")
        assert(type(engine.createEmoteLayer) == "function")
        assert(type(engine.getEmoteLayer) == "function")
    )lua");
}

void test_touch_mode_inspection_skips_psb_probe() {
    std::map<std::string, std::string> files;
    files["system/first.iet"] = "[lua]\ne:include('system/init.lua')\n[/lua]\n";
    files["system/init.lua"] =
        "game = {}\n"
        "game.os = 'windows'\n"
        "local gos = game.os\n"
        "local name = 'list_' .. gos\n"
        "e:include('system/table/' .. name .. '.tbl')\n";
    files["system/table/list_windows.tbl"] = "init = {}\n";
    std::string psb_v3(44, '\0');
    psb_v3[0] = 'P';
    psb_v3[1] = 'S';
    psb_v3[2] = 'B';
    psb_v3[4] = 3;
    files["image/fg/hero.psb"] = psb_v3;

    // probe_emote=false (used by auto touch mode) must NEVER open/read PSB headers even if PSB open throws.
    TrackingResources throwing_psb(files, true);
    const auto touch_only = inspect_android_game(throwing_psb, "system/first.iet", 1, false);
    expect(throwing_psb.psb_opens.load() == 0, "probe_emote=false must perform zero PSB reads");
    expect(touch_only.can_launch, "probe_emote=false preserves can_launch");
    expect(touch_only.script_os_mode == "forced_windows", "probe_emote=false still detects forced_windows");
    expect(!touch_only.has_emote, "probe_emote=false does not claim has_emote");

    // Default probe_emote=true (used by UI nativeInspect) still probes PSB headers and reports has_emote=true.
    TrackingResources readable_psb(files, false);
    const auto full_inspect = inspect_android_game(readable_psb, "system/first.iet", 1);
    expect(readable_psb.psb_opens.load() == 1, "default full inspect probes PSB header once");
    expect(full_inspect.has_emote, "default full inspect reports has_emote=true");
    expect(full_inspect.script_os_mode == "forced_windows", "default full inspect detects forced_windows");
}
} // namespace

int main() {
    try {
        expect(!serica_explicitly_disabled(), "default non-Android Serica build is not explicitly disabled");
        test_deferred_provider_preserves_nil_visibility();
        test_disabled_provider_exposes_unavailable_stubs();
        test_defer_cannot_override_explicit_disallow();
        test_enabled_provider_exposes_live_version();
        test_touch_mode_inspection_skips_psb_probe();
        std::cout << "serica defer/disable/live Lua visibility and touch-inspect PSB short-circuit contracts passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
