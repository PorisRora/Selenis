// SPDX-License-Identifier: GPL-3.0-or-later
//! Small synthetic formats only. No bundled game, user save or SDK is read.
use selenis_content::*;
use sha1::{Digest, Sha1};
use std::{
    collections::{BTreeMap, BTreeSet},
    fs,
    io::{Cursor, Read, Seek, SeekFrom},
    path::PathBuf,
    sync::Arc,
};

fn word(dst: &mut Vec<u8>, n: usize) {
    dst.extend_from_slice(&(n as u32).to_le_bytes());
}
fn blob(dst: &mut Vec<u8>, bytes: &[u8]) {
    word(dst, bytes.len());
    dst.extend_from_slice(bytes);
}
fn pack(name: &str, body: &[u8], pf8: bool) -> Vec<u8> {
    let mut index = Vec::new();
    word(&mut index, 1);
    blob(&mut index, name.as_bytes());
    let meta = index.len();
    blob(&mut index, b"discarded/path\0");
    let payload = 7 + index.len() + 8 + 24;
    word(&mut index, payload);
    word(&mut index, body.len());
    let footer = index.len();
    for n in [2, meta, 0, 0, 0, footer] {
        word(&mut index, n);
    }
    let mut out = if pf8 {
        b"pf8".to_vec()
    } else {
        b"pf6".to_vec()
    };
    blob(&mut out, &index);
    assert_eq!(out.len(), payload);
    let mask = Sha1::digest(&index);
    for (i, &b) in body.iter().enumerate() {
        out.push(if pf8 { b ^ mask[i % 20] } else { b });
    }
    out
}
fn temporary(name: &str) -> PathBuf {
    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .unwrap()
        .parent()
        .unwrap()
        .join("build/tmp");
    fs::create_dir_all(&root).unwrap();
    let nonce = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap()
        .as_nanos();
    let path = root.join(format!("content-{name}-{}-{nonce}", std::process::id()));
    fs::create_dir(&path).unwrap();
    path
}

#[test]
fn stream_owns_mount_and_respects_member_relative_seek() {
    fn check<T: Send + Sync>() {}
    check::<Resources>();
    check::<ResourceStream>();
    check::<SaveStore>();
    let bytes = (0..=255).collect::<Vec<u8>>();
    for pf8 in [false, true] {
        let data = pack("image\\雪.png", &bytes, pf8);
        let r = Resources::from_pack_bytes(data.clone()).unwrap();
        let mut s = r.open("image/雪.png").unwrap().unwrap();
        assert!(!r.contains("image/雪.PNG"));
        drop(r);
        let mut copy = s.clone();
        let mut chunk = [0; 37];
        s.seek(SeekFrom::Start(19)).unwrap();
        s.read_exact(&mut chunk).unwrap();
        assert_eq!(&chunk, &bytes[19..56]);
        assert_eq!(copy.stream_position().unwrap(), 0);
        assert_eq!(s.read_at(255, &mut chunk).unwrap(), 1);
        assert_eq!(chunk[0], 255);
        assert!(s.read_at(257, &mut chunk).is_err());
        assert!(s.seek(SeekFrom::End(1)).is_err());
        assert_eq!(s.stream_position().unwrap(), 56);
        let mut corrupt = data;
        corrupt[7] = 2;
        assert!(Resources::from_pack_bytes(corrupt).is_err());
    }
}

#[test]
fn family_resolution_and_loose_priority() {
    let dir = temporary("family");
    fs::write(
        dir.join("system.ini"),
        b"[WINDOWS]\nWIDTH=1280\nHEIGHT=720\nBOOT=main.iet\n",
    )
    .unwrap();
    for (name, body) in [
        ("root.pfs", "base"),
        ("ROOT.PFS.1", "one"),
        ("root.pfs.10", "ten"),
        ("patch.pfs", "other"),
    ] {
        fs::write(dir.join(name), pack("main.iet", body.as_bytes(), true)).unwrap();
    }
    let game = PackagedGame::open(&dir, "ANDROID").unwrap();
    assert_eq!(game.section, "WINDOWS");
    assert_eq!(game.packs.len(), 3);
    assert_eq!(game.resources.read("main.iet").unwrap().unwrap(), b"ten");
    assert!(game.inspect().unwrap().can_launch);
    drop(game);
    fs::write(
        dir.join("root.pfs.01"),
        pack("main.iet", b"duplicate", false),
    )
    .unwrap();
    assert!(PackagedGame::open(&dir, "ANDROID").is_err());
    fs::remove_dir_all(dir).unwrap();
}
#[cfg(unix)]
#[test]
fn borrowed_document_cursor_is_untouched() {
    let dir = temporary("document");
    let path = dir.join("root.pfs");
    fs::write(&path, pack("clip", b"12345", true)).unwrap();
    let mut file = fs::File::open(&path).unwrap();
    file.seek(SeekFrom::Start(2)).unwrap();
    let r = Resources::from_pack_file(file.try_clone().unwrap()).unwrap();
    assert_eq!(r.read("clip").unwrap().unwrap(), b"12345");
    assert_eq!(file.stream_position().unwrap(), 2);
    fs::remove_dir_all(dir).unwrap();
}
#[test]
fn paths_are_explicit_and_atomic_alias_import_rejects_invalid_targets() {
    for bad in ["", "x/", "a//b", "../x", "/x", "C:\\x", "a\0b", "./test"] {
        assert!(resource_key(bad).is_err());
    }
    for bad in [
        "NUL.txt",
        "CONIN$",
        "COM¹.ctl",
        "save. ",
        ".Selenis-Isolated-owner",
    ] {
        assert!(save_key(bad).is_err());
    }
    let mut paths = MagicPaths::default();
    paths.set("ui", "image/gui").unwrap();
    assert_eq!(
        paths.resolve(":ui\\panel.png").unwrap().as_deref(),
        Some("image/gui/panel.png")
    );
    assert!(paths.resolve(":missing/../x").is_err());
    assert!(paths
        .restore_snapshot(&BTreeMap::from([("other".into(), "../bad".into())]))
        .is_err());
    assert_eq!(paths.resolve(":ui").unwrap().unwrap(), "image/gui");
}
#[test]
fn ini_duplicate_sections_decimal_and_legacy_charset() {
    let mut ini = IniDocument::parse(
        b"[A]\nGone=1\n[A]\nX=3\nX= -12xyz\nY=\nE\\=Q=1\n",
        EngineCharset::Utf8,
    )
    .unwrap();
    assert_eq!(ini.find_string("A", "Gone"), None);
    assert_eq!(ini.get_integer("A", "X", 1).unwrap(), -12);
    assert!(ini.get_boolean("A", "Y", true).unwrap());
    assert_eq!(ini.find_string("A", "E=Q"), Some("1"));
    ini.set_string("A", "X", "2147483648").unwrap();
    assert!(ini.get_integer("A", "X", 0).is_err());
    assert!(parse_system_ini(b"\xef\xbb\xbf[ANDROID]", SystemIniSourceEncoding::Utf8).is_err());
    let bytes = EngineCharset::Cp932.encode("日本語").unwrap();
    assert_eq!(EngineCharset::Cp932.decode(&bytes).unwrap(), "日本語");
    assert_eq!(
        engine_string_length(EngineCharset::Cp932, &bytes).unwrap(),
        3
    );
    assert!(EngineCharset::Cp932.decode(&[0x81]).is_err());
}

#[test]
fn inspection_resolves_iet_before_choosing_the_pc_touch_policy() {
    let init = br#"game.os = "windows"
local gos=game.os
local name='list_' .. gos
e:include('system/table/' .. name .. '.tbl')"#;
    let files = Resources::from_memory([
        (
            "system/main.iet",
            b"e:include('system/init.lua')".as_slice(),
        ),
        ("system/init.lua", init.as_slice()),
        ("system/table/list_windows.tbl", b""),
        ("unavailable.LUA.iet", b"[stop]"),
    ])
    .unwrap();
    let report = inspect_android_game(&files, "system/main", 1, true).unwrap();
    assert_eq!(report.entry.as_deref(), Some("system/main.iet"));
    assert!(report.can_launch && report.pc_touch_compat());
    assert!(
        detect_pc_touch_compat(&files, "system/main", 1, &SystemIniConfiguration::default())
            .unwrap()
    );
    for missing in ["unavailable.LUA", "system/absent"] {
        let missing = inspect_android_game(&files, missing, 1, true).unwrap();
        assert!(!missing.can_launch && missing.entry.is_none());
    }
    let direct = Resources::from_memory([("system/main", b"[stop]".as_slice())]).unwrap();
    let joined = Resources::chain([direct, files]).unwrap();
    let report = inspect_android_game(&joined, "system/main", 2, true).unwrap();
    assert_eq!(report.entry.as_deref(), Some("system/main"));
    assert!(report.can_launch && !report.pc_touch_compat());
}

#[test]
fn inspection_requires_executable_evidence_and_ignores_absent_language_table() {
    let init = br#"-- game.os='android'
        local ignored = [=[game.os="android"]=]
        game.os = "windows"
        local gos=game.os
        local name='list_' .. gos
        e:include('system/table/' .. name .. '.tbl')"#;
    let mut model = vec![0; 44];
    model[..5].copy_from_slice(b"PSB\0\x03");
    let base = Resources::from_memory([
        ("boot", b"e:include('system/init.lua')".as_slice()),
        ("system/init.lua", init.as_slice()),
        ("system/table/list_android_ja.tbl", b""),
        ("image/fg/sub/a.PSB", &model),
    ])
    .unwrap();
    let report = inspect_android_game(&base, "boot", 2, true).unwrap();
    assert!(report.has_emote && !report.can_launch);
    assert_eq!(report.script_os_mode, "forced_windows");
    assert_eq!(report.reason_code, "MISSING_WINDOWS_TABLES");
    let patch = Resources::from_memory([
        ("system/table/list_windows.tbl", vec![]),
        ("image/fg/sub/a.PSB", vec![]),
    ])
    .unwrap();
    let chain = Resources::chain([patch, base]).unwrap();
    let report = inspect_android_game(&chain, "boot", 2, true).unwrap();
    assert!(report.pc_touch_compat() && !report.has_emote);
    assert!(report
        .missing_languages
        .contains("system/table/list_windows_ja.tbl"));
    let parsed: serde_json::Value = serde_json::from_str(&report.json()).unwrap();
    assert!(parsed["reason_code"].is_null());
    let game = PackagedGame::from_resources(Arc::new(chain), "ANDROID");
    assert!(game.is_err());
}

#[test]
fn missing_ui_is_advisory_and_follows_the_winning_table() {
    fn inspect(table: &str, extra: &[&str]) -> GameInspection {
        inspect_for(table, extra, "game.path.ui = init.ui_path..lang")
    }
    fn inspect_for(table: &str, extra: &[&str], use_path: &str) -> GameInspection {
        let init = format!(
            "game.os='android'\nlocal gos=game.os\nlocal name='list_'..gos\n\
                    e:include('system/table/'..name..'.tbl')\n{use_path}"
        );
        let files = [
            ("boot", "e:include('system/init.lua')"),
            ("system/init.lua", init.as_str()),
            ("system/table/list_windows.tbl", "init={ui_path='pc/'}"),
            ("system/table/list_android.tbl", "init={ui_path='pc/'}"),
            ("pc/menu.png", "x"),
            ("pa2/button.png", "x"),
        ];
        let source = Resources::from_memory(files.map(|(k, v)| (k, v.as_bytes()))).unwrap();
        let override_files = std::iter::once(("system/table/list_android.tbl", table.as_bytes()))
            .chain(extra.iter().map(|&p| (p, &b"x"[..])));
        let mount =
            Resources::chain([Resources::from_memory(override_files).unwrap(), source]).unwrap();
        inspect_android_game(&mount, "boot", 2, true).unwrap()
    }
    let nested =
        "init={a={ui_path='other/'},system={ui_path='pa/',x={1}},lang={}}\n csv={refs={1,2}}";
    let path = "local px = init.system.ui_path..ln";
    let result = inspect_for(nested, &[], path);
    assert!(result.can_launch);
    assert_eq!(result.missing_ui_root.as_deref(), Some("pa/"));
    assert!(inspect_for(nested, &["pa/title/bg.png"], path)
        .missing_ui_root
        .is_none());
    assert!(inspect_for(nested, &[], "").missing_ui_root.is_none());
    for uncertain in [
        "init={other={ui_path='pa/'}}",
        "init={system={ui_path='pa/'},system={ui_path='pc/'}}",
        "init={system={ui_path='pa/'},['system']=data}",
        "init={system={ui_path='pa/'}} csv={v=init.system}",
        "init={system={ui_path='pa/'}} init.system.ui_path='pc/'",
        "init={system={ui_path=platform()}}",
        "init={system={ui_path='pa/'}} csv={a={}} init={}",
    ] {
        assert!(
            inspect_for(uncertain, &[], path).missing_ui_root.is_none(),
            "{uncertain}"
        );
    }
    let data =
        "\u{feff}-- ui_path='ignored/'\ninit={a={ui_path='inner/'},ui_path=\"pa/\",group={1,2}}";
    let missing = inspect(data, &[]);
    assert_eq!(missing.missing_ui_root.as_deref(), Some("pa/"));
    assert!(missing.can_launch && missing.missing_required.is_empty());
    assert_eq!(missing.status, "ready_android_tables");
    let parsed: serde_json::Value = serde_json::from_str(&missing.json()).unwrap();
    assert_eq!(parsed["schema_version"], 1);
    assert!(parsed["reason_code"].is_null());
    assert_eq!(parsed["missing_ui_root"], "pa/");
    assert!(inspect(data, &["pa/ja/title.png"])
        .missing_ui_root
        .is_none());
    for uncertain in [
        "init={ui_path=prefix..'/'}",
        "init={ui_path='pa/'..lang}",
        "init={ui_path='pa/',ui_path='pc/'}",
        "init={ui_path='pa/',['ui_path']='pc/'}",
        "init={ui_path='pa/'} init.ui_path='pc/'",
        "init={other={ui_path='pa/'}}",
        "init={ui_path='../'}",
        "init={ui_path='system/ui/'}",
        "init={a=[=[ui_path='pa/']=]}",
        "init={ui_path='pa/'",
    ] {
        let report = inspect(uncertain, &[]);
        assert!(
            report.can_launch && report.missing_ui_root.is_none(),
            "{uncertain}"
        );
    }
}

#[test]
fn asb_respects_c_prefix_and_first_duplicate_parameter() {
    fn string(out: &mut Vec<u8>, s: &[u8]) {
        blob(out, s);
        out.push(0);
    }
    let mut data = b"ASB\0\0".to_vec();
    word(&mut data, 2);
    word(&mut data, 1);
    string(&mut data, b"label");
    let offset = data.len();
    word(&mut data, 0);
    string(&mut data, b"print\0ignored");
    word(&mut data, 3);
    word(&mut data, 2);
    for value in [b"first".as_slice(), b"last"] {
        string(&mut data, b"data");
        string(&mut data, value);
    }
    let doc = decode_asb(&data, "s.asb").unwrap();
    assert_eq!(doc.record_offsets, [offset]);
    assert_eq!(doc.labels["label"], 0);
    assert_eq!(doc.blocks[0].parameters["data"], "first");
    data.pop();
    assert!(decode_asb(&data, "s.asb").is_err());
}
#[test]
fn iet_conditionals_aliases_and_raw_lua() {
    let ini = IniDocument::parse(b"[wait]\n0=time\n1=input", EngineCharset::Utf8).unwrap();
    let data = b"*start\n[if exp=x][print data=\"a\\]b\"][else][@][/if]\nwait 30,1\n[lua]\nreturn 42\n[/lua]";
    let doc =
        decode_script_with_ini(data, "scripts/a.iet", EngineCharset::Utf8, Some(&ini)).unwrap();
    assert_eq!(doc.labels["start"], 0);
    assert_eq!(doc.blocks[0].parameters[CONDITIONAL_INDEX_KEY], "3");
    assert_eq!(doc.blocks[1].parameters["data"], "a]b");
    assert_eq!(doc.blocks[2].name, CONDITIONAL_GOTO_NAME);
    assert_eq!(doc.blocks[2].parameters[CONDITIONAL_INDEX_KEY], "4");
    assert_eq!(doc.blocks[4].parameters["time"], "30");
    assert_eq!(doc.blocks[5].parameters["script"], "\nreturn 42\n");
    assert!(!doc.blocks[5].loader_lua_complete);
    assert!(decode_iet(b"[if][else][else][/if]", "a").is_err());
    assert!(decode_iet(b"/*", "a").is_err());
    let encoded = EngineCharset::Cp932.encode("*a\n表現@\n").unwrap();
    let doc = decode_script(&encoded, "test.iet", EngineCharset::Cp932).unwrap();
    assert_eq!(doc.blocks[0].parameters["data"], "表現");
    assert_eq!(doc.record_offsets, [3, 7]);
}

#[test]
fn pluto_preserves_binary_and_graph_identity() {
    let graph = PlutoGraph {
        root: PlutoValue::Table(0),
        tables: vec![vec![(
            PlutoValue::String(vec![0, 255]),
            PlutoValue::Table(0),
        )]],
    };
    for width in [4, 8] {
        let mut bytes = encode_pluto(&graph, width).unwrap();
        assert!(is_native_saved_table(&bytes));
        assert_eq!(decode_pluto(&bytes).unwrap(), graph);
        assert_eq!(lossless_bytes(&lossless_text(&bytes)), bytes);
        bytes.push(0);
        assert!(decode_pluto(&bytes).is_err());
    }
    let invalid = PlutoGraph {
        root: PlutoValue::Number(f64::NAN),
        ..Default::default()
    };
    assert!(encode_pluto(&invalid, 8).is_err());
}

#[test]
fn bow_template_known_sections_and_opaque_fields_survive() {
    let mut archive = make_default_bows_archive();
    assert_eq!(archive.sections.len(), 75);
    let caret = BowCaretSnapshot {
        path: "scenario/a.iet".into(),
        block_index: 42,
        block: ScriptTag {
            line: 7,
            name: "wait".into(),
            ..Default::default()
        },
        ..Default::default()
    };
    archive.set_section(encode_bow_caret_section(3, &caret).unwrap());
    archive.set_section(BowSaveSection {
        tag: 1000,
        payload: vec![1, 2, 3],
        subframes: vec![BowSubframe {
            rel_offset: 0,
            tags: vec![(9, 2)],
        }],
    });
    let mut data = encode_bow_archive(&archive).unwrap();
    let restored = decode_bow_archive(&data, "BOWS").unwrap();
    assert_eq!(archive, restored);
    assert_eq!(
        decode_bow_caret_section(restored.find_section(3).unwrap()).unwrap(),
        caret
    );
    assert_eq!(
        decode_bow_variables_section(restored.find_section(30).unwrap())
            .unwrap()
            .local_scopes
            .len(),
        2
    );
    assert_eq!(
        decode_bow_font_defaults(restored.find_section(63).unwrap()).unwrap(),
        BowFontProperty::native_defaults()
    );
    assert_eq!(
        decode_bow_backlog(restored.find_section(31).unwrap()).unwrap(),
        BowBacklogData::default()
    );
    assert!(decode_bow_archive(&data, "BOWG").is_err());
    data[8..12].copy_from_slice(&u32::MAX.to_le_bytes());
    assert!(decode_bow_archive(&data, "BOWS").is_err());
}
#[test]
fn bow_system_globals_are_disjoint_and_legacy_history_retained() {
    let data = lossless_text(&[0xff, 0, 0x81]);
    let vars = BTreeMap::from([
        ("g.x".into(), data.clone()),
        ("s.y".into(), "12".into()),
        ("local".into(), "1".into()),
    ]);
    let history = BTreeMap::from([("a".into(), BTreeSet::from([-1, 0, 1]))]);
    let global = encode_bowg_global_data(&vars, &history).unwrap();
    let (g, full) = decode_bowg_global_data(&global).unwrap();
    assert_eq!(g, BTreeMap::from([("g.x".into(), data)]));
    assert_eq!(history, full);
    assert_eq!(
        bounded_bow_history(&full).unwrap()["a"],
        BTreeSet::from([0, 1])
    );
    let sys = encode_bowx_system_data(&vars).unwrap();
    assert_eq!(
        decode_bowx_system_data(&sys).unwrap(),
        BTreeMap::from([("s.y".into(), "12".into())])
    );
}
#[test]
fn png_and_unassociated_capture() {
    let pixel = slot_thumbnail(
        &[128, 0, 64, 128, 8, 8, 8, 0],
        2,
        1,
        2,
        1,
        AlphaMode::Associated,
    )
    .unwrap();
    assert_eq!(pixel, [255, 0, 128, 128, 0, 0, 0, 0]);
    let mut png = encode_slot_png(&pixel, 2, 1).unwrap();
    assert!(read_png_comments(&png).unwrap().is_empty());
    let mut reader = png::Decoder::new(Cursor::new(&png)).read_info().unwrap();
    let mut decoded = vec![0; reader.output_buffer_size()];
    reader.next_frame(&mut decoded).unwrap();
    assert_eq!(decoded, pixel);
    drop(reader);
    png[29] ^= 1;
    assert!(read_png_comments(&png).is_err());
}
#[test]
fn store_isolated_group_failure_reopen_and_thumbnail() {
    let dir = temporary("store");
    fs::write(dir.join("personal.dat"), b"unknown data").unwrap();
    let data = encode_bow_archive(&make_default_bows_archive()).unwrap();
    fs::write(dir.join("slot.dat"), &data).unwrap();
    let store = SaveStore::new(&dir).unwrap();
    assert!(SaveStore::new(&dir).is_err());
    assert!(store.contains("slot.dat") && !store.contains("personal.dat"));
    assert!(store.write("personal.dat", b"new").is_err());
    let slot = StorySlotStore::new(store.clone(), "").unwrap();
    let png = encode_slot_png(&[0; 4], 1, 1).unwrap();
    slot.publish_with_thumbnails("other.dat", &data, &[("other.png", &png)])
        .unwrap();
    assert!(store
        .write_group(&[("other.dat", b"bad"), ("../escape", b"x")])
        .is_err());
    assert_eq!(store.read("other.dat").unwrap().unwrap(), data);
    assert!(store.rename("other.png", "gallery/test.png").unwrap());
    assert!(store.remove("gallery/test.png").unwrap());
    drop(slot);
    drop(store);
    let reopened = SaveStore::new(&dir).unwrap();
    assert!(reopened.contains("other.dat"));
    assert_eq!(fs::read(dir.join("personal.dat")).unwrap(), b"unknown data");
    drop(reopened);
    fs::remove_dir_all(dir).unwrap();
}

#[test]
fn android_per_game_marker_is_above_scoped_save_data() {
    let root = temporary("android-scope");
    let path = SaveDataPath::from_host(&root, "save/").unwrap();
    assert_eq!(
        path.map_script_file("save//slot.dat").unwrap().as_deref(),
        Some("save/slot.dat")
    );
    let scoped = SaveStore::open_native_saves(path.store_root(), path.directory()).unwrap();
    scoped
        .write_group(&[("saveg.dat", b"globals"), ("system.dat", b"system")])
        .unwrap();
    assert!(root.join(".selenis-isolated-owner").is_file());
    assert!(root.join("save/saveg.dat").is_file());
    assert!(!root.join("save/.selenis-isolated-owner").exists());
    assert!(!scoped.contains("../system.dat"));
    assert_eq!(scoped.list("").unwrap(), ["saveg.dat", "system.dat"]);
    drop(scoped);
    let reopened = SaveStore::open_native_saves(&root, "save").unwrap();
    assert_eq!(reopened.read("system.dat").unwrap().unwrap(), b"system");
    drop(reopened);
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn larger_model_read_uses_explicit_resource_budget() {
    let dir = temporary("audit-model-limit");
    let path = dir.join("model.psb");
    const SIZE: usize = (64 << 20) + 1;
    let mut f = fs::File::create_new(&path).unwrap();
    std::io::Write::write_all(&mut f, b"PSB\0\x03\0\0\0").unwrap();
    f.set_len(SIZE as u64).unwrap();
    drop(f);
    let assets = Resources::from_directory(&dir, "image/fg").unwrap();
    let supported = assets.first_supported_psb().unwrap().map(str::to_owned);
    let stream = assets.open("image/fg/model.psb").unwrap().unwrap();
    let script_rejected =
        assets.read("image/fg/model.psb").is_err() && stream.read_all(64 << 20).is_err();
    let asset_result = stream.read_all(128 << 20).map(|v| v.len());
    drop(stream);
    drop(assets);
    fs::remove_file(&path).unwrap();
    fs::remove_dir(&dir).unwrap();
    assert_eq!(supported.as_deref(), Some("image/fg/model.psb"));
    assert!(script_rejected);
    assert_eq!(
        asset_result.expect("asset read incorrectly used the script cap"),
        SIZE
    );
}

#[test]
fn script_file_identity_survives_rename_but_not_replacement_or_unlink() {
    fn exercise(store: &SaveStore) {
        let a = store
            .open_file("a.bin", SaveFileMode::Truncate)
            .unwrap()
            .unwrap();
        assert_eq!(a.write_at(0, b"one").unwrap(), 3);
        a.flush().unwrap();
        assert!(store.rename("a.bin", "b.bin").unwrap());
        a.write_at(3, b"more").unwrap();
        a.flush().unwrap();
        assert_eq!(store.read("b.bin").unwrap().unwrap(), b"onemore");
        assert!(!store.contains("a.bin"));
        store
            .write_group(&[("b.bin", b"replacement"), ("c.bin", b"sibling")])
            .unwrap();
        a.write_at(0, b"old").unwrap();
        a.flush().unwrap();
        assert_eq!(store.read("b.bin").unwrap().unwrap(), b"replacement");
        let old = store
            .open_file("b.bin", SaveFileMode::Update)
            .unwrap()
            .unwrap();
        assert!(store.remove("b.bin").unwrap());
        old.write_at(0, b"stale").unwrap();
        old.flush().unwrap();
        assert!(!store.contains("b.bin"));
        store.write("b.bin", b"current").unwrap();
        old.write_at(0, b"still stale").unwrap();
        old.flush().unwrap();
        assert_eq!(store.read("b.bin").unwrap().unwrap(), b"current");
    }
    exercise(&SaveStore::memory());
    let root = temporary("save-handles");
    exercise(&SaveStore::open_native_saves(&root, "save").unwrap());
    {
        let store = SaveStore::open_native_saves(&root, "save").unwrap();
        assert_eq!(store.list("").unwrap(), ["b.bin", "c.bin"]);
        assert_eq!(store.read("b.bin").unwrap().unwrap(), b"current");
        assert_eq!(store.read("c.bin").unwrap().unwrap(), b"sibling");
    }
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn unsuccessful_save_rename_keeps_original_handle_bound() {
    let root = temporary("save-rename");
    {
        let store = SaveStore::open_native_saves(&root, "save").unwrap();
        store
            .write_group(&[("a.bin", b"a"), ("b.bin", b"b")])
            .unwrap();
        let file = store
            .open_file("a.bin", SaveFileMode::Append)
            .unwrap()
            .unwrap();
        file.write_at(0, b"!").unwrap();
        assert!(store.rename("a.bin", "b.bin").is_err());
        assert_eq!(store.read("a.bin").unwrap().unwrap(), b"a");
        assert!(file.is_dirty().unwrap());
        file.flush().unwrap();
        assert_eq!(store.read("a.bin").unwrap().unwrap(), b"a!");
        assert_eq!(store.read("b.bin").unwrap().unwrap(), b"b");
        let new = store
            .open_file("new.bin", SaveFileMode::Append)
            .unwrap()
            .unwrap();
        new.write_at(0, b"new").unwrap();
        assert!(store.rename("new.bin", "b.bin").is_err());
        assert!(!store.contains("new.bin"));
        assert!(new.is_dirty().unwrap());
        assert!(store.rename("new.bin", "fresh.bin").unwrap());
        assert_eq!(store.read("fresh.bin").unwrap().unwrap(), b"new");
    }
    fs::remove_dir_all(root).unwrap();
}
