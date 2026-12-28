// SPDX-License-Identifier: GPL-3.0-or-later
//! All glyphs and atlas files in this test are synthetic.
use super::tests::fixture_face;
use crate::{
    host::{EngineHost, HostOptions},
    paint::Software,
};
use selenis_content::{Resources, SaveStore};
use selenis_runtime::{Host, Options, Runtime, Source, Text};
use std::sync::Arc;

fn png() -> Vec<u8> {
    let mut buf = vec![];
    {
        let mut e = png::Encoder::new(&mut buf, 4, 1);
        e.set_color(png::ColorType::Rgba);
        e.write_header()
            .unwrap()
            .write_image_data(&[
                255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 0, 255, 255,
            ])
            .unwrap();
    }
    buf
}
fn word(buf: &mut Vec<u8>, value: u32) {
    buf.extend(value.to_le_bytes());
}
fn index(rows: &[(char, u32, u32, f32)]) -> Vec<u8> {
    let mut b = vec![];
    word(&mut b, rows.len() as u32);
    for &(letter, atlas, x, advance) in rows {
        word(&mut b, 4);
        b.extend(b"test");
        for i in [
            14,
            1,
            1,
            0xffffff,
            0x345678,
            0x123456,
            3,
            letter as u32,
            atlas,
        ] {
            word(&mut b, i);
        }
        for f in [1., 2., advance, x as f32, 0., x as f32, 0.] {
            word(&mut b, f.to_bits());
        }
    }
    let end = b.len() as u32;
    for i in [1, 0, 0, end] {
        word(&mut b, i);
    }
    b
}
fn fixture() -> (Runtime, Arc<EngineHost>) {
    let mut assets = vec![
        ("main.iet".into(), b"[stop]".to_vec()),
        ("test.ttf".into(), fixture_face()),
    ];
    for (prefix, rows) in [
        ("one", vec![('A', 0, 1, 8.), ('B', 0, 2, 9.)]),
        ("two", vec![('A', 0, 0, 4.), ('A', 0, 3, 7.)]),
        ("partial", vec![('A', 0, 1, 6.), ('C', 0, 4, 3.)]),
        ("gap", vec![('C', 2, 1, 4.)]),
    ] {
        assets.push((format!("{prefix}/0.png"), png()));
        assets.push((format!("{prefix}/index.dat"), index(&rows)));
    }
    assets.extend([
        ("gap/2.png".into(), png()),
        ("bad/index.dat".into(), index(&[('A', 0, 2, 6.)])),
        ("bad/0.png".into(), b"bad image".to_vec()),
        ("badindex/index.dat".into(), vec![32; 128]),
    ]);
    let source = Arc::new(Resources::from_memory(assets).unwrap());
    let h = Arc::new(EngineHost::new(source.clone(), HostOptions::default()));
    let mut g = Runtime::new(
        source,
        Some(Arc::new(SaveStore::memory())),
        h.clone(),
        Options {
            width: 128,
            height: 72,
            ..Default::default()
        },
    )
    .unwrap();
    g.boot("main.iet").unwrap();
    g.tick(16).unwrap();
    (g, h)
}
fn character(ch: char) -> Text {
    Text {
        text: ch.to_string(),
        font: "test".into(),
        size: 14.,
        bold: true,
        italic: true,
        outline: 1.,
        outline_color: 0x123456,
        shadow: Some((1., 1., 0x345678)),
        pitch: -3.,
        ..Default::default()
    }
}
#[test]
fn aliases_merge_with_exact_keys_and_invalid_restores_keep_the_previous_atlas() {
    let (mut r, h) = fixture();
    let a = character('A');
    let b = character('B');
    r.run_lua(
        "cache",
        br#"
        engine:setMagicPath{"characters","one"}
        assert(select('#',engine:restoreFontCache(":characters/\000other"))==0)
    "#,
    )
    .unwrap();
    let previous = h.text(&a).unwrap();
    assert_eq!(previous.advance.0, 8.);
    assert_eq!(previous.region.x, 1.);
    assert_eq!(previous.region.y, 2.);
    assert_eq!(previous.crop.unwrap().width, 1.);
    assert!(Arc::ptr_eq(&previous.image, &h.text(&b).unwrap().image));
    for i in 0..9 {
        let mut miss = a.clone();
        match i {
            0 => miss.font = "TEST".into(),
            1 => miss.size = 15.,
            2 => miss.shadow = None,
            3 => miss.outline = 0.,
            4 => miss.color = 15,
            5 => miss.shadow = Some((1., 1., 77)),
            6 => miss.outline_color = 42,
            7 => miss.bold = false,
            _ => miss.text = "C".into(),
        }
        assert!(h.text(&miss).unwrap().crop.is_none());
    }
    for prefix in [
        "bad/",
        "gap/",
        "partial/",
        "missing/",
        "badindex/",
        "../one/",
    ] {
        assert!(r.restore_font_cache(prefix).is_err());
        assert!(Arc::ptr_eq(&previous.image, &h.text(&a).unwrap().image));
        assert_eq!(r.font_cache_stats().glyphs, 2);
    }
    let numbers = r.restore_font_cache("two/").unwrap();
    assert_eq!(
        (numbers.glyphs, numbers.atlases, numbers.rgba_bytes),
        (2, 2, 32)
    );
    assert_eq!(h.measure(&a).unwrap().0, 7.);
    assert_eq!(h.text(&a).unwrap().crop.unwrap().x, 3.);
    assert_eq!(previous.crop.unwrap().x, 1.);
    assert!(Arc::ptr_eq(&previous.image, &h.text(&b).unwrap().image));
    h.trim().unwrap();
    assert_eq!(h.measure(&a).unwrap().0, 7.);
}
#[test]
fn ordinary_print_inherits_composed_style_and_samples_only_the_selected_texels() {
    let (mut r, h) = fixture();
    r.run_lua("print",br#"
        engine:restoreFontCache("one/")
        engine:tag{"fontdefault",face="test",style="outline,shadow,italic,bold",shadowcolor="345678",outlinecolor="123456"}
        engine:tag{"chgmsg",id="caption"}
        engine:tag{"font",size=14,stack=0,kerning=-3,left=8,top=12,width=100,height=40}
        engine:tag{"print",data="AB"}
        engine:tag{"flip"}
    "#).unwrap();
    let frame = r.frame();
    let glyphs: Vec<_> = frame
        .layers
        .iter()
        .filter(|v| matches!(v.source, Source::Text(_)))
        .collect();
    assert_eq!(glyphs.len(), 2);
    assert_eq!(glyphs[1].transform.tx - glyphs[0].transform.tx, 5.);
    let before = Software::default().draw(&h, &frame).unwrap();
    for (d, expect) in glyphs.into_iter().zip([[0, 255, 0, 255], [0, 0, 255, 255]]) {
        let i = ((d.transform.ty as usize + 2) * 128 + d.transform.tx as usize + 1) * 4;
        assert_eq!(before.rgba[i..i + 4], expect);
    }
    let data = r.save_to_memory().unwrap();
    r.load_from_memory(&data).unwrap();
    let after = Software::default().draw(&h, &r.frame()).unwrap();
    assert_eq!(before.rgba, after.rgba);
}

#[test]
fn on_load_rejection_discards_both_new_atlas_and_local_reply() {
    let (mut r, h) = fixture();
    r.restore_font_cache("one/").unwrap();
    let old = h.text(&character('A')).unwrap();
    r.run_lua(
        "prepare",
        br#"
        function fail(e)
            e:restoreFontCache("two/")
            e:setHttpResponse("partial")
            error("rollback")
        end
        engine:setEventHandler{onLoad="fail"}
        engine:tag{"save",file="save0001.dat"}
        engine:setHttpResponse("original")
    "#,
    )
    .unwrap();
    assert!(r
        .run_lua("reject", br#"engine:tag{"load",file="save0001.dat"}"#)
        .is_err());
    assert_eq!(r.http_response().as_ref(), b"original");
    assert_eq!(r.font_cache_stats().atlases, 1);
    assert!(Arc::ptr_eq(
        &old.image,
        &h.text(&character('A')).unwrap().image
    ));
}

#[cfg(all(target_os = "linux", feature = "gles"))]
use crate::gpu::test_egl as egl;

#[cfg(all(target_os = "linux", feature = "gles"))]
#[test]
#[ignore = "requires a surfaceless EGL context"]
fn restored_glyph_crops_match_cpu_and_survive_context_recreation() {
    use crate::{gpu::Renderer, session::Viewport};
    let (mut r, h) = fixture();
    r.run_lua("atlas",br#"
        engine:restoreFontCache("one/")
        engine:tag{"fontdefault",face="test",style="italic,bold,shadow,outline",shadowcolor="345678",outlinecolor="123456"}
        engine:tag{"chgmsg",id="caption"}
        engine:tag{"font",size=14,stack=0,kerning=-3,left=8,top=12,width=100,height=40}
        engine:tag{"print",data="AB"}
        engine:tag{"flip"}
    "#).unwrap();
    let frame = r.frame();
    let cpu = Software::default().draw(&h, &frame).unwrap();
    assert_eq!(
        cpu.rgba
            .as_chunks::<4>()
            .0
            .iter()
            .filter(|p| p[1] != 0 || p[2] != 0)
            .count(),
        2
    );
    let viewport = Viewport::new([128, 72], [128, 72], false).unwrap();
    for _ in 0..2 {
        let _egl = egl::Offscreen::open(None).unwrap();
        let mut gpu = unsafe { Renderer::attach(128, 72) }.unwrap();
        gpu.draw(&h, &frame, viewport).unwrap();
        gpu.commit(&h).unwrap();
        let output = h.screenshot().unwrap().unwrap();
        let mismatches = cpu
            .rgba
            .as_chunks::<4>()
            .0
            .iter()
            .zip(output.rgba.as_chunks::<4>().0)
            .filter(|(a, b)| a[..3] != b[..3])
            .count();
        assert_eq!(mismatches, 0);
    }
}

#[path = "gpu/regression.rs"]
mod rendering;
