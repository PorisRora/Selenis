// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/owned_text.hpp"
#include "selenis/cpu_renderer.hpp"

#include <cfenv>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace selenis;
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
template<class Error, class F> void rejects(F fn, const char* message) {
    try { fn(); } catch (const Error&) { return; }
    throw std::runtime_error(message);
}
void clock_and_display() {
    OwnedTextTimeline text;
    const auto owner = text.message_owner("");
    auto pixels = std::make_shared<RgbaImage>();
    pixels->width = 2;
    pixels->height = 1;
    pixels->pixels = {255,0,0,255,0,255,0,255};
    PreparedTextGlyph a{{pixels, 0, 0, 1, {0,0,1,1}}, {1,0}, {}, Sampling::nearest, 1};
    auto b = a;
    b.pen.x = 3;
    b.glyph.source.x = 1;
    text.append_prepared_block({{a,b}});
    text.prepare();
    auto read = [&] { return render_cpu(text.owner_draw_list(owner, 8, 2)); };
    const auto first = read();
    check(first.pixels[4] == 255 && first.pixels[13] == 255, "initial glyph placement");
    unsigned admissions = 0;
    auto ready = [&] {
        text.recheck_display_ready([&](std::size_t used) {
            check(used > 0, "display lost retained budget");
            ++admissions;
        });
    };
    for (unsigned i = 1; i <= 120; ++i) {
        text.advance(i);
        ready();
        check(read().pixels == first.pixels, "stationary text changed");
    }
    check(admissions == 120, "Ready admission was skipped");
    rejects<std::invalid_argument>([&] { text.advance(119); }, "decreasing clock accepted");
    rejects<std::length_error>([&] {
        text.recheck_display_ready([](std::size_t) { throw std::length_error("injected"); });
    }, "failed Ready swallowed");
    check(text.snapshot().clock == 120 && first.pixels == read().pixels, "failed Ready published");
    const auto factory = text.property_factory();
    const auto glyph = text.owner_glyph_children(owner,0).ordinary->property(false);
    // The public append API copies the supplied atlas. Ready must keep
    // reading the owned image even after the caller changes the original.
    check(glyph.snapshot().node.image.get() != pixels.get(), "caller owns a published text image");
    pixels->width = 0;
    text.advance(120);
    ready();
    check(admissions == 121 && first.pixels == read().pixels, "borrowed external atlas");
    pixels->width = 2;
    auto copy = factory->stage_rollback();
    auto changed = glyph.snapshot();
    changed.node.properties.opacity = 0.0;
    auto edit = factory->prepare({{glyph,changed}});
    check(factory->commit(std::move(edit)), "edit refused");
    text.advance(121);
    ready();
    const auto changed_pixels = read();
    check(!changed_pixels.pixels[7] && changed_pixels.pixels[13] == 255, "stale glyph after property change");
    factory->rollback(std::move(copy));
    text.advance(122);
    ready();
    check(read().pixels == first.pixels, "stale glyph after rollback");
    auto undo = text.stage_rollback();
    text.assign_tweens({{-1, 10, 0, TextAlphaDirection::from_offset}}, true);
    text.advance(123);
    check(read().pixels != first.pixels, "active tween skipped");
    check(text.rollback(std::move(undo)), "timeline rollback was refused");
    check(text.snapshot().clock == 122 && read().pixels == first.pixels, "stale glyph after timeline rollback");
    if (std::fesetround(FE_DOWNWARD) == 0) {
        text.advance(124);
        ready();
        check(std::fesetround(FE_TONEAREST) == 0, "could not restore rounding mode");
    }
    text.advance(130);
    ready();
    check(first.pixels == read().pixels, "rounding-mode change polluted normal display");
}
}
int main() {
    try {
        clock_and_display();
        std::cout << "Clock-only advance, Ready admission, glyph changes, rollback and tween passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
