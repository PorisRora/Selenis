// SPDX-License-Identifier: GPL-3.0-or-later
//! Android mounts borrow only the UI resources that the game itself declares.
use selenis_content::{detect_pc_touch_compat, PackagedGame, Resources};
use std::{collections::BTreeMap, sync::Arc};

type Files = BTreeMap<String, Vec<u8>>;
const MAIN: &str = "system/table/list_windows.tbl";
const LANG: &str = "system/table/list_windows_de.tbl";
const APP: &str = "system/table/list_android.tbl";
const FIRST: &str = "system/table/list_android_de.tbl";
const INIT: &str = r#"
    local name_os=get_artemis("os")
    game.os=name_os
    local gos=game.os
    local name="list_"..gos
    e:include("system/table/"..name..".tbl")
    local ui=init.system.ui_path..init.lang[code]
"#;
const LAYOUT: &str = r#"init={
    game_uilang='de',game_language='de',
    system={game_width=1366,game_height=768,ui_path="desktop/",movie_path="video/"},
    lang={de="de/",fr="fr/"},
}
csv={preload={"<ui>old/unused",count=1}}"#;
const PHONE: &str = r#"-- ui_path="old/"
init={
    game_uilang='de',game_language='de',
    system={game_width=1024,game_height=576,ui_path='old/',movie_path="old/"},
    lang={de="de/",fr="fr/"},note="old/",
}
csv={banner="old/"}"#;
const PAGES: &str = r#"lang={
    ui_title01={ bg={file="home/a"}, play={file="home/b"} },
    ui_adv={ [1]={file="message"} },
    ui_save={ panel={file="book/save"} },
    ui_load={ panel={file="book/load"} },
    ui_config1={ bg={file="settings"} },
    text={example=[[false, file="unknown"]]},
}"#;
fn sample() -> Files {
    let mut src = Files::new();
    for (name,data)in [
        ("system.ini","[ANDROID]\nWIDTH=1024\nHEIGHT=576\nBOOT=entry\nCHARSET=UTF-8\n[WINDOWS]\nWIDTH=1366\nHEIGHT=768\nBOOT=desktop.lua\nCHARSET=SHIFT_JIS\n"),
        ("entry.iet","e:include('system/init.lua')"),
        ("desktop.lua","return"),
        ("system/init.lua",INIT),(MAIN,LAYOUT),
        (LANG,PAGES),("system/table/list_windows_fr.tbl",PAGES),
    ]{
        src.insert(name.into(),data.as_bytes().to_vec());
    }
    for l in ["de", "fr"] {
        for name in [
            "home/a.png",
            "home/b.JPG",
            "message.PNG",
            "book/save.jpg",
            "book/load.png",
            "settings.png",
        ] {
            src.insert(format!("desktop/{l}/{name}"), vec![1, 2]);
        }
    }
    src
}
fn with_phone() -> Files {
    let mut s = sample();
    s.insert(
        MAIN.into(),
        LAYOUT
            .replace("1366", "1024")
            .replace("768", "576")
            .into_bytes(),
    );
    s.insert(APP.into(), format!("\u{feff}{PHONE}").into_bytes());
    s.insert(FIRST.into(), PAGES.as_bytes().to_vec());
    s.insert(
        "system/table/list_android_fr.tbl".into(),
        PAGES.as_bytes().to_vec(),
    );
    s
}
fn mount(src: Files) -> (Arc<Resources>, PackagedGame) {
    let raw = Arc::new(Resources::from_memory(src).unwrap());
    let game = PackagedGame::from_resources(raw.clone(), "ANDROID").unwrap();
    (raw, game)
}
#[test]
fn missing_family_uses_whole_windows_layout_without_switching_operating_systems() {
    let (raw, g) = mount(sample());
    assert_eq!(g.section, "ANDROID");
    assert_eq!(g.boot, "entry");
    assert_eq!(g.display.charset, "UTF-8");
    assert_eq!((g.display.width, g.display.height), (1366, 768));
    assert_eq!(g.ini.get_integer("ANDROID", "WIDTH", 0).unwrap(), 1024);
    assert_eq!(
        raw.read("system.ini").unwrap(),
        g.resources.read("system.ini").unwrap()
    );
    for (to, from) in [
        (APP, MAIN),
        (FIRST, LANG),
        (
            "system/table/list_android_fr.tbl",
            "system/table/list_windows_fr.tbl",
        ),
    ] {
        assert!(!raw.contains(to));
        assert!(g
            .resources
            .open(to)
            .unwrap()
            .unwrap()
            .same_fixed_member(&raw.open(from).unwrap().unwrap()));
    }
    let info = g.inspect().unwrap();
    assert!(
        info.can_launch && info.missing_required.is_empty() && info.missing_languages.is_empty()
    );
    assert_eq!(info.status, "ready_pc_tables");
    assert_eq!(info.script_os_mode, "dynamic");
    assert_eq!(info.android.len(), 3);
    assert!(!detect_pc_touch_compat(&g.resources, &g.boot, 0, &g.display).unwrap());
    let win = PackagedGame::from_resources(raw.clone(), "WINDOWS").unwrap();
    assert!(Arc::ptr_eq(&win.resources, &raw));
    assert_eq!(win.boot, "desktop.lua");
    assert!(!win.resources.contains(APP));
}
#[test]
fn missing_image_root_changes_only_the_literal_belonging_to_the_selected_ui_field() {
    let (raw, g) = mount(with_phone());
    let original = format!("\u{feff}{PHONE}");
    let edited = original.replace("ui_path='old/'", "ui_path='desktop/'");
    assert_eq!(raw.read(APP).unwrap().unwrap(), original.as_bytes());
    assert_eq!(g.resources.read(APP).unwrap().unwrap(), edited.as_bytes());
    assert!(g
        .resources
        .fixed_stream(FIRST)
        .unwrap()
        .same_fixed_member(&raw.fixed_stream(FIRST).unwrap()));
    assert_eq!((g.display.width, g.display.height), (1024, 576));
    let info = g.inspect().unwrap();
    assert_eq!(info.status, "ready_pc_ui");
    assert!(info.can_launch && info.missing_ui_root.is_none());
}

fn untouched(s: Files) -> selenis_content::GameInspection {
    let (old, g) = mount(s);
    assert!(Arc::ptr_eq(&old, &g.resources));
    assert_eq!((g.display.width, g.display.height), (1024, 576));
    let r = g.inspect().unwrap();
    assert!(!r.status.starts_with("ready_pc_"));
    r
}
#[test]
fn android_assets_and_explicit_script_decisions_win() {
    let mut normal = with_phone();
    normal.insert("old/de/x.png".into(), vec![]);
    let report = untouched(normal);
    assert_eq!(report.status, "ready_android_tables");
    assert!(report.missing_ui_root.is_none());
    for requested in ["'windows'", "'android'", "get_platform_name()"] {
        let mut data = sample();
        data.insert(
            "system/init.lua".into(),
            INIT.replace("game.os=name_os", &format!("game.os={requested}"))
                .into_bytes(),
        );
        let r = untouched(data);
        match requested {
            "'windows'" => assert!(r.pc_touch_compat()),
            "'android'" => assert_eq!(r.status, "blocked_missing_android_tables"),
            _ => assert_eq!(r.status, "ready_custom_script"),
        }
    }
    let mut custom = sample();
    custom.insert(
        "entry.iet".into(),
        b"-- e:include('system/init.lua')".to_vec(),
    );
    assert_eq!(untouched(custom).status, "ready_custom_script");
}
#[test]
fn incomplete_families_invalid_tables_and_missing_menu_images_never_partly_publish() {
    for path in [
        "desktop/de/home/b.JPG",
        "desktop/de/book/save.jpg",
        "desktop/fr/book/load.png",
        "desktop/fr/settings.png",
        "desktop/de/message.PNG",
        LANG,
    ] {
        let mut partial = sample();
        partial.remove(path).unwrap();
        let r = untouched(partial);
        assert!(!r.can_launch && r.missing_required.contains(APP));
    }
    let mut mix = sample();
    mix.insert(FIRST.into(), b"lang = {}".to_vec());
    assert!(!untouched(mix).can_launch);
    for layout in [
        LAYOUT.replace("1366", "1365"),
        LAYOUT.replace("desktop/", "../desktop/"),
        LAYOUT.replace("desktop/", "system/"),
        LAYOUT.replace("de/", "../de/"),
        LAYOUT.replace("system={", "system={game_width=1200,"),
        LAYOUT.replace("game_uilang='de'", "game_uilang=get_lang()"),
        LAYOUT.replace("ui_path=\"desktop/\"", "ui_path=dir..'/'"),
        format!("{LAYOUT}\ninit.system.ui_path='other/'"),
    ] {
        let mut s = sample();
        s.insert(MAIN.into(), layout.into_bytes());
        assert!(!untouched(s).can_launch);
    }
    for lang in [
        PAGES.replace("ui_config1", "other"),
        PAGES.replace("\"message\"", "x"),
        PAGES.replace("book/load", "../book/load"),
        format!("{PAGES} overwrite()"),
        format!("lang={{a={}0{}}}", "{".repeat(40), "}".repeat(40)),
        "x".repeat(512 * 1024 + 1),
    ] {
        let mut s = sample();
        s.insert(LANG.into(), lang.into_bytes());
        assert!(!untouched(s).can_launch);
    }
}
#[test]
fn partial_phone_edition_keeps_its_existing_warning_instead_of_faking_a_working_ui() {
    let mut partial = with_phone();
    partial.remove("desktop/fr/book/load.png");
    let r = untouched(partial);
    assert!(r.can_launch);
    assert_eq!(r.missing_ui_root.as_deref(), Some("old/"));
    let mut mismatch = with_phone();
    mismatch.insert(MAIN.into(), LAYOUT.as_bytes().to_vec());
    assert!(untouched(mismatch).missing_ui_root.is_some());
    let mut empty = with_phone();
    empty.insert(APP.into(), Vec::new());
    assert_eq!(untouched(empty).status, "ready_android_tables");
}

#[test]
fn unsupported_options_remain_blocked_and_no_assets_are_fabricated() {
    let mut s = sample();
    s.get_mut("system.ini")
        .unwrap()
        .splice(0..10, b"[ANDROID]\nNO_SAVE=1\n".iter().copied());
    assert!(!untouched(s).can_launch);
}

fn with_movie() -> Files {
    let mut s = with_phone();
    for (key, root, suffix) in [(MAIN, "movie/", ".dat"), (APP, "movie/mobile/", ".mp4")] {
        let data = String::from_utf8(s[key].clone()).unwrap();
        let data = data
            .replace("movie_path=\"video/\"", "movie_path=\"old/\"")
            .replace(
                "movie_path=\"old/\"",
                &format!("movie_path='{root}',movie_ext='{suffix}'"),
            )
            .replace("init={", "init={movie={opening={file='op'}},");
        s.insert(key.into(), data.into_bytes());
    }
    s.insert("movie/op.dat".into(), b"0000ftypisom1234abcd".to_vec());
    s
}

#[test]
fn declared_pc_movie_is_a_playback_only_substitute_for_an_absent_mobile_folder() {
    let src = with_movie();
    let expected = src["movie/op.dat"].clone();
    let (raw, g) = mount(src);
    let r = &g.resources;
    for query in ["movie/mobile/op.ogv", "movie/mobile/op.mp4"] {
        assert!(raw.open_movie(query).unwrap().is_none());
        assert!(r.open(query).unwrap().is_none());
        assert!(!r.contains(query));
        let file = r.open_movie(query).unwrap().unwrap();
        assert_eq!(file.read_all(512).unwrap(), expected);
    }
    for query in [
        "movie/mobile/op_m.ogv",
        "movie/mobile/op.dat",
        "movie/op.ogv",
    ] {
        assert!(r.open_movie(query).unwrap().is_none());
    }
    assert!(r.open_movie("movie/../op.ogv").is_err());
}

#[test]
fn ambiguous_or_invalid_movie_fallback_does_not_affect_the_rest_of_the_game() {
    let name = "movie/mobile/op.ogv";
    for (file, contents) in [
        ("movie/mobile/extra.mp4", vec![2]),
        ("movie/mobile/op_m.ogv", vec![3]),
        ("movie/op_m.ogv", vec![4]),
        ("movie/op.dat", b"miscellaneous data here".to_vec()),
        ("movie/op.dat", vec![]),
    ] {
        let mut src = with_movie();
        src.insert(file.into(), contents);
        let (_, g) = mount(src);
        assert_eq!(g.inspect().unwrap().status, "ready_pc_ui");
        assert!(g.resources.open_movie(name).unwrap().is_none());
    }
    let mut src = with_movie();
    src.insert(name.into(), vec![9]);
    let (_, g) = mount(src);
    assert_eq!(
        g.resources
            .open_movie(name)
            .unwrap()
            .unwrap()
            .read_all(9)
            .unwrap(),
        vec![9]
    );
    for (a, b) in [
        ("opening=", "ending="),
        ("file='op'", "file='other'"),
        ("movie/'", "sound/'"),
        ("'.dat'", "'.ini'"),
        ("'.dat'", "'.dat',movie_ext='.dat'"),
    ] {
        let mut src = with_movie();
        let modified = String::from_utf8(src[MAIN].clone()).unwrap().replace(a, b);
        assert_ne!(modified.as_bytes(), src[MAIN]);
        src.insert(MAIN.into(), modified.into_bytes());
        let (_, g) = mount(src);
        assert_eq!(g.inspect().unwrap().status, "ready_pc_ui");
        assert!(g.resources.open_movie(name).unwrap().is_none());
    }
    let mut src = with_movie();
    src.insert("old/start.png".into(), vec![1]);
    let (_, g) = mount(src);
    assert_eq!(g.inspect().unwrap().status, "ready_android_tables");
    assert!(g.resources.open_movie(name).unwrap().is_none());
}
