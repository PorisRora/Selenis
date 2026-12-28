// SPDX-License-Identifier: GPL-3.0-or-later
//! Standard BOWS replay without a Rust supplement. No synthetic file is placed in a game.
use selenis_android::{
    content::{
        decode_bow_archive, decode_bow_map_string_block_vec_section, encode_bow_archive,
        encode_bow_map_string_block_vec_section, encode_slot_png, Resources, SaveStore, ScriptTag,
    },
    host::{EngineHost, HostOptions},
    runtime::{Input, Options, Runtime, Source},
};
use std::{collections::BTreeMap, sync::Arc};

type Stage = BTreeMap<String, Vec<ScriptTag>>;
fn game(store: Arc<SaveStore>, extra: &[(&str, Vec<u8>)]) -> (Runtime, Arc<EngineHost>) {
    let mut files=vec![("main.iet",b"[lyc id=9 width=4 height=4 color=0000ff][flip][var name=story data=12][@][var name=story data=13][stop]".to_vec())];
    files.extend_from_slice(extra);
    let assets = Arc::new(Resources::from_memory(files).unwrap());
    let h = Arc::new(EngineHost::new(assets.clone(), HostOptions::default()));
    let mut vm = Runtime::new(
        assets,
        Some(store),
        h.clone(),
        Options {
            width: 160,
            height: 90,
            ..Default::default()
        },
    )
    .unwrap();
    vm.boot("main").unwrap();
    vm.tick(16).unwrap();
    (vm, h)
}
fn layer(name: &str, id: &str, params: &[(&str, &str)]) -> ScriptTag {
    let mut tag = ScriptTag {
        name: name.into(),
        ..Default::default()
    };
    tag.parameters.insert("id".into(), id.into());
    for (k, v) in params {
        tag.parameters.insert(k.to_string(), v.to_string());
    }
    tag
}
fn wire(source: &[u8], modify: impl FnOnce(&mut Stage)) -> Vec<u8> {
    let mut a = decode_bow_archive(source, "BOWS").unwrap();
    a.sections.retain(|s| s.tag <= 84);
    assert_eq!(a.sections.len(), 75);
    assert!(a.find_section(29).is_none());
    let mut map = decode_bow_map_string_block_vec_section(a.find_section(26).unwrap()).unwrap();
    modify(&mut map);
    a.set_section(encode_bow_map_string_block_vec_section(26, &map).unwrap());
    encode_bow_archive(&a).unwrap()
}
fn mixed(source: &[u8], file: &str) -> Vec<u8> {
    wire(source, |stage| {
        stage.insert(
            "1".into(),
            vec![
                layer("lyc", "1", &[("file", file)]),
                layer("lyprop", "1", &[("left", "4")]),
                layer(
                    "lyevent",
                    "1",
                    &[
                        ("type", "click"),
                        ("mode", "init"),
                        ("handler", "calllua"),
                        ("function", "press"),
                    ],
                ),
                layer("lyedit", "1", &[("mode", "gray")]),
            ],
        );
        stage.insert(
            "1.3".into(),
            vec![
                layer("anime", "1.3", &[("mode", "add"), ("time", "70")]),
                layer(
                    "lytween",
                    "1.3",
                    &[("param", "alpha"), ("time", "101"), ("to", "115")],
                ),
                layer("lyevent", "1.3", &[("type", "click"), ("mode", "init")]),
            ],
        );
        // A sibling sharing only the spelling of the prefix is independent.
        stage.insert(
            "10".into(),
            vec![
                layer(
                    "lyc",
                    "10",
                    &[("width", "4"), ("height", "4"), ("color", "00ff00")],
                ),
                layer("lyprop", "10", &[("left", "6")]),
            ],
        );
    })
}
fn exported(vm: &mut Runtime) -> Stage {
    let a = decode_bow_archive(&vm.save_to_memory().unwrap(), "BOWS").unwrap();
    decode_bow_map_string_block_vec_section(a.find_section(26).unwrap()).unwrap()
}
fn png() -> Vec<u8> {
    encode_slot_png(&[19, 25, 33, 255], 1, 1).unwrap()
}

#[test]
fn missing_neighbour_skips_only_its_recipe_and_continues() {
    let store = Arc::new(SaveStore::memory());
    let (mut r, h) = game(store.clone(), &[]);
    let src = r.save_to_memory().unwrap();
    let native = wire(&src, |_| {});
    let (mut reference, _) = game(store.clone(), &[]);
    reference.load_from_memory(&native).unwrap();
    reference.input(Input::Advance).unwrap();
    reference.tick(16).unwrap();
    assert_eq!(reference.variable("story").as_deref(), Some("13"));
    for file in [
        "save/save0001.png",
        "save/save0001",
        "save/slot_01.PNG",
        "save/sub/preview.png",
        "/storage/emulated/0/old library/save0001.png",
        r"D:\former\saves\save0001.png",
        "/old game/quick01",
        "/old game/save0001",
    ] {
        h.drain_log().unwrap();
        r.load_from_memory(&mixed(&src, file))
            .unwrap_or_else(|e| panic!("{file}: {e}"));
        let warnings = h.drain_log().unwrap();
        assert_eq!(
            warnings
                .iter()
                .filter(|(level, msg)| *level == 1 && msg.contains("screenshot"))
                .count(),
            1,
            "{file}"
        );
        assert_eq!(r.variable("story").as_deref(), Some("12"));
        let map = exported(&mut r);
        assert!(!map.contains_key("1") && !map.contains_key("1.3"));
        assert_eq!(map["10"][1].parameters["left"], "6");
        assert!(map.contains_key("9"));
        assert!(r
            .frame()
            .layers
            .iter()
            .any(|d| d.id.as_ref() == "10" && d.transform.tx == 6.));
        let resumed = r.save_to_memory().unwrap();
        r.load_from_memory(&wire(&resumed, |_| {})).unwrap();
        r.input(Input::Advance).unwrap();
        r.tick(16).unwrap();
        assert_eq!(r.variable("story"), reference.variable("story"));
        assert_eq!(r.position(), reference.position());
    }
}

#[test]
fn missing_image_is_not_a_tombstone_for_valid_replacements_or_children() {
    let (mut r, _) = game(Arc::new(SaveStore::memory()), &[]);
    let src = r.save_to_memory().unwrap();
    let slot = wire(&src, |stage| {
        for id in ["2", "3"] {
            stage.insert(
                id.into(),
                vec![layer("lyc", id, &[("file", "save/save0001.png")])],
            );
        }
        for id in ["2", "3.1"] {
            stage.entry(id.into()).or_default().extend([
                layer(
                    "lyc",
                    id,
                    &[("width", "3"), ("height", "4"), ("color", "123456")],
                ),
                layer("lyprop", id, &[("left", "6")]),
            ]);
        }
    });
    r.load_from_memory(&slot).unwrap();
    let stage = exported(&mut r);
    assert_eq!(stage["2"].len(), 2);
    assert_eq!(stage["3.1"].len(), 2);
    assert!(!stage.contains_key("3"));
    assert_eq!(stage["2"][0].parameters["color"], "123456");
    assert_eq!(stage["3.1"][1].parameters["left"], "6");
}

#[test]
fn asset_resolution_and_complete_solid_fallback_keep_priority() {
    let store = Arc::new(SaveStore::memory());
    let (mut r, h) = game(
        store,
        &[("save/save0001.png", png()), ("old/save0002.png", png())],
    );
    let src = r.save_to_memory().unwrap();
    let slot = wire(&src, |stage| {
        for (id, file) in [("1", "save/save0001.png"), ("2", "/old/save0002.png")] {
            stage.insert(id.into(), vec![layer("lyc", id, &[("file", file)])]);
        }
        stage.insert(
            "3".into(),
            vec![layer(
                "lyc",
                "3",
                &[
                    ("file", "save/save0003.png"),
                    ("width", "4"),
                    ("height", "3"),
                    ("color", "102030"),
                ],
            )],
        );
    });
    r.load_from_memory(&slot).unwrap();
    let f = r.frame();
    assert!(f
        .layers
        .iter()
        .any(|d| d.source == Source::Image("save/save0001.png".into())));
    assert!(f
        .layers
        .iter()
        .any(|d| d.source == Source::Image("old/save0002.png".into())));
    assert!(f.layers.iter().any(|d| d.source == Source::Solid(0x102030)));
    assert!(!h
        .drain_log()
        .unwrap()
        .iter()
        .any(|(_, s)| s.contains("screenshot")));
    assert_eq!(exported(&mut r)["3"][0].parameters["color"], "102030");
}

fn unchanged_after_error(r: &mut Runtime, slot: &[u8]) {
    r.run_lua(
        "before",
        br#"engine:tag{"var",name="story",data=81}
        engine:tag{"lyc",id="8",color="abcdef",width=6,height=3}
        engine:tag("flip")
        marker={value="live"}"#,
    )
    .unwrap();
    let before = r.frame();
    let pos = r.position();
    let history = exported(r);
    let status = r.status();
    assert!(r.load_from_memory(slot).is_err());
    assert_eq!(r.status(), status);
    assert_eq!(r.position(), pos);
    assert_eq!(r.variable("story").as_deref(), Some("81"));
    assert_eq!(r.frame().layers, before.layers);
    assert_eq!(exported(r), history);
    r.run_lua("after", b"assert(marker.value=='live')").unwrap();
}

#[test]
fn missing_story_traversal_corrupt_budget_and_bad_following_owner_roll_back() {
    let store = Arc::new(SaveStore::memory());
    let (mut r, _) = game(store.clone(), &[]);
    let src = r.save_to_memory().unwrap();
    for file in [
        "pc/missing.png",
        "pc/save0001.png",
        "save2/slot01.png",
        "save/../save0001.png",
        "save/sub/../../save0001.png",
        "/old/../save0001.png",
        "/old//save0001.png",
        "/old/background.png",
        "/old/slot01.jpg",
        "//server/save0001.png",
        r"X:\old\..\save0001.png",
    ] {
        unchanged_after_error(&mut r, &mixed(&src, file));
    }
    let mut huge = png();
    huge[16..20].copy_from_slice(&9000u32.to_be_bytes());
    let mut broken = png();
    broken.truncate(25);
    store.write("save0001.dat", &wire(&src, |_| {})).unwrap();
    for payload in [b"broken".to_vec(), huge, broken] {
        store.write("save0001.png", &payload).unwrap();
        for file in ["save/save0001.png", "/sdcard/former/save0001.png"] {
            unchanged_after_error(&mut r, &mixed(&src, file));
        }
    }
    store.remove("save0001.png").unwrap();
    let bad = wire(&mixed(&src, "save/save0001.png"), |stage| {
        stage
            .get_mut("10")
            .unwrap()
            .push(layer("anime", "10", &[("mode", "add")]));
    });
    unchanged_after_error(&mut r, &bad);
    let invalid_mask = wire(&src, |stage| {
        stage.insert(
            "1".into(),
            vec![layer(
                "lyc",
                "1",
                &[("file", "save/slot01.png"), ("mask", "../bad.png")],
            )],
        );
    });
    unchanged_after_error(&mut r, &invalid_mask);
}

#[test]
fn owned_file_changed_outside_store_is_not_a_missing_thumbnail() {
    let path = std::env::temp_dir().join(format!("selenis-{}-extent", std::process::id()));
    std::fs::create_dir(&path).unwrap();
    let store = Arc::new(SaveStore::new(&path).unwrap());
    store.write("save0001.png", &png()).unwrap();
    let (mut r, _) = game(store, &[]);
    let src = r.save_to_memory().unwrap();
    std::fs::write(path.join("save0001.png"), b"changed while open").unwrap();
    unchanged_after_error(&mut r, &mixed(&src, "save/save0001.png"));
    drop(r);
    std::fs::remove_dir_all(path).unwrap();
}
