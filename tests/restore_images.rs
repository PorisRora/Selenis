// SPDX-License-Identifier: GPL-3.0-or-later
//! Exercises both the wire-only and supplemental load with the real image host.
use selenis_android::{
    content::{decode_bow_archive, encode_bow_archive, encode_slot_png, Resources, SaveStore},
    host::{EngineHost, HostOptions},
    paint::Software,
    runtime::{Options, Runtime},
};
use std::sync::Arc;

fn make(data: Vec<u8>, include_button: bool) -> (Runtime, Arc<EngineHost>) {
    let mut files = vec![
        ("main.iet", b"[var name=story data=27][@][stop]".to_vec()),
        ("z.png", data),
    ];
    if include_button {
        files.push(("a.png", encode_slot_png(&[7, 115, 91, 180], 1, 1).unwrap()));
    }
    let assets = Arc::new(Resources::from_memory(files).unwrap());
    let host = Arc::new(EngineHost::new(assets.clone(), HostOptions::default()));
    let mut game = Runtime::new(
        assets,
        Some(Arc::new(SaveStore::memory())),
        host.clone(),
        Options {
            width: 240,
            height: 135,
            ..Options::default()
        },
    )
    .unwrap();
    game.boot("main").unwrap();
    game.tick(16).unwrap();
    (game, host)
}

fn png() -> Vec<u8> {
    let data: Vec<_> = (0..513 * 277 * 4)
        .map(|n| ((n * 17 + n / 99) % 257) as u8)
        .collect();
    encode_slot_png(&data, 513, 277).unwrap()
}
fn prepare(game: &mut Runtime) {
    game.run_lua(
        "before",
        br#"
        engine:tag{"lyc",id="2",file="z.png"}
        engine:tag{"lyc",id="5",file="a.png"}
        engine:tag("flip")
    "#,
    )
    .unwrap();
}

#[test]
fn shared_and_native_load_restore_the_same_rgba_and_can_save_again() {
    let (mut old, host) = make(png(), true);
    prepare(&mut old);
    let original = Software::default().draw(&host, &old.frame()).unwrap();
    let saved = old.save_to_memory().unwrap();
    let mut native = decode_bow_archive(&saved, "BOWS").unwrap();
    assert!(native.find_section(u32::from_le_bytes(*b"SR01")).is_some());
    native.sections.retain(|v| v.tag <= 84);
    let portable = encode_bow_archive(&native).unwrap();
    for data in [saved, portable] {
        let (mut game, host) = make(png(), true);
        game.load_from_memory(&data).unwrap();
        assert_eq!(game.variable("story").as_deref(), Some("27"));
        let current = Software::default().draw(&host, &game.frame()).unwrap();
        assert!(current.rgba == original.rgba);
        assert_eq!(host.image_stats().unwrap().2, 2);
        let again = game.save_to_memory().unwrap();
        let frame = game.frame();
        game.run_lua("next", br#"engine:tag{"lyprop",id="2",left=33}"#)
            .unwrap();
        assert_eq!(game.frame().layers, frame.layers);
        game.run_lua("publish", br#"engine:tag("flip")"#).unwrap();
        assert_ne!(game.frame().layers, frame.layers);
        game.load_from_memory(&again).unwrap();
        assert_eq!(game.frame().layers, frame.layers);
        assert_eq!(host.image_stats().unwrap().2, 2);
    }
}

#[test]
fn missing_earlier_or_corrupt_later_image_keeps_old_story_and_frame() {
    let (mut source, _) = make(png(), true);
    prepare(&mut source);
    let saved = source.save_to_memory().unwrap();
    let mut broken = png();
    broken[320] ^= 1;
    for (bytes, button) in [(png(), false), (broken, true)] {
        let (mut game, host) = make(bytes, button);
        game.run_lua(
            "live",
            br#"
            engine:tag{"lyc",id="4",color="3399aa",width=5,height=6}
            engine:tag{"var",name="story",data=79}
            engine:tag("flip")
            previous = { value=37 }
        "#,
        )
        .unwrap();
        let before = game.frame();
        let cursor = game.position();
        let current = game.save_to_memory().unwrap();
        let err = game.load_from_memory(&saved).unwrap_err();
        assert!(
            err.contains(if button { "z.png" } else { "a.png" }),
            "{err}"
        );
        assert_eq!(game.position(), cursor);
        assert_eq!(game.frame().layers, before.layers);
        assert_eq!(game.variable("story").as_deref(), Some("79"));
        game.run_lua("after", b"assert(previous.value==37)")
            .unwrap();
        if !button {
            assert_eq!(host.image_stats().unwrap().2, 0);
        }
        game.load_from_memory(&current).unwrap();
        assert_eq!(game.frame().layers, before.layers);
    }
}

#[test]
fn restore_rejects_missing_transition_rule_before_publication() {
    let (mut source, host) = make(png(), true);
    source
        .run_lua(
            "rule",
            br#"
        engine:tag{"lyc",id="1",file="z.png"}
        engine:tag{"trans",type=2,rule="a.png",time=300}
        "#,
        )
        .unwrap();
    source.tick(30).unwrap();
    assert_eq!(
        source.frame().transition.unwrap().rule.as_deref(),
        Some("a.png")
    );
    Software::default().draw(&host, &source.frame()).unwrap();
    let bytes = source.save_to_memory().unwrap();
    let (mut valid, _) = make(png(), true);
    valid.load_from_memory(&bytes).unwrap();
    assert_eq!(
        valid.frame().transition.unwrap().rule.as_deref(),
        Some("a.png")
    );
    let (mut dest, host) = make(png(), false);
    dest.run_lua("live", br#"engine:tag{"var",name="story",data=79}"#)
        .unwrap();
    let before = dest.frame();
    let loaded = dest.load_from_memory(&bytes);
    let draw_error = Software::default().draw(&host, &dest.frame()).err();
    assert!(
        loaded.is_err(),
        "missing rule passed load; later draw error: {draw_error:?}"
    );
    assert!(draw_error.is_none());
    assert_eq!(dest.variable("story").as_deref(), Some("79"));
    assert_eq!(dest.frame().layers, before.layers);
}

#[test]
fn restore_rejects_missing_outgoing_transition_image() {
    let (mut source, host) = make(png(), true);
    source
        .run_lua(
            "outgoing",
            br#"
        engine:tag{"lyc",id="1",file="a.png"}
        engine:tag("flip")
        engine:tag{"lydel",id="1"}
        engine:tag{"lyc",id="2",file="z.png"}
        engine:tag{"trans",type=1,time=300}
        "#,
        )
        .unwrap();
    source.tick(30).unwrap();
    assert_eq!(source.frame().transition.unwrap().previous.len(), 1);
    Software::default().draw(&host, &source.frame()).unwrap();
    let bytes = source.save_to_memory().unwrap();
    let (mut valid, _) = make(png(), true);
    valid.load_from_memory(&bytes).unwrap();
    assert_eq!(valid.frame().transition.unwrap().previous.len(), 1);
    let (mut dest, host) = make(png(), false);
    dest.run_lua("live", br#"engine:tag{"var",name="story",data=79}"#)
        .unwrap();
    let before = dest.frame();
    let loaded = dest.load_from_memory(&bytes);
    let draw_error = Software::default().draw(&host, &dest.frame()).err();
    assert!(
        loaded.is_err(),
        "outgoing image passed load; later draw error: {draw_error:?}"
    );
    assert!(draw_error.is_none());
    assert_eq!(dest.variable("story").as_deref(), Some("79"));
    assert_eq!(dest.frame().layers, before.layers);
}

#[test]
fn restore_rejects_missing_next_animation_key() {
    let (mut source, _) = make(png(), true);
    source
        .run_lua(
            "film",
            br#"
        engine:tag{"lyc",id="2",file="z.png"}
        engine:tag{"anime",mode="init",id="2",loop=-1}
        engine:tag{"anime",mode="add",id="2",time=100,file="a.png"}
        engine:tag{"anime",mode="end",id="2",time=200}
        engine:tag("flip")
        "#,
        )
        .unwrap();
    source.tick(1).unwrap();
    let bytes = source.save_to_memory().unwrap();
    let (mut valid, good_host) = make(png(), true);
    valid.load_from_memory(&bytes).unwrap();
    let early = valid.frame().layers[0].source.clone();
    valid.tick(110).unwrap();
    assert_ne!(valid.frame().layers[0].source, early);
    Software::default()
        .draw(&good_host, &valid.frame())
        .unwrap();
    let (mut dest, host) = make(png(), false);
    dest.run_lua("live", br#"engine:tag{"var",name="story",data=79}"#)
        .unwrap();
    let before = dest.frame();
    let loaded = dest.load_from_memory(&bytes);
    if loaded.is_ok() {
        let tick_error = dest.tick(110).err();
        let draw_error = Software::default().draw(&host, &dest.frame()).err();
        panic!("missing animation key passed load; tick: {tick_error:?}, draw: {draw_error:?}");
    }
    assert_eq!(dest.variable("story").as_deref(), Some("79"));
    assert_eq!(dest.frame().layers, before.layers);
}

#[test]
fn missing_slider_controller_rolls_back_before_drawing() {
    let (mut source, _) = make(png(), true);
    source
        .run_lua(
            "slider",
            br#"
        engine:tag{"slider",id="3",width=513,background_path="z.png",controller_path="a.png",
                    var_name="level",var_min=0,var_max=10}
        engine:tag("flip")
        "#,
        )
        .unwrap();
    assert_eq!(source.frame().layers.len(), 2);
    let bytes = source.save_to_memory().unwrap();
    let (mut dest, _) = make(png(), false);
    dest.run_lua("live", br#"engine:tag{"var",name="story",data=79}"#)
        .unwrap();
    let before = dest.frame();
    let error = dest.load_from_memory(&bytes).unwrap_err();
    assert!(error.contains("a.png"), "{error}");
    assert_eq!(dest.frame().layers, before.layers);
    assert_eq!(dest.variable("story").as_deref(), Some("79"));
}
