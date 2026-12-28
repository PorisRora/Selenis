// SPDX-License-Identifier: GPL-3.0-or-later
//! Exercise actual Lua tags, the player PNG decoder and an isolated store.
use selenis_android::{
    content::{encode_slot_png, MagicPaths, Resources, SaveDataPath, SaveStore},
    host::{EngineHost, HostOptions},
    paint::Software,
    runtime::{Frame, Options, Runtime, Source},
};
use std::sync::Arc;

fn fixture(store: &Arc<SaveStore>) -> (Runtime, Arc<EngineHost>) {
    let assets = Arc::new(
        Resources::from_memory([
            ("main.iet", b"[stop]".to_vec()),
            (
                "pc/save001.png",
                encode_slot_png(&[4, 5, 6, 255], 1, 1).unwrap(),
            ),
        ])
        .unwrap(),
    );
    let host = Arc::new(EngineHost::new(assets.clone(), HostOptions::default()));
    let mut vm = Runtime::new(
        assets,
        Some(store.clone()),
        host.clone(),
        Options {
            width: 320,
            height: 180,
            ..Options::default()
        },
    )
    .unwrap();
    vm.boot("main.iet").unwrap();
    (vm, host)
}

fn show(vm: &mut Runtime) -> Frame {
    vm.run_lua(
        "menu",
        br#"
        engine:tag{"lyc",id="1",file="save/save001"}
        engine:tag("flip")
    "#,
    )
    .unwrap();
    vm.frame()
}

fn px(frame: &Frame) -> &[u8] {
    let Source::SavedImage(key, img) = &frame.layers[0].source else {
        panic!("not a slot")
    };
    assert_eq!(&**key, "save001.png");
    &img.rgba[..4]
}

#[test]
fn named_and_extensionless_surfaces_follow_overwrites_without_mutating_existing_frames() {
    let store = Arc::new(SaveStore::memory());
    let (mut vm, host) = fixture(&store);
    let mut sw = Software::default();
    vm.run_lua(
        "game",
        br#"
        engine:tag{"lyc", id="5", width=320,height=180,color="0xFF4422"}
        engine:tag("flip")
    "#,
    )
    .unwrap();
    sw.draw(&host, &vm.frame()).unwrap();
    vm.run_lua(
        "save",
        br#"
        engine:tag("takess")
        engine:tag{"savess",file="save/save001",width=160,height=90}
        engine:tag{"lydel",id="5"}
    "#,
    )
    .unwrap();
    assert!(store.contains("save001.png"));
    let first = show(&mut vm);
    assert_eq!(px(&first), [255, 68, 34, 255]);
    assert_eq!(first.layers[0].bounds.width, 160.);
    assert_eq!(&sw.draw(&host, &first).unwrap().rgba[..4], px(&first));
    let archive = vm.save_to_memory().unwrap();
    let raw = serde_json::to_vec(&first.layers[0].source).unwrap();
    assert!(raw.len() < 96, "slot pixels leaked into supplement");
    store
        .write(
            "save001.png",
            &encode_slot_png(&[19, 38, 57, 255], 1, 1).unwrap(),
        )
        .unwrap();
    vm.run_lua(
        "alias",
        br#"
        engine:setMagicPath{"shots","save"}
        engine:tag{"lyc",id="1",file=":shots/save001.png"}
        engine:tag("flip")
    "#,
    )
    .unwrap();
    assert_eq!(px(&vm.frame()), [19, 38, 57, 255]);
    assert_eq!(px(&first), [255, 68, 34, 255]);
    drop(vm);
    let (mut cold, _) = fixture(&store);
    cold.load_from_memory(&archive).unwrap();
    assert_eq!(px(&cold.frame()), [19, 38, 57, 255]);
    store.remove("save001.png").unwrap();
    cold.load_from_memory(&archive).unwrap();
    assert_eq!(px(&cold.frame()), [0; 4]);
    assert_eq!(px(&first), [255, 68, 34, 255]);
}

#[test]
fn a_shared_live_png_is_rechecked_by_content_on_every_bind() {
    let store = Arc::new(SaveStore::memory());
    let (mut game, _) = fixture(&store);
    let red = encode_slot_png(&[250, 18, 31, 255], 1, 1).unwrap();
    let blue = encode_slot_png(&[31, 18, 250, 255], 1, 1).unwrap();
    assert_eq!(red.len(), blue.len());
    store.write("save001.png", &red).unwrap();
    let first = show(&mut game);
    let second = show(&mut game);
    let Source::SavedImage(_, a) = &first.layers[0].source else {
        panic!()
    };
    let Source::SavedImage(_, b) = &second.layers[0].source else {
        panic!()
    };
    assert!(Arc::ptr_eq(a, b));
    let slot = game.save_to_memory().unwrap();
    store.write("save001.png", &blue).unwrap();
    game.load_from_memory(&slot).unwrap();
    assert_eq!(px(&game.frame()), &[31, 18, 250, 255]);
    assert_eq!(px(&first), &[250, 18, 31, 255]);
    store.remove("save001.png").unwrap();
    game.load_from_memory(&slot).unwrap();
    assert_eq!(px(&game.frame()), &[0, 0, 0, 0]);
    store.write("save001.png", &red).unwrap();
    assert_eq!(px(&show(&mut game)), px(&first));
}

#[test]
fn corrupt_png_does_not_mutate_published_frame_or_poison_next_load() {
    let store = Arc::new(SaveStore::memory());
    let original = encode_slot_png(&[1, 3, 5, 255], 1, 1).unwrap();
    store.write("save001.png", &original).unwrap();
    let (mut vm, _) = fixture(&store);
    let frame = show(&mut vm);
    let data = vm.save_to_memory().unwrap();
    store.write("save001.png", b"wrong payload").unwrap();
    assert!(vm.load_from_memory(&data).is_err());
    assert_eq!(px(&vm.frame()), px(&frame));
    vm.run_lua(
        "asset",
        br#"engine:tag{"lyc",id="1",file="pc/save001"} engine:tag("flip")"#,
    )
    .unwrap();
    assert!(
        matches!(&vm.frame().layers[0].source, Source::Image(k)if k.as_ref()=="pc/save001.png")
    );
    store.write("save001.png", &original).unwrap();
    vm.load_from_memory(&data).unwrap();
    assert_eq!(px(&vm.frame()), px(&frame));
}

#[test]
fn slot_names_are_relative_to_the_selected_directory_only() {
    let mut paths = MagicPaths::default();
    assert_eq!(
        paths.save_image_key("save/photo").unwrap().as_deref(),
        Some("photo")
    );
    assert_eq!(paths.save_image_key("saved/photo").unwrap(), None);
    assert!(paths.save_image_key("save/../x").is_err());
    let root = std::env::current_dir().unwrap().join("unopened");
    let other = root.join("other");
    paths.set_save_data_path(SaveDataPath::select(&root, "scoped/cache").unwrap());
    assert_eq!(paths.save_image_key("save/photo").unwrap(), None);
    paths.set("s", "scoped/cache").unwrap();
    assert_eq!(
        paths.save_image_key(":s/thumb.png").unwrap().as_deref(),
        Some("thumb.png")
    );
    let mut paths = MagicPaths::default();
    paths.set_save_data_path(SaveDataPath::from_host(&root, other.to_str().unwrap()).unwrap());
    paths.set("slots", other.to_str().unwrap()).unwrap();
    assert_eq!(
        paths.save_image_key(":slots/a.png").unwrap().as_deref(),
        Some("a.png")
    );
    assert_eq!(paths.save_image_key("a.png").unwrap(), None);
    assert_eq!(
        paths
            .save_image_key(&format!("{}/b.png", other.display()))
            .unwrap()
            .as_deref(),
        Some("b.png")
    );
    assert!(paths.save_image_key(":slots/../photo.png").is_err());
}

#[test]
fn transplanted_slot_thumbnails_can_only_use_the_destination_store() {
    use selenis_android::content::{
        decode_bow_archive, decode_bow_map_string_block_vec_section, encode_bow_archive,
        encode_bow_map_string_block_vec_section,
    };
    let store = Arc::new(SaveStore::memory());
    let (mut vm, host) = fixture(&store);
    let png = encode_slot_png(&[12, 22, 31, 255], 1, 1).unwrap();
    store.write("save001.png", &png).unwrap();
    show(&mut vm);
    let original = vm.save_to_memory().unwrap();
    let imported = |name: &str| {
        let mut a = decode_bow_archive(&original, "BOWS").unwrap();
        a.sections.retain(|s| s.tag <= 84);
        let mut t = decode_bow_map_string_block_vec_section(a.find_section(26).unwrap()).unwrap();
        let lyc = t
            .get_mut("1")
            .unwrap()
            .iter_mut()
            .find(|t| t.name == "lyc")
            .unwrap();
        lyc.parameters.insert("file".into(), name.into());
        a.set_section(encode_bow_map_string_block_vec_section(26, &t).unwrap());
        encode_bow_archive(&a).unwrap()
    };
    let slot = imported("/storage/emulated/0/old library/save001");
    assert!(vm.load_from_memory(&slot).is_err());
    store.write("save001.dat", b"not a slot").unwrap();
    assert!(vm.load_from_memory(&slot).is_err());
    store.write("save001.dat", &slot).unwrap();
    for wire in [slot, imported(r"X:\moved\save001.png")] {
        vm.load_from_memory(&wire).unwrap();
        assert_eq!(px(&vm.frame()), [12, 22, 31, 255]);
        let again = decode_bow_archive(&vm.save_to_memory().unwrap(), "BOWS").unwrap();
        let map = decode_bow_map_string_block_vec_section(again.find_section(26).unwrap()).unwrap();
        assert_eq!(map["1"][0].parameters["file"], "save/save001.png");
    }
    for raw in [
        "/old/../save001",
        "/old//save001",
        "/old/save001.jpg",
        "/old/no_slot",
        "//remote/share/save001",
    ] {
        let before = vm.frame();
        assert!(vm.load_from_memory(&imported(raw)).is_err());
        assert_eq!(px(&vm.frame()), px(&before));
    }
    store.write("save001.png", b"broken").unwrap();
    assert!(vm.load_from_memory(&imported("/old/save001")).is_err());
    assert_eq!(px(&vm.frame()), [12, 22, 31, 255]);
    store.write("save001.png", &png).unwrap();
    // Normal script lyc is log-and-return on bad paths. It must not
    // silently open the old name or install a second thumbnail layer.
    host.drain_log().unwrap();
    vm.run_lua(
        "ordinary",
        br#"engine:tag{"lyc",id="2",file="/old/save001"} engine:tag("flip")"#,
    )
    .unwrap();
    assert!(host.drain_log().unwrap().iter().any(|(level, text)| {
        *level > 0 && text.contains("lyc") && text.contains("invalid resource path component")
    }));
    assert_eq!(vm.frame().layers.len(), 1);
    assert_eq!(px(&vm.frame()), [12, 22, 31, 255]);
}

#[test]
fn transferred_large_preview_uses_its_own_pixels_and_the_parent_slot() {
    use selenis_android::content::{
        decode_bow_archive, decode_bow_map_string_block_vec_section, encode_bow_archive,
        encode_bow_map_string_block_vec_section,
    };
    let store = Arc::new(SaveStore::memory());
    let (mut vm, _) = fixture(&store);
    let small = encode_slot_png(&[13, 14, 15, 255], 1, 1).unwrap();
    let large = encode_slot_png(&[21, 83, 126, 255], 1, 1).unwrap();
    store.write("save001.png", &small).unwrap();
    show(&mut vm);
    let original = vm.save_to_memory().unwrap();
    let imported = |name: &str| {
        let mut a = decode_bow_archive(&original, "BOWS").unwrap();
        a.sections.retain(|s| s.tag <= 84);
        let mut t = decode_bow_map_string_block_vec_section(a.find_section(26).unwrap()).unwrap();
        let layer = t.get_mut("1").unwrap();
        let make = layer.iter_mut().find(|t| t.name == "lyc").unwrap();
        make.parameters.insert("file".into(), name.into());
        let mut property = make.clone();
        property.name = "lyprop".into();
        property.parameters.insert("left".into(), "2".into());
        layer.push(property);
        a.set_section(encode_bow_map_string_block_vec_section(26, &t).unwrap());
        encode_bow_archive(&a).unwrap()
    };
    let wire = imported("/storage/emulated/0/library/Series0001_l");
    store.write("Series0001.png", &small).unwrap();
    store.write("Series0001_l.png", &large).unwrap();
    // No owning archive yet. The previous scene must survive the error.
    assert!(vm.load_from_memory(&wire).is_err());
    assert_eq!(px(&vm.frame()), [13, 14, 15, 255]);
    store.write("Series0001.dat", &original).unwrap();
    let check = |f: &Frame| {
        let Source::SavedImage(name, pixels) = &f.layers[0].source else {
            panic!("expected a saved picture")
        };
        assert_eq!(&**name, "Series0001_l.png");
        assert_eq!(&pixels.rgba[..4], &[21, 83, 126, 255]);
    };
    for src in [&wire, &imported(r"D:\previous\Series0001_l.png")] {
        vm.load_from_memory(src).unwrap();
        check(&vm.frame());
        let again = vm.save_to_memory().unwrap();
        let a = decode_bow_archive(&again, "BOWS").unwrap();
        let t = decode_bow_map_string_block_vec_section(a.find_section(26).unwrap()).unwrap();
        assert_eq!(t["1"].len(), 2);
        for command in &t["1"] {
            assert_eq!(command.parameters["file"], "save/Series0001_l.png");
        }
        vm.load_from_memory(&again).unwrap();
        check(&vm.frame());
    }
    for other in [
        "/old/../Series0001_l",
        "/old/Series0001_l_l",
        "/old/unrelated_l",
    ] {
        assert!(vm.load_from_memory(&imported(other)).is_err());
        check(&vm.frame());
    }
    store.write("Series0001_l.dat", b"bad").unwrap();
    assert!(vm.load_from_memory(&wire).is_err());
    check(&vm.frame());
    store.write("Series0001_l.dat", &original).unwrap();
    vm.load_from_memory(&wire).unwrap();
    check(&vm.frame());
    store.write("Series0001_l.png", b"damaged image").unwrap();
    assert!(vm.load_from_memory(&wire).is_err());
    check(&vm.frame());
}

#[test]
fn revisioned_previews_are_relative_to_the_actual_load_directory() {
    use selenis_android::content::{
        decode_bow_archive, decode_bow_map_string_block_vec_section, encode_bow_archive,
        encode_bow_map_string_block_vec_section,
    };
    let store = Arc::new(SaveStore::memory());
    let (mut game, _) = fixture(&store);
    let small = encode_slot_png(&[1, 2, 3, 255], 1, 1).unwrap();
    let large = encode_slot_png(&[13, 28, 97, 255], 1, 1).unwrap();
    store.write("save001.png", &small).unwrap();
    show(&mut game);
    let before = game.save_to_memory().unwrap();
    let archive = |path: &str| {
        let mut a = decode_bow_archive(&before, "BOWS").unwrap();
        a.sections.retain(|s| s.tag <= 84);
        let mut groups =
            decode_bow_map_string_block_vec_section(a.find_section(26).unwrap()).unwrap();
        let create = groups
            .get_mut("1")
            .unwrap()
            .iter_mut()
            .find(|t| t.name == "lyc")
            .unwrap();
        create.parameters.insert("file".into(), path.into());
        a.set_section(encode_bow_map_string_block_vec_section(26, &groups).unwrap());
        encode_bow_archive(&a).unwrap()
    };
    let slot = "bank/a/chapter_02.dat";
    let png = "bank/a/chapter_01_000007.png";
    let file = archive("/obsolete/where/bank/a/chapter_01_000007.png");
    let load = |v: &mut Runtime| {
        v.run_lua(
            "load",
            br#"engine:tag{"load",file="bank/a/chapter_02.dat"}"#,
        )
    };
    store.write(slot, &file).unwrap();
    store.write(png, &large).unwrap();
    store.write("other/chapter_01.dat", &before).unwrap();
    store.write("chapter_01.dat", &before).unwrap();
    store.write("chapter_01_000007.png", &small).unwrap();
    assert!(load(&mut game).is_err());
    assert_eq!(px(&game.frame()), [1, 2, 3, 255]);
    store.write("bank/a/chapter_01.dat", &before).unwrap();
    assert!(game.load_from_memory(&file).is_err());
    for path in [
        "/where/bank/b/chapter_01_000007.png",
        "/where/notbank/a/chapter_01_000007.png",
        "/where/../bank/a/chapter_01_000007.png",
        "/where/bank/a/chapter_01_broken.png",
        "/where/bank/a/chapter_01_000007_000001.png",
    ] {
        store.write(slot, &archive(path)).unwrap();
        assert!(load(&mut game).is_err(), "{path}");
        assert_eq!(px(&game.frame()), [1, 2, 3, 255]);
    }
    store.write(slot, &file).unwrap();
    store.write(png, b"corrupt png").unwrap();
    assert!(load(&mut game).is_err());
    store.write(png, &large).unwrap();
    load(&mut game).unwrap();
    let verify = |v: &Runtime| {
        let Source::SavedImage(key, image) = &v.frame().layers[0].source else {
            panic!("expected preview")
        };
        assert_eq!(key.as_ref(), png);
        assert_eq!(&image.rgba[..4], &[13, 28, 97, 255]);
    };
    verify(&game);
    let again = game.save_to_memory().unwrap();
    game.load_from_memory(&again).unwrap();
    verify(&game);
    store.write("bank/a/chapter_01_000007.dat", b"bad").unwrap();
    assert!(load(&mut game).is_err());
    verify(&game);
}

#[test]
fn a_caught_native_error_can_be_logged_without_aborting_the_handler() {
    let (mut game, _) = fixture(&Arc::new(SaveStore::memory()));
    game.run_lua(
        "report",
        br#"
        local ok,cause=pcall(function() engine:tag{"load",file="absent.dat"} end)
        assert(not ok)
        engine:debug(cause)
        assert(not pcall(function() engine:debug(false) end))
        engine:debug("still running")
    "#,
    )
    .unwrap();
}

#[test]
fn repeated_preview_styles_roundtrip_through_standard_and_extended_archives() {
    use selenis_android::content::{
        decode_bow_archive, decode_bow_message_fonts, encode_bow_archive,
    };
    let store = Arc::new(SaveStore::memory());
    let (mut game, _) = fixture(&store);
    game.run_lua(
        "preview",
        br#"
        engine:tag{"chgmsg",id="5",layered=1}
        engine:tag{"fontinit"}
        for i=1,513 do
            engine:tag{"font",size=24,width=200,height=120}
            engine:tag{"rp",backlog=0}
            engine:tag{"print",data="sample"}
        end
        engine:tag{"/chgmsg"}
        engine:tag{"flip"}
    "#,
    )
    .unwrap();
    let bytes = game.save_to_memory().unwrap();
    let mut standard = decode_bow_archive(&bytes, "BOWS").unwrap();
    let original = decode_bow_message_fonts(standard.find_section(25).unwrap()).unwrap();
    assert_eq!(original["5"].len(), 514);
    standard.sections.retain(|s| s.tag <= 84);
    for input in [bytes, encode_bow_archive(&standard).unwrap()] {
        let (mut reader, _) = fixture(&store);
        reader.load_from_memory(&input).unwrap();
        let check_depth = |vm: &mut Runtime, depth| {
            let snapshot = vm.save_to_memory().unwrap();
            let bow = decode_bow_archive(&snapshot, "BOWS").unwrap();
            let styles = decode_bow_message_fonts(bow.find_section(25).unwrap()).unwrap();
            assert_eq!(styles["5"].len(), depth);
        };
        check_depth(&mut reader, 514);
        reader
            .run_lua(
                "pop",
                br#"
            engine:tag{"chgmsg",id="5"}
            engine:tag{"font",size=17,stack=0}
            for i=1,512 do engine:tag{"/font"} end
            engine:tag{"/chgmsg"}
        "#,
            )
            .unwrap();
        check_depth(&mut reader, 2);
        // The command dispatcher logs an extra /font and continues. Verify
        // the actual floor before and after that warning in the wire data.
        for _ in 0..2 {
            reader
                .run_lua(
                    "floor",
                    br#"engine:tag{"chgmsg",id="5"}; engine:tag{"/font"}; engine:tag{"/chgmsg"}"#,
                )
                .unwrap();
            check_depth(&mut reader, 1);
        }
    }
}
