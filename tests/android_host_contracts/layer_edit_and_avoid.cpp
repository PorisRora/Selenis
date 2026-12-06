// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/cpu_renderer.hpp"
#include "selenis/resources.hpp"
#include "selenis/runtime.hpp"
#include "selenis/slot_images.hpp"
#include <array>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

using namespace selenis;

namespace {
void expect(bool value, const char* why) {
    if (!value) throw std::runtime_error(why);
}

std::string make_png(unsigned w, unsigned h, std::array<unsigned char, 4> fill,
                     unsigned hole_x = 0, unsigned hole_y = 0, unsigned hole_w = 0, unsigned hole_h = 0) {
    RgbaImage img;
    img.width = w;
    img.height = h;
    img.pixels = RgbaPixels(std::size_t(w) * std::size_t(h) * 4, 0);
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            const bool in_hole = hole_w && hole_h && x >= hole_x && x < hole_x + hole_w
                && y >= hole_y && y < hole_y + hole_h;
            const auto c = in_hole ? std::array<unsigned char, 4>{0, 0, 0, 0} : fill;
            const std::size_t idx = (std::size_t(y) * w + x) * 4;
            img.pixels[idx] = c[0];
            img.pixels[idx + 1] = c[1];
            img.pixels[idx + 2] = c[2];
            img.pixels[idx + 3] = c[3];
        }
    }
    return encode_slot_png(img);
}

std::array<unsigned char, 4> sample_surface(const Runtime& rt, std::string_view id, unsigned x, unsigned y, bool pending = false) {
    const auto alias = rt.layer_surface(id, pending);
    expect(alias.has_value(), "expected surface alias on layer");
    const auto img = alias->source_owner ? alias->source_owner->sample().rgba : alias->image;
    expect(img != nullptr && x < img->width && y < img->height, "surface image bounds invalid");
    const std::size_t idx = (std::size_t(y) * img->width + x) * 4;
    return {img->pixels[idx], img->pixels[idx + 1], img->pixels[idx + 2], img->pixels[idx + 3]};
}

// Rev3294 CLayerSet::SetSurface updates CURRENT and any distinct forked NEXT.
// Regression for lyc -> lyprop (forking NEXT) -> lyedit mode="blend" -> flip.
void lyedit_blend_updates_forked_next_and_preserves_transform() {
    auto resources = std::make_shared<MemoryResources>(std::map<std::string, std::string>{
        {"base.png", make_png(32, 16, {20, 40, 80, 255}, 20, 4, 8, 8)},
        {"badge.png", make_png(8, 8, {200, 30, 50, 255})},
        {"badge2.png", make_png(8, 8, {40, 190, 60, 255})},
    });

    auto host = std::make_shared<HeadlessHost>();
    RuntimeOptions options;
    options.screen_dimensions = ScreenDimensions{64, 48};
    options.reference_command_profile = ReferenceCommandProfile::android_arm64_rev3294;
    options.story_save = [](const SaveIntent&) {};
    Runtime rt(host, resources, std::move(options));
    rt.register_program("story", {{"wait", {{"time", "1000"}, {"input", "1"}}, "story", 1}});
    rt.start_script("story");
    rt.step_script_frame(1);

    // Case A: newly created layer forked by lyprop before lyedit and first flip.
    rt.run(R"lua(
        engine:tag{"lyc", id="1.80.0", file="base.png"}
        engine:tag{"lyprop", id="1.80.0", left="10", top="24"}
        engine:tag{"lyedit", mode="blend", id="1.80.0", file="badge.png", left="20", top="4"}
        engine:tag{"flip"}
    )lua");

    const auto geom_a = rt.layer_logical_geometry("1.80.0", false);
    expect(geom_a && geom_a->left == 10 && geom_a->top == 24, "forked lyprop left/top was lost across lyedit + flip");
    const auto px_a = sample_surface(rt, "1.80.0", 22, 6, false);
    expect(px_a[0] == 200 && px_a[1] == 30 && px_a[2] == 50 && px_a[3] == 255,
           "lyedit blend onto forked NEXT layer was discarded by flip");

    const auto frame_a = render_cpu(rt.draw_list(64, 48));
    const std::size_t screen_idx = (std::size_t(24 + 6) * 64 + (10 + 22)) * 4;
    expect(frame_a.pixels[screen_idx] == 200 && frame_a.pixels[screen_idx + 1] == 30 && frame_a.pixels[screen_idx + 2] == 50,
           "rendered CPU frame missed blended badge at forked layer position");

    // Case B: already-flipped layer forked again by lyprop before in-place lyedit and second flip.
    rt.run(R"lua(
        engine:tag{"lyprop", id="1.80.0", left="14", top="28"}
        engine:tag{"lyedit", mode="blend", id="1.80.0", file="badge2.png", left="20", top="4"}
    )lua");
    // CURRENT reflects edited pixels immediately while keeping its pre-flip geometry.
    const auto px_cur = sample_surface(rt, "1.80.0", 22, 6, false);
    expect(px_cur[0] == 40 && px_cur[1] == 190 && px_cur[2] == 60 && px_cur[3] == 255,
           "in-place lyedit did not update CURRENT surface");
    const auto geom_cur = rt.layer_logical_geometry("1.80.0", false);
    expect(geom_cur && geom_cur->left == 10 && geom_cur->top == 24,
           "in-place lyedit clobbered CURRENT geometry before flip");

    // After flip, NEXT also retains the edited surface AND its forked (14, 28) geometry.
    rt.run(R"lua(engine:tag{"flip"})lua");
    const auto geom_b = rt.layer_logical_geometry("1.80.0", false);
    expect(geom_b && geom_b->left == 14 && geom_b->top == 28, "second flip lost forked geometry");
    const auto px_b = sample_surface(rt, "1.80.0", 22, 6, false);
    expect(px_b[0] == 40 && px_b[1] == 190 && px_b[2] == 60 && px_b[3] == 255,
           "second flip reverted lyedit surface on forked NEXT");
}

// Rev3294 CArtemis::SetAvoid allows draggable layers on stage and onEnterFrame
// layer tweens while s.status.avoid == 1.
void avoid_works_with_draggable_layer_and_enter_frame_tweens() {
    auto resources = std::make_shared<MemoryResources>(std::map<std::string, std::string>{
        {"paddle.png", make_png(16, 16, {10, 120, 220, 255})},
        {"cover.png", make_png(64, 48, {15, 25, 35, 255})},
    });

    auto host = std::make_shared<HeadlessHost>();
    RuntimeOptions options;
    options.screen_dimensions = ScreenDimensions{64, 48};
    options.reference_command_profile = ReferenceCommandProfile::android_arm64_rev3294;
    options.command_error_policy = CommandErrorPolicy::log_and_return;
    options.story_save = [](const SaveIntent&) {};
    Runtime rt(host, resources, std::move(options));
    rt.register_program("story", {{"wait", {{"time", "5000"}, {"input", "1"}}, "story", 1}});
    rt.start_script("story");
    rt.step_script_frame(1);

    rt.run(R"lua(
        avoid_frames = 0
        engine:tag{"lyc", id="455.0.0", file="paddle.png"}
        engine:tag{"lyprop", id="455.0.0", left="8", top="8", draggable="1"}
        engine:tag{"flip"}
        engine:tag{"avoid", file="cover.png", windowbutton="0"}
        engine:tag{"keyconfig", role="15", keys="118"}
        engine:tag{"keyconfig", role="16", keys="13,118"}
        function on_frame()
            if engine:var("s.status.avoid") == "1" then
                avoid_frames = avoid_frames + 1
                engine:tag{"lytween", id="455.0.0", param="left", from="8", to="8", time="0"}
            end
        end
        engine:setEventHandler{onEnterFrame="on_frame"}
    )lua");

    // Enter avoid via role 15 (key 118) with draggable layer visible.
    rt.report_key_press(118, true);
    host->set_milliseconds(20);
    const auto enter = rt.step_script_frame(20);
    expect(enter.stopped_by_avoid && rt.avoid_active(), "avoid failed to enter with draggable layer on stage");

    // Release key 118 and step while avoid is active (onEnterFrame runs lytween).
    rt.report_key_press(118, false);
    host->set_milliseconds(40);
    const auto mid = rt.step_script_frame(40);
    expect(mid.stopped_by_avoid && rt.avoid_active(), "avoid exited unexpectedly during onEnterFrame tween");
    rt.run("assert(avoid_frames == 1)");

    const auto cover_frame = render_cpu(rt.draw_list(64, 48));
    expect(cover_frame.pixels[0] == 15 && cover_frame.pixels[1] == 25 && cover_frame.pixels[2] == 35,
           "avoid overlay cover image was not drawn");

    // Exit avoid via role 16 (key 13).
    rt.report_key_press(13, true);
    host->set_milliseconds(60);
    (void)rt.step_script_frame(60);
    expect(!rt.avoid_active(), "avoid failed to exit on role 16 key");
    rt.report_key_press(13, false);
    expect(rt.script_status() == 1, "script wait status did not survive avoid roundtrip");
}
} // namespace

int main() {
    try {
        lyedit_blend_updates_forked_next_and_preserves_transform();
        avoid_works_with_draggable_layer_and_enter_frame_tweens();
        std::cout << "forked lyedit blend and draggable-layer avoid contracts passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
