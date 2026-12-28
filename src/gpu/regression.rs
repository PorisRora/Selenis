// SPDX-License-Identifier: GPL-3.0-or-later
//! Synthetic stage images and direct EGL back-buffer comparisons.
use super::*;

fn scene_with(source: Source, w: u32, h: u32) -> selenis_runtime::Frame {
    use selenis_runtime::{Affine, Blend, Draw, Frame, Rect};
    Frame {
        width: w,
        height: h,
        number: 1,
        time_ms: 0,
        revision: 1,
        transition: None,
        layers: vec![Arc::new(Draw {
            id: "sample".into(),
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
        })]
        .into(),
    }
}

#[test]
fn atlas_replacement_consistent_after_renderer_recreation() {
    let (mut runtime, host) = fixture();
    runtime.restore_font_cache("one/").unwrap();
    let mut retained = Software::default();
    let f = scene_with(Source::Text(Arc::new(character('A'))), 4, 4);
    let before = retained.draw(&host, &f).unwrap();
    runtime.restore_font_cache("two/").unwrap();
    let after = retained.draw(&host, &f).unwrap();
    let recreated = Software::default().draw(&host, &f).unwrap();
    let i = (2 * 4 + 1) * 4;
    assert_eq!(&before.rgba[i..i + 4], &[0, 255, 0, 255]);
    assert_eq!(host.measure(&character('A')).unwrap().0, 7.);
    assert_eq!(&after.rgba[i..i + 4], &[255, 0, 255, 255]);
    assert_eq!(
        after.rgba, recreated.rgba,
        "same frame and host must not depend on renderer history"
    );
}

#[cfg(all(target_os = "linux", feature = "gles"))]
#[test]
fn zoomed_atlas_no_neighbor_color() {
    use crate::{gpu::Renderer, session::Viewport};
    let (mut runtime, host) = fixture();
    runtime.restore_font_cache("one/").unwrap();
    let mut f = scene_with(Source::Text(Arc::new(character('A'))), 8, 8);
    let glyph = Arc::make_mut(&mut Arc::make_mut(&mut f.layers)[0]);
    glyph.transform.a = 2.;
    glyph.transform.d = 2.;
    let cpu = Software::default().draw(&host, &f).unwrap();
    let _ctx = egl::Offscreen::open(None).unwrap();
    let mut gpu = unsafe { Renderer::attach(8, 8) }.unwrap();
    gpu.draw(&host, &f, Viewport::new([8, 8], [8, 8], false).unwrap())
        .unwrap();
    gpu.commit(&host).unwrap();
    let actual = host.screenshot().unwrap().unwrap();
    let i = (4 * 8 + 2) * 4;
    // Single green glyph. Red and blue belong to other letters in the atlas.
    for image in [actual, cpu] {
        assert_eq!(&image.rgba[i..i + 8], &[0, 255, 0, 255, 0, 255, 0, 255]);
    }
}

#[cfg(all(target_os = "linux", feature = "gles"))]
fn pbuffer_pixel() -> [u8; 4] {
    // Read the real pbuffer, not the published intermediate capture.
    unsafe {
        let lib = libloading::Library::new("libGLESv2.so.2").unwrap();
        let read = lib
            .get::<unsafe extern "C" fn(i32, i32, i32, i32, u32, u32, *mut std::ffi::c_void)>(
                b"glReadPixels\0",
            )
            .unwrap();
        let error = lib
            .get::<unsafe extern "C" fn() -> u32>(b"glGetError\0")
            .unwrap();
        let mut px = [0u8; 4];
        read(
            1,
            1,
            1,
            1,
            glow::RGBA,
            glow::UNSIGNED_BYTE,
            px.as_mut_ptr().cast(),
        );
        assert_eq!(error(), glow::NO_ERROR);
        px
    }
}

#[cfg(all(target_os = "linux", feature = "gles"))]
#[test]
fn replace_no_flash_between_identical_frames() {
    use crate::{gpu::Renderer, runtime::Transition, session::Viewport};
    let _ctx = egl::Offscreen::open(None).unwrap();
    let fx = br#"
        void v(float4 p:POSITION, float2 tex:TEXCOORD1, out float4 q:POSITION, out float2 uv:TEXCOORD1) {
            q=p; uv=tex;
        }
        float4 p(float2 uv:TEXCOORD1):COLOR {return float4(0.8,0.4,0.2,0.25);}
        technique fx {pass pass0 {
            VertexShader=compile vs_2_0 v();
            PixelShader=compile ps_3_0 p();
            AlphaBlendEnable=false;
        }}
    "#;
    let mount = Resources::from_memory([("effect.hlsl", fx.to_vec())]).unwrap();
    let h = EngineHost::new(Arc::new(mount), Default::default());
    let mut gpu = unsafe { Renderer::attach(4, 4) }.unwrap();
    let vp = Viewport::new([4, 4], [4, 4], false).unwrap();
    let mut f = scene_with(Source::Solid(0xffffff), 4, 4);
    Arc::make_mut(&mut Arc::make_mut(&mut f.layers)[0]).shader = Some("effect.hlsl".into());
    let mut window = vec![];
    for active in [false, true, false] {
        f.transition = active.then(|| Transition {
            previous: f.layers.clone(),
            progress: 0.5,
            rule: None,
            vague: 0,
        });
        gpu.draw(&h, &f, vp).unwrap();
        gpu.commit(&h).unwrap();
        let px = pbuffer_pixel();
        let stage = h.screenshot().unwrap().unwrap();
        if !active {
            assert!(stage.rgba[3].abs_diff(64) <= 1);
        }
        let log = h.drain_log().unwrap();
        assert!(log.is_empty(), "{log:?}");
        assert!(stage.rgba[0].abs_diff(204) <= 1);
        window.push(px);
    }
    assert_eq!(window[0], window[2]);
    assert_eq!(window[0][3], 255);
    assert!(window[0][0].abs_diff(204) <= 1);
    for k in 0..3 {
        assert!(
            window[0][k].abs_diff(window[1][k]) <= 1,
            "identical layers flashed: {window:?}"
        );
    }
}

#[cfg(all(target_os = "linux", feature = "gles"))]
#[test]
fn hlsl_sampler_filter_follows_binding() {
    use crate::{gpu::Renderer, session::Viewport};
    let _ctx = egl::Offscreen::open(None).unwrap();
    let fx = br#"
        texture textureFore;
        texture paint;
        sampler a = sampler_state {Texture=<textureFore>; MinFilter=POINT; MagFilter=POINT;};
        sampler b = sampler_state {Texture=<paint>; MinFilter=LINEAR; MagFilter=LINEAR;};
        void v(float4 p:POSITION, float2 tex:TEXCOORD1, out float4 q:POSITION, out float2 uv:TEXCOORD1) {
            q=p; uv=tex;
        }
        float4 p(float2 uv:TEXCOORD1):COLOR {
            float2 xy = float2(0.30, 0.5);
            float4 u = tex2D(a,xy);
            float4 v2 = tex2D(b,xy);
            return float4(u.r,v2.r,v2.g,1);
        }
        technique fx {pass pass0 {
            VertexShader=compile vs_2_0 v();
            PixelShader=compile ps_3_0 p();
            AlphaBlendEnable=true;
        }}
    "#;
    let mount = Resources::from_memory([
        ("effect.hlsl", fx.to_vec()),
        ("colors.png", png()),
        ("copy.png", png()),
    ])
    .unwrap();
    let h = EngineHost::new(Arc::new(mount), Default::default());
    let mut gpu = unsafe { Renderer::attach(4, 4) }.unwrap();
    let vp = Viewport::new([4, 4], [4, 4], false).unwrap();
    let mut pixels = vec![];
    for name in ["copy.png", "colors.png"] {
        let mut f = scene_with(Source::Image("colors.png".into()), 4, 4);
        let draw = Arc::make_mut(&mut Arc::make_mut(&mut f.layers)[0]);
        draw.shader = Some("effect.hlsl".into());
        draw.shader_textures = Some(vec![("paint".into(), name.into())].into());
        gpu.draw(&h, &f, vp).unwrap();
        gpu.commit(&h).unwrap();
        let px = pbuffer_pixel();
        let log = h.drain_log().unwrap();
        assert!(log.is_empty(), "{log:?}");
        pixels.push(px);
    }
    assert!(pixels[0][0] <= 1 && pixels[0][1].abs_diff(77) <= 2 && pixels[0][2].abs_diff(179) <= 2);
    assert_eq!(
        pixels[0], pixels[1],
        "same image via a shared texture must respect both filters"
    );
}

#[cfg(all(target_os = "linux", feature = "gles"))]
#[test]
fn symmetric_fractional_clip() {
    use crate::{gpu::Renderer, runtime::Rect, session::Viewport};
    let _ctx = egl::Offscreen::open(None).unwrap();
    let h = EngineHost::new(
        Arc::new(Resources::from_memory([("placeholder", vec![0u8])]).unwrap()),
        Default::default(),
    );
    let mut gpu = unsafe { Renderer::attach(4, 4) }.unwrap();
    let vp = Viewport::new([4, 4], [4, 4], false).unwrap();
    let mut f = scene_with(Source::Solid(0xffffff), 4, 4);
    Arc::make_mut(&mut Arc::make_mut(&mut f.layers)[0]).clip = Some(Rect {
        x: 0.75,
        y: 0.75,
        width: 0.875,
        height: 0.875,
    });
    let cpu = Software::default().draw(&h, &f).unwrap();
    gpu.draw(&h, &f, vp).unwrap();
    gpu.commit(&h).unwrap();
    let pixels = h.screenshot().unwrap().unwrap();
    let red = |img: &selenis_runtime::Bitmap| {
        img.rgba
            .as_chunks::<4>()
            .0
            .iter()
            .map(|x| x[0])
            .collect::<Vec<_>>()
    };
    let (soft, screen) = (red(&cpu), red(&pixels));
    // A square whose x and y bounds are identical must be symmetric in the
    // top-left logical coordinate system, whatever rounding policy is used.
    for x in 0..4 {
        for y in 0..4 {
            assert_eq!(
                screen[y * 4 + x],
                screen[x * 4 + y],
                "asymmetric clip at {x},{y}"
            );
        }
    }
    assert_eq!(screen, soft);
}

#[cfg(all(target_os = "linux", feature = "gles"))]
#[test]
fn intermediate_children_blend_before_parent_opacity_and_reuse() {
    use crate::{gpu::Renderer, runtime::Rect, session::Viewport};
    let _ctx = egl::Offscreen::open(None).unwrap();
    let host = EngineHost::new(
        Arc::new(Resources::from_memory([("placeholder", vec![0u8])]).unwrap()),
        Default::default(),
    );
    let mut gpu = unsafe { Renderer::attach(4, 4) }.unwrap();
    let vp = Viewport::new([4, 4], [4, 4], false).unwrap();
    let node = |source, alpha| {
        let mut draw = scene_with(source, 4, 4).layers[0].clone();
        let d = Arc::make_mut(&mut draw);
        d.opacity = alpha;
        if matches!(d.source, Source::Group(_)) {
            d.bounds = Rect::default();
        }
        draw
    };
    let mut frame = scene_with(Source::Solid(0), 4, 4);
    for (nested, expected) in [(false, 128u8), (true, 64), (false, 128)] {
        let mut draws = vec![node(Source::Solid(0), 1.)];
        if nested {
            draws.push(node(Source::Group(3), 0.5));
        }
        draws.push(node(Source::Group(2), 128. / 255.));
        draws.push(node(Source::Solid(0xff0000), 1.));
        draws.push(node(Source::Solid(0x0000ff), 1.));
        frame.layers = draws.into();
        gpu.draw(&host, &frame, vp).unwrap();
        gpu.commit(&host).unwrap();
        let px = pbuffer_pixel();
        assert_eq!([px[0], px[1], px[3]], [0, 0, 255]);
        assert!(px[2].abs_diff(expected) <= 1, "{px:?}");
        let software = Software::default().draw(&host, &frame).unwrap();
        assert!(px[2].abs_diff(software.rgba[2]) <= 1);
    }
    // A partially transparent child must not be multiplied by its own
    // alpha a second time when the intermediate texture is composited.
    frame.layers = vec![
        node(Source::Group(1), 0.5),
        node(Source::Solid(0xff0000), 0.5),
    ]
    .into();
    gpu.draw(&host, &frame, vp).unwrap();
    gpu.commit(&host).unwrap();
    let px = pbuffer_pixel();
    assert!(px[0].abs_diff(64) <= 1 && px[1..] == [0, 0, 255], "{px:?}");

    // A seventeenth nested group falls back without aborting the frame.
    let mut deep = (1..=17)
        .rev()
        .map(|n| node(Source::Group(n), 1.))
        .collect::<Vec<_>>();
    deep.push(node(Source::Solid(0x00ff00), 1.));
    frame.layers = deep.into();
    gpu.draw(&host, &frame, vp).unwrap();
    gpu.commit(&host).unwrap();
    assert_eq!(pbuffer_pixel(), [0, 255, 0, 255]);
    assert!(host
        .drain_log()
        .unwrap()
        .iter()
        .any(|(_, s)| s.contains("intermediate surface limit")));
}
