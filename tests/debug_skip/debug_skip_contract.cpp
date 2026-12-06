// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/runtime.hpp"
#include "selenis/cpu_renderer.hpp"
#include <algorithm>
#include <iostream>
#include <stdexcept>

using namespace selenis;
namespace {
void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}
ScriptTag t(std::string name, std::map<std::string,std::string> fields={}) {
    return {std::move(name),std::move(fields),"scene",1};
}
std::string tone() {
    std::string b="RIFF";
    auto le=[&](unsigned x,unsigned width) { while(width--) {b.push_back(static_cast<char>(x & 255));x >>= 8;} };
    le(36+512,4);b+="WAVEfmt ";le(16,4);le(1,2);le(1,2);le(48000,4);le(96000,4);le(2,2);le(16,2);
    b+="data";le(512,4);for(unsigned i=0;i<256;++i)le(8192,2);return b;
}
void picture_sound_and_callback() {
    auto host=std::make_shared<HeadlessHost>();
    auto media=std::make_shared<MemoryResources>(std::map<std::string,std::string>{{"tone.wav",tone()}});
    RuntimeOptions options;
    int saves=0;options.story_save=[&](const SaveIntent&){++saves;};
    Runtime r(host,media,options);
    r.run(R"lua(
       hits=0; disk=0
       function diskEvent() disk=disk+1 end
       function done(e,...)
           assert(e==engine and select('#',...)==0)
           assert(selenis.info().debug_skip_target==0)
           hits=hits+1
           if hits==1 then e:debugSkip{index=99999} end
           return 'ignored',false
       end
       engine:setEventHandler{onDebugSkipOut='done',onSave='diskEvent',onLoad='diskEvent'}
    )lua");
    r.register_program("scene",{
        t("lyc",{{"id","1"},{"width","10"},{"height","10"},{"color","fe2547"}}),
        t("seplay",{{"id","sound"},{"file","tone.wav"},{"loop","1"},{"buffer","0"}}),
        t("wait",{{"time","999"},{"input","1"}}),
        t("wait",{{"time","999"}}),
        t("stop"),
        t("var",{{"name","after"},{"data","yes"}})
    });
    r.start_script("scene");r.run("engine:debugSkip{index=4}");
    for(unsigned now=1;now<6 && r.script_position().index<4;++now)r.step_script_frame(now);
    check(r.script_position().index==4 && !r.peek_variable("after"),"callback did not end Execute at timed target");
    r.run("assert(hits==1 and disk==0 and selenis.info().debug_skip_target==99999)");
    auto image=render_cpu(r.draw_list(10,10));
    check(image.pixels.size()==400 && image.pixels[0]==254 && image.pixels[1]==37 && image.pixels[2]==71 && image.pixels[3]==255,"Section 26 did not publish expected RGBA");
    check(r.audio_handle("sound").has_value(),"Section 53 failed to reconstruct looping audio");
    auto mix=r.audio_mix(12);
    check(std::any_of(mix.stereo.begin(),mix.stereo.end(),[](auto sample){return sample!=0;}),"restored sound emitted only silence");
    r.step_script_frame(10);
    check(r.script_position().index==5 && r.script_status()==3 && !r.peek_variable("after"),"99999 did not stop at first stop");
    r.run("assert(hits==2 and disk==0 and selenis.info().debug_skip_target==0)");
    check(saves==0,"debug completion dispatched disk save intent");
}
void missing_target_and_error_handler() {
    Runtime r(std::make_shared<HeadlessHost>());
    r.run(R"lua(
        calls=0
        function broken(e) calls=calls+1; error('log-jump sentinel') end
        engine:setEventHandler{onDebugSkipOut='broken'}
    )lua");
    r.register_program("tail",{t("wait",{{"time","5"}}),t("var",{{"name","past"},{"data","y"}})});
    r.start_script("tail");r.run("engine:debugSkip{index=99999}");
    r.step_script_frame(1);
    check(r.script_status()==15 && r.peek_variable("past").has_value(),"out-of-file target turned EOF into completion");
    r.run("assert(calls==0 and selenis.info().debug_skip_target==99999)");
    r.start_script("tail");r.run("engine:debugSkip{index=1}");r.step_script_frame(2);
    r.run("assert(calls==1 and selenis.info().debug_skip_target==0)");
    r.start_script("tail");r.run("engine:debugSkip{index=1}");r.step_script_frame(3);
    r.run("assert(calls==1)");
    check(!r.peek_variable("past") || r.script_position().index==1,"ordinary command ran after failed callback");
}
}
int main() {
    try {picture_sound_and_callback();missing_target_and_error_handler();std::cout<<"wait-boundaries, restored picture and PCM, handler removal, EOF and rearming passed\n";}
    catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
