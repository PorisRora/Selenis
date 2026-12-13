// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/runtime.hpp"
#include "selenis/cpu_renderer.hpp"
#include "selenis/directory_resources.hpp"
#include "selenis/native_bow_serializer.hpp"

#include <filesystem>
#include <iomanip>
#include <iostream>
#include <stdexcept>

using namespace selenis;
namespace {
using Fields = std::map<std::string,std::string>;
using Store = std::shared_ptr<IsolatedFileStore>;
void check(bool value, const char* what) {
    if (!value) throw std::runtime_error(what);
}
ScriptTag tag(std::string name, Fields params = {}) {
    return {std::move(name), std::move(params), "slot-video.iet", 7};
}
template <class F> void rejected(F fn, const char* problem) {
    try { fn(); } catch (const std::exception&) { return; }
    throw std::runtime_error(problem);
}
struct TestPlayer {
    std::shared_ptr<HeadlessHost> host = std::make_shared<HeadlessHost>();
    std::vector<EventRecord> events;
    std::vector<SaveIntent> intents;
    bool refuse_transition = false;
    unsigned transition_renders = 0;
    Runtime runtime;
    TestPlayer(const std::shared_ptr<const Resources>& media, const Store& store, bool native = true,
               bool controlled_transition = false)
        : runtime(host, media, [&] {
            RuntimeOptions cfg;
            cfg.screen_dimensions = ScreenDimensions{64, 32};
            cfg.enable_resource_video = true;
            cfg.reference_command_profile = ReferenceCommandProfile::android_arm64_rev3294;
            cfg.event_sink = [&](const EventRecord& event) { events.push_back(event); };
            cfg.story_save = [&](const SaveIntent& intent) { intents.push_back(intent); };
            if (controlled_transition) {
                cfg.transition_frame_renderer = [&](const DrawList& draw, RenderLimits limits) {
                    ++transition_renders;
                    if (refuse_transition) throw std::runtime_error("injected first transition frame failure");
                    return render_cpu(draw, limits);
                };
            }
            cfg.story_slots.emplace();
            auto& opt = *cfg.story_slots;
            opt.compatibility.parser_id = opt.compatibility.parser_version = 1;
            opt.compatibility.encoding_id = opt.compatibility.encoding_version = 1;
            opt.compatibility.resource_collection_sha1.fill(1);
            opt.compatibility.parser_configuration_sha1.fill(2);
            opt.store = store;
            opt.slot_namespace = "save";
            opt.write_native_bows = native;
            return cfg;
        }()) {
        runtime.register_program("root.iet", {tag("wait", {{"input", "1"}})});
        runtime.start_script("root.iet");
        runtime.step_script_frame(0);
    }
    void command(std::string name, Fields params = {}) { runtime.dispatch_tag(tag(std::move(name),std::move(params))); }
    void film(std::string id = "2", const char* loop = nullptr) {
        Fields params{{"id",std::move(id)},{"file","movie/opaque-silent.ogv"}};
        if (loop) params.emplace("loop",loop);
        command("video",std::move(params));
        command("flip");
    }
    void frame(unsigned time) {
        host->set_milliseconds(time);
        runtime.step_script_frame(time);
        (void)runtime.draw_list(64,32);
    }
    void until(unsigned first, unsigned last) {
        for (unsigned t=first; t<=last; t+=20) frame(t);
    }
    auto pixels() { return render_cpu(runtime.draw_list(64,32)).pixels; }
    VideoInfo video(std::string id="2") {
        auto info = runtime.video_info(id);
        check(info.has_value(),"video missing after publication");
        return *info;
    }
    void save(std::string file) {
        check(runtime.save_story(file).disposition==SlotPublishDisposition::committed,"save did not commit");
    }
};
std::string bytes(const Store& store, const char* name) {
    auto data = store->read(std::string("save/")+name);
    check(data.has_value(),"slot not visible in isolated store");
    return *data;
}
auto stage(const BowSaveArchive& archive) {
    auto* sec = archive.find_section(26);
    check(sec != nullptr,"native stage section missing");
    return decode_bow_map_string_block_vec_section(*sec);
}
void recorded(const Store& store, const char* name, const char* loop) {
    const auto cmds = stage(decode_bow_archive(bytes(store,name),"BOWS"));
    const auto& commands = cmds.at("2");
    check(commands.size()==1 && commands.front().name=="video","unexpected creation or playback-state recipe");
    const auto& p = commands.front().parameters;
    check(p.at("id")=="2" && p.at("file")=="movie/opaque-silent.ogv","wrong resource or id in the recipe");
    check(loop ? (p.size()==3 && p.at("loop")==loop) : (p.size()==2 && !p.count("loop")),"loop or cursor changed on disk");
}
void finite_reload(const std::shared_ptr<const Resources>& media, const char* loop, bool eof) {
    auto store=std::make_shared<IsolatedFileStore>();
    std::vector<unsigned char> first;
    {
        TestPlayer p(media,store);
        p.film("2",loop);
        first=p.pixels();
        check(!first.empty() && first[4*(16*64+32)]>180,"original synthetic movie is black");
        p.until(0,eof?1200:100);
        const auto original=p.video();
        check(original.media_time_us>0,"save accidentally taken at start");
        check((original.state==VideoState::completed)==eof,"wrong before-save playback state");
        p.save("finite.dat");
        recorded(store,"finite.dat",loop);
    }
    TestPlayer fresh(media,store);
    fresh.runtime.load_story("finite.dat");
    const auto replay=fresh.video();
    check(replay.state==VideoState::playing && replay.media_time_us==0,"finite movie did not restart from zero");
    check(fresh.pixels()==first,"first decoded image differs after reopening");
    fresh.until(0,1200);
    check(fresh.video().state==VideoState::completed,"restarted finite movie did not finish");
}
void loop_reload(const std::shared_ptr<const Resources>& media) {
    auto store=std::make_shared<IsolatedFileStore>(); TestPlayer p(media,store);
    p.film("2","-1");p.until(0,1100);
    auto before=p.video();check(before.completed_loops>0 && before.state!=VideoState::completed,"loop never restarted");
    p.save("loop.dat");recorded(store,"loop.dat","-1");
    p.runtime.load_story("loop.dat");
    auto after=p.video();
    check(after.handle!=before.handle && !after.completed_loops && !after.media_time_us,"loop did not create a fresh decoder");
}
void pending_finish(const std::shared_ptr<const Resources>& media) {
    auto store=std::make_shared<IsolatedFileStore>(); TestPlayer p(media,store);
    p.film("2","0");
    p.command("setonvideofinish",{{"id","2"},{"evidence","first"}});
    unsigned done=0;
    for(unsigned t=0;t<=1400;t+=20) {
        p.frame(t);
        if(p.video().state==VideoState::completed){done=t;break;}
    }
    check(done && p.events.empty(),"did not isolate Display-produced, unpumped natural EOF");
    p.save("pending.dat");
    check(p.events.empty(),"save dispatched the pending callback");
    p.frame(done+1);p.frame(done+2);
    check(p.events.size()==1 && p.events.front().parameters.at("evidence")=="first","pending completion lost or repeated");
    p.runtime.load_story("pending.dat");
    p.until(done+3,done+1400);
    check(p.video().state==VideoState::completed && p.events.size()==1,"old instance callback re-fired after BOWS replay");
}
void guarded(const std::shared_ptr<const Resources>& media) {
    auto store=std::make_shared<IsolatedFileStore>();
    TestPlayer portable(media,store,false);
    portable.film();
    rejected([&]{(void)portable.runtime.save_to_memory();},"portable slot accepted a layer movie");
    TestPlayer waiting(media,store);
    waiting.runtime.register_program("wait.iet",{
        tag("video",{{"id","2"},{"file","movie/opaque-silent.ogv"}}),tag("flip"),
        tag("wait",{{"video","2"},{"input","0"}}),tag("var",{{"name","resumed"},{"data","yes"}})
    });
    waiting.runtime.start_script("wait.iet");waiting.frame(0);
    rejected([&]{waiting.save("wait.dat");},"video wait guard was bypassed");
    check(!store->read("save/wait.dat"),"refused waiting slot wrote data");
    waiting.until(20,1400);
    check(waiting.runtime.peek_variable("resumed").has_value(),"wait did not resume after refusal");
    TestPlayer modal(media,store);
    modal.command("video",{{"file","movie/opaque-silent.ogv"}});
    check(modal.runtime.fullscreen_video_info().has_value(),"missing fullscreen modal control");
    rejected([&]{modal.save("full.dat");},"fullscreen guard was bypassed");
    check(!store->read("save/full.dat"),"refused fullscreen slot wrote data");
}
void mismatched_archive(const std::shared_ptr<const Resources>& media) {
    auto store=std::make_shared<IsolatedFileStore>(); TestPlayer p(media,store);
    p.film("1","0");p.film("2","0");
    p.save("pair.dat");
    auto archive=decode_bow_archive(bytes(store,"pair.dat"),"BOWS");
    auto commands=stage(archive);
    std::swap(commands.at("1"),commands.at("2"));
    archive.set_section(encode_bow_map_string_block_vec_section(26,commands));
    p.runtime.load_from_memory(encode_bow_archive(archive));
    check(p.video("1").handle!=p.video("2").handle,"mismatched fixture did not produce two live tracks");
    rejected([&]{p.save("wrong.dat");},"an unrelated creation command justified a video under the wrong id");
    check(!store->read("save/wrong.dat"),"mis-keyed slot was published");
}
enum class PlatformCase { rejected, strict, completed, fallback, over_budget };
void platform_rejection(PlatformCase test, std::shared_ptr<const Resources> media = {}) {
    struct Movie final : PlatformFullscreenVideo {
        VideoState result;
        explicit Movie(VideoState state) : result(state) {}
        VideoInfo info() const override {
            VideoInfo info{};
            info.state=result;
            return info;
        }
    };
    auto host = std::make_shared<HeadlessHost>();
    // A truncated EBML stream cannot be played by either backend. Simulate
    // the asynchronous Android rejection after the script has already paused.
    const auto name = media ? "movie/opaque-silent.ogv" : "movie/broken.webm";
    if (!media) media = std::make_shared<MemoryResources>(
        std::map<std::string,std::string>{{"movie/broken.webm",std::string("\x1A\x45\xDF\xA3",4)+"webm"}});
    RuntimeOptions cfg;
    cfg.reference_command_profile=ReferenceCommandProfile::android_arm64_rev3294;
    cfg.command_error_policy=test == PlatformCase::strict ? CommandErrorPolicy::strict : CommandErrorPolicy::log_and_return;
    if (test==PlatformCase::over_budget) cfg.video_decode_limits.max_rgba_bytes=8;
    cfg.story_save=[](const SaveIntent&){};
    unsigned delivered=0;
    cfg.event_sink=[&](const EventRecord&){ ++delivered; };
    cfg.enable_resource_video=true;
    cfg.screen_dimensions=ScreenDimensions{64,32};
    int opened=0;
    cfg.open_platform_fullscreen_video=[&](const auto&,auto,const auto&,auto,const auto&) {
        ++opened;
        return std::make_unique<Movie>(test == PlatformCase::completed ? VideoState::completed : VideoState::failed);
    };
    Runtime runtime(host,media,cfg);
    runtime.register_program("root.iet",{tag("wait",{{"input","1"}})});
    runtime.start_script("root.iet");
    runtime.step_script_frame(0);
    const int previous=runtime.script_status();
    runtime.dispatch_tag(tag("video",{{"file",name}}));
    check(opened==1 && runtime.fullscreen_video_info().has_value(),"platform did not suspend the caret");
    const auto tick = [&]{host->set_milliseconds(16);runtime.step_script_frame(16);};
    if (test==PlatformCase::strict || test==PlatformCase::over_budget) {
        // The protected Lua call surfaces the original message at Runtime's API.
        bool rejected_input=false;
        try { tick(); }
        catch (const std::exception& e) {
            const char* expected = test==PlatformCase::strict ? "video container open" : "video RGBA byte limit exceeded";
            rejected_input=std::string_view(e.what()).find(expected)!=std::string_view::npos;
        }
        check(rejected_input,"wrong or missing video failure");
    } else tick();
    if (test==PlatformCase::fallback) {
        check(runtime.fullscreen_video_info() && runtime.video_stats().tracks==1 && opened==1,
              "working software fallback was skipped");
        return;
    }
    check(!runtime.fullscreen_video_info() && runtime.script_status()==previous,
          "platform failure left the script suspended");
    host->set_milliseconds(32);
    runtime.step_script_frame(32);
    int found=0;
    for(const auto& d:runtime.diagnostics())found+=d.code=="fullscreen_video_unavailable";
    check(found==(test==PlatformCase::rejected ? 1 : 0) && opened==1,"wrong failure count or repeated open");
    check(delivered==0 && runtime.video_stats().tracks==0,"false event or leaked video track after return");
}
void rollback(const std::shared_ptr<const Resources>& media) {
    auto store=std::make_shared<IsolatedFileStore>(); TestPlayer p(media,store,true,true);
    p.film("2","0");p.frame(0);p.save("saved.dat");
    auto saved=bytes(store,"saved.dat");
    p.command("setonvideofinish",{{"id","2"},{"evidence","old"}});
    p.frame(100);
    auto previous=p.video();auto pixels=p.pixels();
    p.refuse_transition=true;
    rejected([&]{p.command("load",{{"file","saved.dat"},{"type","1"},{"time","100"}});},
             "renderer failure did not propagate after stage replay");
    check(p.transition_renders==1,"rollback did not exercise first transition draw after stage replay");
    check(p.video().handle==previous.handle && p.video().media_time_us==previous.media_time_us,
          "failed transition replaced prior video or reset its clock");
    check(p.runtime.video_stats().tracks==1 && p.pixels()==pixels && bytes(store,"saved.dat")==saved,
          "failed transition leaked candidate decoder, changed picture, or altered stored file");
    p.until(120,1400);
    check(p.events.size()==1 && p.events.front().parameters.at("evidence")=="old","rollback lost or duplicated original event");
}
}
int main(int argc,char** argv) {
    if(argc!=2) return 2;
    auto media=std::make_shared<ReadOnlyDirectoryResources>(std::filesystem::path(argv[1]),"movie");
    int failures=0;
    auto run=[&](const char* name, auto fn) {
        try { fn(); std::cout<<"PASS "<<name<<std::endl; }
        catch(const std::exception& e){ ++failures;std::cout<<"FAIL "<<name<<" "<<e.what()<<std::endl; }
    };
    run("finite-active-explicit-0",[&]{finite_reload(media,"0",false);});
    run("finite-active-loop-omitted",[&]{finite_reload(media,nullptr,false);});
    run("finite-completed-attached",[&]{finite_reload(media,"0",true);});
    run("loop-roundtrip",[&]{loop_reload(media);});
    run("pending-instance-finish",[&]{pending_finish(media);});
    run("wait-portable-fullscreen",[&]{guarded(media);});
    run("wrong-id-cannot-prove-recipe",[&]{mismatched_archive(media);});
    run("rollback-after-stage-replay",[&]{rollback(media);});
    run("platform-rejection-gameplay",[]{platform_rejection(PlatformCase::rejected);});
    run("platform-rejection-strict",[]{platform_rejection(PlatformCase::strict);});
    run("platform-completion",[]{platform_rejection(PlatformCase::completed);});
    run("platform-fallback",[&]{platform_rejection(PlatformCase::fallback,media);});
    run("platform-budget",[&]{platform_rejection(PlatformCase::over_budget,media);});
    return failures?1:0;
}
