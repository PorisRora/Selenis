// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/runtime.hpp"
#include "selenis/cpu_renderer.hpp"
#include "selenis/slot_images.hpp"
#include <map>

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace selenis;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

SceneNode node(int z, double x, bool solid = false) {
    SceneNode n;
    n.properties.z = z;
    n.properties.transform.tx = x;
    if (solid) {
        n.kind = SceneNodeKind::solid;
        n.bounds = {0,0,2,2};
    }
    return n;
}

// Deliberately use only the public per-parent query as the independent
// reference. Creation IDs, placement order and sibling sort order all differ.
void check_order(const Scene& scene) {
    struct Leaf { SceneNodeId id; bool visible; double x; };
    std::vector<Leaf> expected;
    const auto walk = [&](auto&& self, SceneNodeId parent, double x, bool shown) -> void {
        for (auto id : scene.children(parent)) {
            const auto child = scene.node(id);
            const auto& p = child.properties;
            const bool enabled = shown && p.visible && p.transform_active;
            const auto left = x + p.transform.tx;
            if (child.kind == SceneNodeKind::solid) expected.push_back({id,enabled,left});
            self(self, id, left, enabled);
        }
    };
    walk(walk, scene_root, 0, true);
    auto geometry = scene.drawable_geometry();
    auto list = scene.flatten(128, 16, {0,0,0,0});
    check(geometry.size() == expected.size(), "geometry lost hidden leaves");
    std::size_t visible = 0;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const auto& e = expected[i];
        check(geometry[i].id == e.id && geometry[i].visible == e.visible &&
              geometry[i].quad.transform.tx == e.x, "geometry order or ancestry changed");
        if (e.visible) {
            check(visible < list.commands.size() && list.commands[visible].transform.tx == e.x,
                  "displayed the wrong sibling or transform");
            ++visible;
        }
    }
    check(visible == list.commands.size(), "hidden subtree was submitted");
}

void retained_animation() {
    const auto png = [](std::uint8_t red) {
        RgbaImage image;
        image.width = image.height = 4;
        image.pixels = RgbaPixels(4 * 4 * 4, 255);
        for (std::size_t i = 0; i < image.pixels.size(); i += 4) image.pixels[i] = red;
        return encode_slot_png(image);
    };
    auto files = std::make_shared<MemoryResources>(
        std::map<std::string,std::string>{{"one.png", png(44)}, {"two.png", png(233)}});
    auto host = std::make_shared<HeadlessHost>();
    RuntimeOptions opt;
    opt.screen_dimensions = ScreenDimensions{96,48};
    opt.reference_command_profile = ReferenceCommandProfile::android_arm64_rev3294;
    Runtime game(host, files, opt);
    game.register_program("clock", {{"wait", {{"time","20000"},{"input","0"}}, "clock", 1}});
    game.start_script("clock");
    unsigned tick = 0;
    const auto frame = [&] {
        const unsigned now = 1 + 1000 * tick++ / 60;
        host->set_milliseconds(now);
        InputSnapshot input;
        input.frame_number = tick;
        host->set_input(input);
        game.advance_input_frame(now);
        game.step_script_frame(now);
        game.prepare_text();
        return game.draw_list(96,48);
    };
    (void)frame();
    game.run(R"lua(
        local e = engine
        e:tag{"anime",id="3.4",mode="init",file="one.png",loop="-1"}
        e:tag{"anime",id="3.4",mode="add",time="125",file="two.png"}
        e:tag{"anime",id="3.4",mode="end",time="250"}
        e:tag{"flip"}
        assert(selenis.info().owned_anime_objects == 0)
    )lua");
    const auto actor = game.layer_property_view("3.4");
    check(actor && actor->animation_state(), "no layer-owned animation");
    unsigned transitions = 0, previous = 0;
    for (int i = 0; i < 60; ++i) {
        auto output = frame();
        check(output.commands.size() == 1 && output.commands[0].image, "animation frame missing");
        auto red = output.commands[0].image->pixels[0];
        check(red == 44 || red == 233, "unexpected animation image");
        if (previous && red != previous) ++transitions;
        previous = red;
    }
    check(transitions >= 7 && transitions <= 8, "animation clock missed a frame");
    game.run(R"lua(
        engine:tag{"lydel",id="3"}
        engine:tag{"flip"}
        assert(selenis.info().owned_anime_objects == 0)
    )lua");
    check(frame().commands.empty(), "removed animation is still displayed");
}

void hierarchy() {
    Scene scene;
    check_order(scene);
    for (unsigned n = 1; n <= 8; ++n) {
        const unsigned id = n * 100;
        scene.create(id, node(int(n % 3), n));
        scene.create(id+6, node(-1, 3), id);
        scene.create(id+5, node(2, 7), id+6);
        for (unsigned j = 0; j < 7; ++j)
            scene.create(id+20-j, node(int((j+3)%4), n*10+j, true),
                         j%3 == 0 ? id : j%3 == 1 ? id+6 : id+5);
    }
    check_order(scene);
    Scene prior;
    prior.copy_from(scene, SceneRenderStateCopy::shared);
    auto a = scene.node(106), b = scene.node(400);
    a.properties.visible = false;
    b.properties.z = -9;
    auto update = scene.stage_updates({{106,a},{400,b}});
    check_order(scene);
    check(scene.can_commit_edit(update), "query invalidated edit");
    check(scene.commit_edit(std::move(update)), "edit failed");
    check_order(scene);
    scene.reparent(505, 106);
    check_order(scene);
    scene.reparent(505, 200);
    scene.remove(606);
    check_order(scene);
    check_order(prior);
    auto old = render_cpu(scene.flatten(128, 16, {0,0,0,0})).pixels;
    bool rejected = false;
    try { scene.reparent(100, 105); }
    catch (const std::exception&) { rejected = true; }
    check(rejected && old == render_cpu(scene.flatten(128, 16, {0,0,0,0})).pixels,
          "failed reparent touched visible output");
    check_order(scene);
}

DrawQuad quad(double x) {
    DrawQuad q;
    q.bounds = {0,0,1,1};
    q.transform.tx = x;
    return q;
}
void interleaved() {
    Scene scene;
    scene.create(1, node(1,5));
    scene.create(9, node(9,7,true),1);
    scene.create(3, node(0,1,true),1);
    auto external = std::make_shared<Scene>();
    external->create(22, node(1,4,true));
    SceneContent contents{{1,{quad(2),quad(7)}}};
    SceneAttachment first, second;
    first.scene = second.scene = external;
    first.transform.tx = 9;
    first.command_index = 1;
    second.transform.tx = 15;
    second.command_index = 1;
    SceneAttachments list{{1,{first, second}}};
    const auto draw = scene.flatten(64,16,{0,0,0,0},contents,{quad(30)},list);
    const std::vector<double> left{7,18,24,12,6,12,30};
    check(draw.commands.size() == left.size(), "interleaving lost a command");
    for (std::size_t i = 0; i < left.size(); ++i)
        check(draw.commands[i].transform.tx == left[i], "unstable attachment order");
    auto pixels = render_cpu(draw).pixels;
    list[1][0].command_index = 3;
    bool failed = false;
    try { (void)scene.flatten(64,16,{0,0,0,0},contents,{quad(30)},list); }
    catch (const std::invalid_argument&) { failed = true; }
    check(failed, "invalid attachment index accepted");
    list[1][0].command_index = 1;
    check(pixels == render_cpu(scene.flatten(64,16,{0,0,0,0},contents,{quad(30)},list)).pixels,
          "interleaving changed on retry");
}

// Scrolling a bound backlog changes its display position without changing
// the shader roster. Keep the first draw alive across append and rebind.
void unshaded_backlog() {
    auto atlas = std::make_shared<RgbaImage>();
    atlas->width = atlas->height = 3;
    atlas->pixels.assign(36, 255);
    RuntimeOptions opts;
    opts.screen_dimensions = ScreenDimensions{20,10};
    opts.text_geometry = {20,10,0,{}};
    opts.story_save = [](const SaveIntent&) {};
    opts.text_font = [atlas](char32_t code, const FontStyle&) {
        return FontLayoutGlyph{FontGlyph{atlas,0,0,4,{0,0,code == U'Z' ? 3 : 1,3}},false,8};
    };
    Runtime game(std::make_shared<HeadlessHost>(), std::make_shared<MemoryResources>(), opts);
    game.register_program("log", {{"wait", {{"time","1000"},{"input","0"}}, "log", 1}});
    game.start_script("log");
    game.step_script_frame(1);
    game.run(R"lua(
        engine:tag{"backlog",allow=1,includefont=1}
        engine:tag{"writebacklog",mode=1}
        engine:tag{"font",size=8,left=0,top=0,width=20,height=10,stack=0}
        for _,line in ipairs({"A","B"}) do
            engine:tag{"print",data=line}
            engine:tag{"rp"}
        end
        engine:tag{"backloglayer",id="4",set_margin_top=1,set_margin_middle=2,set_margin_bottom=1}
        engine:tag{"backloglayer",bind=1}
    )lua");
    game.scroll_backlog(100);
    const auto first = game.draw_list(20,10);
    const auto before = render_cpu(first).pixels;
    const unsigned probe = (1*20+2)*4;
    check(before[probe] == 0, "first line has the wrong width");
    game.run("engine:tag{'print',data='Z'};engine:tag{'rp'}");
    game.scroll_backlog(-100);
    const auto last = render_cpu(game.draw_list(20,10)).pixels;
    check(last[probe] == 255, "unshaded log did not scroll to the new page");
    check(before == render_cpu(first).pixels, "scroll changed the retained frame");
    game.scroll_backlog(100);
    check(before == render_cpu(game.draw_list(20,10)).pixels, "reverse scroll changed the first page");
}

void overlapping_input() {
    auto host = std::make_shared<HeadlessHost>();
    std::vector<std::string> observed;
    RuntimeOptions options;
    options.screen_dimensions = ScreenDimensions{96,48};
    options.reference_command_profile = ReferenceCommandProfile::android_arm64_rev3294;
    options.event_sink = [&](const EventRecord& event) {
        if (event.name == "lyevent" && event.parameters.at("type") == "click")
            observed.push_back(event.parameters.at("id"));
    };
    Runtime game(host, std::make_shared<MemoryResources>(), options);
    game.register_program("order", {{"wait", {{"input","0"},{"time","20000"}}, "order", 1}});
    game.start_script("order");
    const auto frame = [&](unsigned ms, bool click) {
        host->set_milliseconds(ms);
        InputSnapshot input;
        input.frame_number = ms;
        input.raw_mouse = {2,2};
        input.mouse = {2,2};
        input.keys[1].decide = click;
        host->set_input(input);
        game.advance_input_frame(ms);
        game.step_script_frame(ms);
        (void)game.draw_list(96,48);
    };
    frame(1,false);
    game.run(R"lua(
        for _,k in ipairs({"2.1","1.8.1","2.10.3","10","1.8.2","2.10.1"}) do
            engine:tag{"lyc",id=k,width="5",height="5",color="3366CC"}
            engine:tag{"lyevent",id=k,type="click",mode="init",penetration="1"}
        end
        engine:tag{"flip"}
    )lua");
    frame(2,false);
    frame(3,true);
    const std::vector<std::string> expected{"10","2.10.3","2.10.1","2.1","1.8.2","1.8.1"};
    check(observed == expected,"hit testing must visit high siblings first");
    game.run(R"lua(
        engine:tag{"lyevent",id="2.10",type="click",mode="disable"}
        engine:tag{"lydel",id="1.8.2"}
        engine:tag{"flip"}
    )lua");
    observed.clear();
    frame(4,false);
    frame(5,true);
    check(observed == std::vector<std::string>{"10","2.1","1.8.1"},
          "group disable or removal left a stale hit");
}
}

int main() {
    try {
        hierarchy();
        retained_animation();
        interleaved();
        overlapping_input();
        unshaded_backlog();
        std::cout << "scene order, hidden subtrees, attachments, failed reparent, hit order passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
