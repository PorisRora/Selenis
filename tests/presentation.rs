// SPDX-License-Identifier: GPL-3.0-or-later
//! Real EGL and optional dynamic-provider checks. Uses only in-memory saves.
#![cfg(all(target_os = "linux", feature = "gles"))]
#[allow(dead_code)]
#[path = "../../Serica-Rust/tools/reference/gles_egl.rs"]
mod egl;
use selenis_android::{
    content::Resources,
    gpu::Renderer,
    host::{EngineHost, HostOptions, Motion},
    model::Provider,
    runtime::{Affine, Arg, Bitmap, Blend, Draw, Emote, Frame, Host, Rect, Source, Transition},
    session::Viewport,
};
use std::{path::PathBuf, sync::Arc};
fn panel(id: &str, source: Source, w: u32, h: u32) -> Draw {
    Draw {
        id: id.into(),
        source,
        transform: Affine::default(),
        bounds: Rect {
            x: 0.,
            y: 0.,
            width: w as f32,
            height: h as f32,
        },
        crop: None,
        clip: None,
        opacity: 1.,
        tint: 0xffffff,
        blend: Blend::Normal,
        grayscale: false,
        negative: false,
        mask: None,
        mask_step: 0,
        mask_vague: -1,
        shader: None,
        shader_id: None,
        shader_parameters: None,
        shader_textures: None,
    }
}
fn frame(draw: Draw, w: u32, h: u32) -> Frame {
    Frame {
        width: w,
        height: h,
        number: 1,
        time_ms: 0,
        revision: 1,
        layers: vec![Arc::new(draw)].into(),
        transition: None,
    }
}
#[test]
#[ignore = "needs a surfaceless EGL implementation"]
fn retained_capture_transition_and_shader_reset() {
    let _egl = egl::Offscreen::open(None).unwrap();
    let fragment=b"precision highp float; varying highp vec2 resultCoord1; uniform sampler2D textureFore; uniform vec3 wash; void main(){gl_FragColor=vec4(texture2D(textureFore,resultCoord1).rgb*wash,1.);}";
    let mount = Resources::from_memory([("layer.glsl", fragment.as_slice())]).unwrap();
    let host = EngineHost::new(Arc::new(mount), Default::default());
    let mut painter = unsafe { Renderer::attach(4, 4) }.unwrap();
    let v = Viewport::new([4, 4], [4, 4], false).unwrap();
    let mut f = frame(panel("0", Source::Solid(0xff0000), 4, 4), 4, 4);
    painter.draw(&host, &f, v).unwrap();
    assert!(host.screenshot().unwrap().is_none());
    painter.commit(&host).unwrap();
    for _ in 0..60 {
        painter.draw(&host, &f, v).unwrap();
        painter.commit(&host).unwrap();
    }
    assert_eq!(painter.stats().scene_passes, 1);
    assert_eq!(painter.stats().swaps, 61);
    let previous = f.layers.clone();
    f.layers = vec![Arc::new(panel("1", Source::Solid(0x0000ff), 4, 4))].into();
    f.transition = Some(Transition {
        previous,
        progress: 0.5,
        vague: 0,
        rule: None,
    });
    painter.draw(&host, &f, v).unwrap();
    assert_eq!(
        &host.screenshot().unwrap().unwrap().rgba[0..4],
        &[255, 0, 0, 255]
    );
    painter.commit(&host).unwrap();
    assert_eq!(
        &host.screenshot().unwrap().unwrap().rgba[0..4],
        &[128, 0, 128, 255]
    );
    let mut shader = panel("2", Source::Solid(0xffffff), 4, 4);
    shader.shader = Some("layer.glsl".into());
    shader.shader_parameters = Some(vec![("wash".into(), vec![0., 1., 0.])].into());
    let mut p = frame(shader.clone(), 4, 4);
    painter.draw(&host, &p, v).unwrap();
    painter.commit(&host).unwrap();
    assert_eq!(
        &host.screenshot().unwrap().unwrap().rgba[..4],
        &[0, 255, 0, 255]
    );
    shader.shader_parameters = None;
    p.layers = vec![Arc::new(shader)].into();
    painter.draw(&host, &p, v).unwrap();
    painter.commit(&host).unwrap();
    assert_eq!(
        &host.screenshot().unwrap().unwrap().rgba[..4],
        &[0, 0, 0, 255]
    );
    let source = Source::Pixels(Arc::new(Bitmap {
        width: 4,
        height: 4,
        rgba: vec![240; 3].into(),
    }));
    assert!(painter
        .draw(&host, &frame(panel("x", source, 4, 4), 4, 4), v)
        .is_err());
    assert_eq!(
        &host.screenshot().unwrap().unwrap().rgba[..4],
        &[0, 0, 0, 255]
    );
    host.detach_graphics().unwrap();
    assert!(host.screenshot().unwrap().is_none());
}
#[test]
#[ignore = "needs SERICA_LIBRARY and SERICA_MODEL from local QA"]
fn external_provider_clone_rollback_and_context_recreation() {
    let model = PathBuf::from(std::env::var_os("SERICA_MODEL").unwrap());
    let lib = PathBuf::from(std::env::var_os("SERICA_LIBRARY").unwrap());
    let provider = unsafe { Provider::load(&lib) }.unwrap();
    assert!(provider.has_gles());
    let mount = Resources::from_memory([("actor.psb", std::fs::read(model).unwrap())]).unwrap();
    let cfg = HostOptions {
        motion: Motion::Enabled(provider),
        ..Default::default()
    };
    let host = EngineHost::new(Arc::new(mount), cfg);
    let (w, h) = (960, 720);
    let request = Emote {
        id: 111,
        files: vec!["actor.psb".into()],
        width: w,
        height: h,
        progress: true,
    };
    host.create_emote(&request).unwrap();
    assert!(host.create_emote(&request).is_err());
    host.emote_call(111, "progress", &[Arg::Number(0.)])
        .unwrap();
    let state = host.capture_emote(111).unwrap();
    assert!(host.restore_emote(111, &state[..state.len() / 2]).is_err());
    assert_eq!(state, host.capture_emote(111).unwrap());
    host.emote_call(111, "clone", &[Arg::Actor(112)]).unwrap();
    host.emote_call(112, "hide", &[]).unwrap();
    assert_eq!(
        host.emote_call(112, "isHidden", &[]).unwrap(),
        [Arg::Bool(true)]
    );
    assert_eq!(
        host.emote_call(111, "isHidden", &[]).unwrap(),
        [Arg::Bool(false)]
    );
    host.emote_call(111, "assignState", &[Arg::Actor(112)])
        .unwrap();
    host.restore_emote(111, &state).unwrap();
    host.drop_emote(112);
    let f = frame(panel("actor", Source::Emote(111), w, h), w, h);
    let mut baseline = None::<Arc<Bitmap>>;
    for cycle in 0..2 {
        let _egl = egl::Offscreen::open(None).unwrap();
        let mut painter = unsafe { Renderer::attach(w, h) }.unwrap();
        let view = Viewport::new([w, h], [4, 4], false).unwrap();
        for _ in 0..3 {
            painter.draw(&host, &f, view).unwrap();
            painter.commit(&host).unwrap();
        }
        let frame = host.screenshot().unwrap().unwrap();
        assert!(frame
            .rgba
            .as_chunks::<4>()
            .0
            .iter()
            .any(|p| p[..3] != [0, 0, 0]));
        if let Some(b) = baseline.as_ref() {
            assert!(frame.rgba == b.rgba)
        }
        baseline = Some(frame);
        let stats = host.actors().unwrap().counters(111).unwrap();
        eprintln!("actor GPU counters {stats:?}");
        assert_eq!(stats.frames, 3);
        assert_eq!(stats.layout_uploads, 1);
        assert_eq!(stats.cpu_frames, 0);

        let mut cover = panel("panel", Source::Solid(0x123456), w, h);
        let mut menu = f.clone();
        menu.layers = vec![f.layers[0].clone(), Arc::new(cover.clone())].into();
        let draws = painter.stats().actor_passes;
        painter.draw(&host, &menu, view).unwrap();
        painter.commit(&host).unwrap();
        host.emote_call(111, "progress", &[Arg::Number(1.)])
            .unwrap();
        painter.draw(&host, &menu, view).unwrap();
        painter.commit(&host).unwrap();
        assert_eq!(painter.stats().actor_passes, draws);
        let sheet = host.screenshot().unwrap().unwrap();
        assert!(sheet
            .rgba
            .as_chunks::<4>()
            .0
            .iter()
            .all(|p| p[..3] == [0x12, 0x34, 0x56]));
        cover.opacity = 0.75;
        menu.layers = vec![f.layers[0].clone(), Arc::new(cover)].into();
        painter.draw(&host, &menu, view).unwrap();
        painter.commit(&host).unwrap();
        assert_eq!(painter.stats().actor_passes, draws + 1);
        host.restore_emote(111, &state).unwrap();
        painter.draw(&host, &f, view).unwrap();
        painter.commit(&host).unwrap();
        assert!(host.screenshot().unwrap().unwrap().rgba == baseline.as_ref().unwrap().rgba);

        if cycle == 1 {
            // A failed warm reconstruction must leave the original actor and
            // all its GL inputs intact. A later successful one may reuse them.
            let req = Emote {
                id: 113,
                ..request.clone()
            };
            host.create_emote(&req).unwrap();
            assert!(host.restore_emote(113, &state[..state.len() / 2]).is_err());
            host.drop_emote(113);
            painter.draw(&host, &f, view).unwrap();
            painter.commit(&host).unwrap();
            assert!(host.screenshot().unwrap().unwrap().rgba == baseline.as_ref().unwrap().rgba);
            for (new_id, retire_first) in [(113, false), (114, true)] {
                let req = Emote {
                    id: new_id,
                    ..request.clone()
                };
                host.create_emote(&req).unwrap();
                host.restore_emote(new_id, &state).unwrap();
                if retire_first {
                    host.drop_emote(111);
                }
                let mut next = f.clone();
                next.layers =
                    vec![Arc::new(panel("replacement", Source::Emote(new_id), w, h))].into();
                painter.draw(&host, &next, view).unwrap();
                painter.commit(&host).unwrap();
                assert!(
                    host.screenshot().unwrap().unwrap().rgba == baseline.as_ref().unwrap().rgba
                );
                let counters = host.actors().unwrap().counters(new_id).unwrap();
                assert_eq!(counters.atlas_uploads, 0);
                assert_eq!(counters.cpu_frames, 0);
                host.drop_emote(new_id);
            }
        }
        host.detach_graphics().unwrap();
    }
    host.drop_emote(111);
    assert!(host.capture_emote(111).is_err());
}

#[test]
#[ignore = "needs a surfaceless EGL implementation"]
fn hlsl_slots_packed_weights_and_overwrite_are_local_to_one_draw() {
    fn png(color: [u8; 4]) -> Vec<u8> {
        let mut bytes = Vec::new();
        let mut encoder = png::Encoder::new(&mut bytes, 1, 1);
        encoder.set_color(png::ColorType::Rgba);
        encoder
            .write_header()
            .unwrap()
            .write_image_data(&color)
            .unwrap();
        bytes
    }
    let _egl = egl::Offscreen::open(None).unwrap();
    let fragment = br#"
        cbuffer Kernel : register(b0) { float4 kernel[2]; };
        SamplerState sharedFilter : register(s0);
        Texture2D textureFore : register(t7);
        Texture2D textureMask : register(t2);
        Texture2D paint : register(t0);
        float4 main(float2 uv:TEXCOORD1):SV_Target {
            float4 f = textureFore.Sample(sharedFilter,uv);
            float4 m = textureMask.Sample(sharedFilter,uv);
            float4 u = paint.Sample(sharedFilter,uv);
            return float4(f.r*kernel[0][0],u.g*kernel[1][3],m.a,1);
        }
    "#;
    let replace = br#"
        texture textureFore;
        sampler src = sampler_state {Texture=<textureFore>;};
        void v(float4 p:POSITION, float2 tex:TEXCOORD1, out float4 q:POSITION, out float2 uv:TEXCOORD1) {
            q=p; uv=tex;
        }
        float4 p(float2 uv:TEXCOORD1):COLOR {return tex2D(src,uv);}
        technique fx {pass pass0 {
            VertexShader=compile vs_2_0 v();
            PixelShader=compile ps_3_0 p();
            AlphaBlendEnable=false;
        }}
    "#;
    let resources = Resources::from_memory([
        ("combine.hlsl", fragment.to_vec()),
        ("replace.hlsl", replace.to_vec()),
        ("a.png", png([146, 29, 55, 64])),
        ("b.png", png([17, 203, 11, 255])),
        ("m.png", png([0, 0, 0, 71])),
    ])
    .unwrap();
    let host = EngineHost::new(Arc::new(resources), Default::default());
    let vp = Viewport::new([4, 4], [4, 4], false).unwrap();
    let mut renderer = unsafe { Renderer::attach(4, 4) }.unwrap();
    let mut first = panel("1", Source::Image("a.png".into()), 4, 4);
    first.shader = Some("combine.hlsl".into());
    first.mask = Some("m.png".into());
    first.shader_textures = Some(vec![("paint".into(), "b.png".into())].into());
    first.shader_parameters =
        Some(vec![("kernel".into(), vec![1., 0., 0., 0., 0., 0., 0., 1.])].into());
    let mut replace = panel("2", Source::Image("a.png".into()), 4, 4);
    replace.shader = Some("replace.hlsl".into());
    replace.clip = Some(Rect {
        x: 1.,
        y: 0.,
        width: 2.,
        height: 4.,
    });
    replace.blend = Blend::Add;
    let mut last = panel("3", Source::Solid(0xff0000), 4, 4);
    last.opacity = 0.5;
    last.clip = Some(Rect {
        x: 2.,
        y: 0.,
        width: 2.,
        height: 4.,
    });
    let mut scene = frame(first.clone(), 4, 4);
    scene.layers = vec![Arc::new(first.clone()), Arc::new(replace), Arc::new(last)].into();
    renderer.draw(&host, &scene, vp).unwrap();
    renderer.commit(&host).unwrap();
    let pixels = host.screenshot().unwrap().unwrap();
    assert_eq!(pixels.rgba.len(), 64);
    for row in pixels.rgba.as_chunks::<16>().0 {
        assert_eq!(&row[..8], &[146, 203, 71, 255, 146, 29, 55, 64]);
        // The final ordinary layer blends again, preserving the target alpha.
        for (actual, expected) in row[8..].iter().zip([201u8, 15, 28, 64, 201, 102, 36, 255]) {
            assert!(actual.abs_diff(expected) <= 1, "{row:?}");
        }
    }
    first.mask = None;
    first.shader_parameters = None;
    renderer.draw(&host, &frame(first, 4, 4), vp).unwrap();
    renderer.commit(&host).unwrap();
    let new = host.screenshot().unwrap().unwrap();
    assert_eq!(new.rgba.as_ref(), [0, 0, 255, 255].repeat(16));
    assert!(host.drain_log().unwrap().is_empty());
    host.detach_graphics().unwrap();
}

/// Read only top-level fragment files explicitly selected for this run.
/// One aggregate failure retains the full list of compiler diagnostics.
#[test]
#[ignore = "opt-in per-format shader directory, requires EGL"]
fn mounted_fragment_programs() {
    let root = PathBuf::from(std::env::var_os("SELENIS_SHADERS").unwrap());
    let mut inputs = Vec::new();
    for entry in std::fs::read_dir(root).unwrap() {
        let p = entry.unwrap().path();
        if p.is_symlink()
            || !p.is_file()
            || !matches!(
                p.extension().and_then(|s| s.to_str()),
                Some("glsl" | "hlsl")
            )
        {
            continue;
        }
        assert!(p.metadata().unwrap().len() <= 256 << 10);
        inputs.push((
            p.file_name().unwrap().to_str().unwrap().to_owned(),
            std::fs::read(&p).unwrap(),
        ));
    }
    inputs.sort_by(|a, b| a.0.cmp(&b.0));
    assert!(!inputs.is_empty());
    let _egl = egl::Offscreen::open(None).unwrap();
    let names: Vec<_> = inputs.iter().map(|(n, _)| n.clone()).collect();
    let host = EngineHost::new(
        Arc::new(Resources::from_memory(inputs).unwrap()),
        Default::default(),
    );
    let mut painter = unsafe { Renderer::attach(4, 4) }.unwrap();
    let vp = Viewport::new([4, 4], [4, 4], false).unwrap();
    let mut bad = vec![];
    for name in &names {
        let mut d = panel("layer", Source::Solid(0xffffff), 4, 4);
        d.shader = Some(name.as_str().into());
        let f = frame(d, 4, 4);
        let r = painter
            .draw(&host, &f, vp)
            .and_then(|_| painter.commit(&host));
        let diag = host.drain_log().unwrap();
        if r.is_err() || !diag.is_empty() {
            eprintln!("rejected {name} {r:?} {diag:?}");
            bad.push(name.clone())
        }
    }
    eprintln!(
        "accepted {} of {} in the isolated directory",
        names.len() - bad.len(),
        names.len()
    );
    assert!(bad.is_empty(), "rejected {bad:?}");
}

/// A call and result-count check through the real Lua bridge and the dynamic ABI.
/// A successful call does not attest every possible argument or motion branch.
#[test]
#[ignore = "needs SERICA_LIBRARY and SERICA_MODEL from local QA"]
fn external_player_method_surface() {
    use selenis_android::{
        content::SaveStore,
        runtime::{Options, Runtime},
    };
    let _ctx = egl::Offscreen::open(None).unwrap();
    let provider =
        unsafe { Provider::load(&PathBuf::from(std::env::var_os("SERICA_LIBRARY").unwrap())) }
            .unwrap();
    let model = std::fs::read(std::env::var_os("SERICA_MODEL").unwrap()).unwrap();
    let mount = Arc::new(
        Resources::from_memory([("unit.psb", model), ("main.iet", b"[stop]".to_vec())]).unwrap(),
    );
    let host = Arc::new(EngineHost::new(
        mount.clone(),
        HostOptions {
            motion: Motion::Enabled(provider),
            ..HostOptions::default()
        },
    ));
    let mut game = Runtime::new(
        mount,
        Some(Arc::new(SaveStore::memory())),
        host.clone(),
        Options::default(),
    )
    .unwrap();
    game.boot("main").unwrap();
    game.tick(1).unwrap();
    let x = game.bind_emote_float("ox", 100.).unwrap();
    let y = game.bind_emote_float("oy", 200.).unwrap();
    game.run_lua(
        "player_calls",
        br#"
    local p=assert(engine:createEmoteLayer{id="8",files={"unit.psb"},progress=false})
    assert(tostring(p)=="E-mote Player")
    local n=0
    local function checked(name, count, ...)
        local function verify(...)
            assert(select('#',...)==count, name)
            n=n+1
            return ...
        end
        return verify(p[name](p,...))
    end
    checked("initCore",0)
    checked("show",0)
    checked("isHidden",1)
    checked("hide",0)
    p:show()

    checked("refCount",1)
    checked("addRef",1)
    checked("release",1)
    checked("assignState",0,p)
    local cloned = checked("clone",1)
    p:assignState(cloned); assert(cloned:release()==0)

    checked("setAsOriginalScale",0,false)
    checked("isAsOriginalScale",1)
    checked("setSmoothing",0,true)
    checked("getSmoothing",1)
    checked("setQueuing",0,false)
    checked("getQueuing",1)
    checked("setBlinkEnabled",0,true)
    checked("getBlinkEnabled",1)

    checked("setHairScale",0,1)
    checked("getHairScale",1)
    checked("setPartsScale",0,1)
    checked("getPartsScale",1)
    checked("setBustScale",0,1)
    checked("getBustScale",1)
    checked("setMeshDivisionRatio",0,1)
    checked("getMeshDivisionRatio",1)

    checked("setStereovisionEnabled",0,false)
    checked("getStereovisionEnabled",1)
    checked("setStereovisionParallaxRatio",0,0.5)
    checked("getStereovisionParallaxRatio",1)
    checked("setStereovisionRenderScreen",0,0)
    checked("getStereovisionRenderScreen",1)
    checked("setStereovisionVolume",0,1)
    checked("getStereovisionVolume",1)

    checked("countCharaProfiles",1)
    checked("getCharaProfile",1,'sample')
    checked("getCharaProfileLabelAt",1,0)
    checked("getCharaHeight",1)
    checked("isCharaProfileAvailable",1)

    checked("setScale",0,1,0,0)
    checked("getScale",1)
    checked("setRot",0,0,0,0)
    checked("getRot",1)
    checked("setGrayscale",0,0,0,0)
    checked("getGrayscale",1)
    checked("setColor",0,0xFFFFFFFF,0,0)
    checked("getColor",1)
    checked("getSuitableClearColor",1)

    checked("countVariables",1)
    checked("countVariableFrameAt",1,0)
    checked("getVariableFrameLabelAt",1,0,0)
    checked("getVariableFrameValueAt",1,0,0)
    checked("getVariableLabelAt",1,0)

    checked("addUserDefinedVariable",0,'script_axis')
    checked("setVariable",0,'script_axis',1,0,0)
    checked("getVariable",1,'script_axis')
    checked("setVariableDiff",0,'script_axis','weight',0,1,0)
    checked("getVariableDiff",1,'script_axis','weight')

    checked("setOuterForce",0,'x',0,0,0,0)
    checked("getOuterForce",0,'x',ox,oy)
    checked("setOuterRot",0,0,0,0)
    checked("getOuterRot",1)
    checked("startWind",0,0,1,0,1,2)
    checked("stopWind",0)

    checked("countMainTimelines",1)
    checked("countDiffTimelines",1)
    checked("getMainTimelineLabelAt",1,0)
    checked("getDiffTimelineLabelAt",1,0)
    local motion = p:getMainTimelineLabelAt(0); if not motion or motion=="" then motion="idle" end

    checked("playTimeline",0,motion,1)
    checked("countPlayingTimelines",1)
    checked("isAnimating",1)
    checked("isLoopTimeline",1,motion)
    checked("isTimelinePlaying",1,motion)
    checked("getPlayingTimelineFlagsAt",1,0)
    checked("getPlayingTimelineLabelAt",1,0)
    checked("getTimelineTotalFrameCount",1,motion)

    checked("fadeInTimeline",0,motion,1,0)
    checked("setTimelineBlendRatio",0,motion,0.8,1,0,false)
    checked("getTimelineBlendRatio",1,motion)
    checked("fadeOutTimeline",0,motion,1,0)
    checked("stopTimeline",0,motion)

    checked("step",0)
    checked("skip",0)
    checked("pass",0)
    checked("isModified",1)

    checked("clearAPILog",0)
    checked("startRecordAPILog",0)
    checked("isRecordingAPILog",1)
    checked("setCoord",0,2.5,-1.25,0,0)
    checked("progress",0,1)
    checked("stopRecordAPILog",0)
    local log = checked("getAPILog",1)
    checked("setAPILog",0,log)
    checked("startReplayAPILog",0)
    checked("isReplayingAPILog",1)
    checked("stopReplayAPILog",0)

    checked("getCoord",0,ox,oy)
    checked("getState",1,'coordX')
    checked("render",0)

    assert(n==98 and p:refCount()==1)
    assert(not pcall(p.render,p,0))
    p:assignState(nil)
    local x,y=p:getCoord()
    assert(x==2.5 and y==-1.25)
    "#,
    )
    .unwrap();
    assert_eq!((x.get(), y.get()), (2.5, -1.25));
    host.actors().unwrap().release_gl().unwrap();
}
