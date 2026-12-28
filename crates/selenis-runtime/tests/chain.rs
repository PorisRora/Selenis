// SPDX-License-Identifier: GPL-3.0-or-later
//! Synthetic fixtures only. Exercise the public game/host boundary and
//! independent BOWS replay with and without our private sections.
use selenis_content::{
    decode_bow_archive, decode_bow_map_string_block_vec_section, encode_bow_archive, Resources,
    SaveStore,
};
use selenis_runtime::*;
use std::sync::{Arc, Mutex};

#[derive(Default)]
struct Client {
    retired: Mutex<Vec<u64>>,
    steps: Mutex<Vec<u64>>,
    audio: Mutex<Vec<Media>>,
}
impl Host for Client {
    fn pc_touch_compat(&self) -> bool {
        true
    }
    fn image_size(&self, path: &str) -> Result<Option<(u32, u32)>> {
        Ok(match path {
            "button.png" => Some((64, 32)),
            "thumb.png" => Some((8, 32)),
            _ => None,
        })
    }
    fn emote_version(&self) -> &str {
        "test"
    }
    fn create_emote(&self, _: &Emote) -> Result<()> {
        Ok(())
    }
    fn drop_emote(&self, id: u64) {
        self.retired.lock().unwrap().push(id);
    }
    fn capture_emote(&self, _: u64) -> Result<Vec<u8>> {
        Ok(vec![41])
    }
    fn restore_emote(&self, _: u64, b: &[u8]) -> Result<()> {
        assert_eq!(b, [41]);
        Ok(())
    }
    fn emote_call(&self, id: u64, name: &str, _: &[Arg]) -> Result<Vec<Arg>> {
        if name == "progress" {
            self.steps.lock().unwrap().push(id);
        }
        Ok(Vec::new())
    }
    fn media(&self, m: &Media) -> Result<()> {
        self.audio.lock().unwrap().push(m.clone());
        Ok(())
    }
    fn playback(&self, channel: &str) -> Playback {
        let log = self.audio.lock().unwrap();
        match log.iter().rev().find(|m| match m {
            Media::Play { id, .. } | Media::Stop { id, .. } => id == channel,
            _ => false,
        }) {
            Some(Media::Play { file, .. }) => Playback {
                playing: true,
                width: if file == "wide.ogv" { 1280 } else { 320 },
                height: 180,
                ..Default::default()
            },
            _ => Playback::default(),
        }
    }
    fn video_still(&self, channel: &str) -> Option<Arc<Bitmap>> {
        let last = self.playback(channel);
        last.playing.then(|| {
            Arc::new(Bitmap {
                width: last.width,
                height: last.height,
                rgba: vec![
                    if last.width == 320 { 13 } else { 42 };
                    (last.width * last.height * 4) as usize
                ]
                .into(),
            })
        })
    }
}
fn fixture() -> (Runtime, Arc<Client>) {
    let assets = Resources::from_memory([
        ("main.iet", b"[stop]".to_vec()),
        ("data.txt", b"abcdef".to_vec()),
    ])
    .unwrap();
    let host = Arc::new(Client::default());
    let mut r = Runtime::new(
        Arc::new(assets),
        Some(Arc::new(SaveStore::memory())),
        host.clone(),
        Options::default(),
    )
    .unwrap();
    r.boot("main").unwrap();
    r.tick(1).unwrap();
    (r, host)
}
fn standard(bytes: &[u8]) -> Vec<u8> {
    let mut a = decode_bow_archive(bytes, "BOWS").unwrap();
    a.sections.retain(|s| s.tag <= 84);
    encode_bow_archive(&a).unwrap()
}
fn tag(r: &mut Runtime, s: &str) {
    r.run_lua("fixture", s.as_bytes()).unwrap();
}
fn tap(r: &mut Runtime, x: f32, y: f32) {
    r.input(Input::Down { id: 1, x, y }).unwrap();
    r.input(Input::Up { id: 1, x, y }).unwrap();
    r.tick(16).unwrap();
}
#[test]
fn renamed_tree_preserves_neighbours_and_post_tween_overrides() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        local e=engine
        for _,id in ipairs{"9.1","90","9a","2","2.6"} do e:tag{"lyc",id=id,width=8,height=7,color="aaaaaa"} end
        e:tag{"lyrename",id="02",to="09"}
        e:tag{"lyrename",id="9",to="9"}
        e:tag{"lyrename",id="missing",to="9"}
        e:tag{"lyprop",id="9",left=10}
        e:tag{"lytween",id="9",param="left",from=10,to=20,time=1}
        e:tag("flip")"#,
    );
    r.tick(20).unwrap();
    tag(
        &mut r,
        r#"engine:tag{"lyprop",id="9",left=30};engine:tag("flip")"#,
    );
    let bytes = r.save_to_memory().unwrap();
    let a = decode_bow_archive(&bytes, "BOWS").unwrap();
    let table = decode_bow_map_string_block_vec_section(a.find_section(26).unwrap()).unwrap();
    for k in ["9", "9.6", "90", "9a"] {
        assert!(table.contains_key(k), "{k}");
    }
    for k in ["2", "2.6", "9.1"] {
        assert!(!table.contains_key(k), "{k}");
    }
    for wire in [standard(&bytes), bytes] {
        r.load_from_memory(&wire).unwrap();
        let f = r.frame();
        assert_eq!(f.layers.len(), 4);
        assert_eq!(
            f.layers
                .iter()
                .find(|d| d.id.as_ref() == "9")
                .unwrap()
                .transform
                .tx,
            30.
        );
    }
}
#[test]
fn shared_full_frame_edit_roundtrips_once_and_rejects_bad_extent() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        engine:tag{"lyc",id="1",width=1920,height=1080,color="000000"}
        engine:tag{"lyedit",id="1",mode="negative"}
        engine:tag("flip")"#,
    );
    let slot = r.save_to_memory().unwrap();
    let mut a = decode_bow_archive(&slot, "BOWS").unwrap();
    let key = u32::from_le_bytes(*b"SR02");
    let sec = a.find_section(key).unwrap();
    assert!((8294400..9000000).contains(&sec.payload.len()));
    assert_eq!(
        u32::from_le_bytes(sec.payload[8..12].try_into().unwrap()),
        1
    );
    for wire in [standard(&slot), slot] {
        r.load_from_memory(&wire).unwrap();
        let f = r.frame();
        let Source::Pixels(p) = &f.layers[0].source else {
            panic!("edited image lost")
        };
        assert_eq!(p.rgba.len(), 8294400);
        assert!(p.rgba.iter().all(|v| *v == 255));
    }
    a.sections
        .iter_mut()
        .find(|v| v.tag == key)
        .unwrap()
        .payload[12..16]
        .fill(255);
    let prior = r.frame();
    assert!(r
        .load_from_memory(&encode_bow_archive(&a).unwrap())
        .is_err());
    assert!(Arc::ptr_eq(&prior.layers, &r.frame().layers));
}
#[test]
fn textual_tween_endpoints_do_not_abort_dialog_or_break_standard_saves() {
    let (mut player, _) = fixture();
    tag(
        &mut player,
        r#"
        local e=engine
        e:tag{"lyc",id="4",width=8,height=8,color="000000"}
        e:tag{"lyprop",id="4",top=16,left=12}
        e:tag{"lytween",id="4",param="top",from="off",to="0",time=100}
        e:tag{"lytween",id="4",param="left",from="20",to="disabled",time=100}
        e:tag{"trans",type=1,time=50}
        "#,
    );
    player.tick(150).unwrap();
    let transform = player.frame().layers[0].transform;
    assert_eq!((transform.tx, transform.ty), (0., 0.));
    let slot = player.save_to_memory().unwrap();
    for bytes in [standard(&slot), slot] {
        let (mut restored, _) = fixture();
        restored.load_from_memory(&bytes).unwrap();
        assert_eq!(restored.frame().layers[0].transform, transform);
    }
    tag(
        &mut player,
        r#"
        assert(not pcall(function()
          engine:tag{"lytween",id="4",param="top",from="25",to="1e200",time=30}
        end))
        engine:tag("flip")
        "#,
    );
    player.tick(16).unwrap();
    assert_eq!(player.frame().layers[0].transform, transform);
}

#[test]
fn window_callbacks_survive_both_formats_and_bad_ids_roll_back() {
    use selenis_content::{
        decode_bow_block_section, decode_bow_map_i32_block_section,
        encode_bow_map_i32_block_section,
    };
    let (mut player, _) = fixture();
    tag(
        &mut player,
        r#"
        local e=engine
        e:tag{"setonwindowbutton",handler="calllua",["function"]="fallback"}
        e:tag{"setonwindowbutton",button="0",handler="calllua",["function"]="close_1"}
        e:tag{"setonwindowbutton",button="1",handler="calllua",["function"]="max"}
        e:tag{"setonwindowbutton",button="2",label="min"}
        e:tag{"setonwindowbutton",button="0",handler="calllua",["function"]="close_2"}
        e:tag{"delonwindowbutton",button="1"}
    "#,
    );
    let saved = player.save_to_memory().unwrap();
    for data in [standard(&saved), saved] {
        let (mut target, _) = fixture();
        target.load_from_memory(&data).unwrap();
        let bytes = target.save_to_memory().unwrap();
        let mut wire = decode_bow_archive(&standard(&bytes), "BOWS").unwrap();
        let default = decode_bow_block_section(wire.find_section(77).unwrap()).unwrap();
        let mut keyed = decode_bow_map_i32_block_section(wire.find_section(83).unwrap()).unwrap();
        assert_eq!(default.parameters["function"], "fallback");
        assert_eq!(keyed.len(), 2);
        assert_eq!(keyed[&0].parameters["function"], "close_2");
        assert_eq!(keyed[&2].parameters["label"], "min");
        assert!(!keyed[&2].parameters["file"].is_empty());
        keyed
            .get_mut(&0)
            .unwrap()
            .parameters
            .insert("button".into(), "2".into());
        wire.set_section(encode_bow_map_i32_block_section(83, &keyed).unwrap());
        tag(
            &mut target,
            r#"engine:tag{"var",name="sceneid",data="before"}"#,
        );
        assert!(target
            .load_from_memory(&encode_bow_archive(&wire).unwrap())
            .is_err());
        assert_eq!(target.variable("sceneid").as_deref(), Some("before"));
        tag(&mut target, r#"engine:tag{"delonwindowbutton"}"#);
        let remaining = decode_bow_archive(&target.save_to_memory().unwrap(), "BOWS").unwrap();
        assert!(
            decode_bow_block_section(remaining.find_section(77).unwrap())
                .unwrap()
                .name
                .is_empty()
        );
        assert_eq!(
            decode_bow_map_i32_block_section(remaining.find_section(83).unwrap()).unwrap()[&0]
                .parameters["function"],
            "close_2"
        );
    }
}

#[test]
fn early_single_window_entry_migrates_without_becoming_the_default() {
    use selenis_content::{decode_bow_block_section, decode_bow_map_i32_block_section};
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"engine:tag{"setonwindowbutton",button="0",handler="calllua",["function"]="old"}"#,
    );
    let mut a = decode_bow_archive(&r.save_to_memory().unwrap(), "BOWS").unwrap();
    let extra = a
        .sections
        .iter_mut()
        .find(|s| s.tag == u32::from_le_bytes(*b"SR01"))
        .unwrap();
    let mut json: serde_json::Value = serde_json::from_slice(&extra.payload).unwrap();
    let script = json["game"]["script"].as_object_mut().unwrap();
    let old = script.remove("window_buttons").unwrap();
    script.get_mut("events").unwrap()["onwindowbutton"] = old["0"].clone();
    extra.payload = serde_json::to_vec(&json).unwrap();
    let (mut loaded, _) = fixture();
    loaded
        .load_from_memory(&encode_bow_archive(&a).unwrap())
        .unwrap();
    let result = decode_bow_archive(&loaded.save_to_memory().unwrap(), "BOWS").unwrap();
    assert!(decode_bow_block_section(result.find_section(77).unwrap())
        .unwrap()
        .name
        .is_empty());
    assert_eq!(
        decode_bow_map_i32_block_section(result.find_section(83).unwrap()).unwrap()[&0].parameters
            ["function"],
        "old"
    );
}

#[test]
fn standard_move_history_keeps_endpoints_and_live_deletions_separate() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        local e=engine
        for i=1,4 do e:tag{"lyc",id=tostring(i),width=8,height=8,color="abcdef"} end
        e:tag{"lyprop",id="1",top=9}
        e:tag{"lytween",id="1",param="left",from=0,to=20,time=100,loop=0,yoyo=1}
        e:tag{"lytween",id="1",param="top",to=50,time=100,yoyo=1}
        e:tag{"lytween",id="2",param="left",from=3,to=17,time=100,loop=-1}
        e:tag{"lytween",id="3",param="left",from=2,to=9,time=300,delete=1}
        e:tag{"lytween",id="4",param="left",from=0,to=10,time=400,loop=-1}
        e:tag{"lytweendel",id="4"}
        e:tag("flip")
        "#,
    );
    r.tick(50).unwrap();
    let slot = r.save_to_memory().unwrap();
    let a = decode_bow_archive(&slot, "BOWS").unwrap();
    let map = decode_bow_map_string_block_vec_section(a.find_section(26).unwrap()).unwrap();
    let prop = map["1"].iter().find(|b| b.name == "lyprop").unwrap();
    assert_eq!(prop.parameters["left"], "20");
    assert_eq!(prop.parameters["top"], "9");
    for id in ["1", "4"] {
        assert!(map[id].iter().all(|b| b.name != "lytween"));
    }
    for id in ["2", "3"] {
        assert!(map[id].iter().any(|b| b.name == "lytween"));
    }
    let (mut full, _) = fixture();
    full.load_from_memory(&slot).unwrap();
    let frame = full.frame();
    let live = frame.layers.iter().find(|v| v.id.as_ref() == "1").unwrap();
    assert!(live.transform.tx > 0. && live.transform.tx < 20.);
    let (mut wire, _) = fixture();
    wire.load_from_memory(&standard(&slot)).unwrap();
    let frame = wire.frame();
    let endpoint = frame.layers.iter().find(|v| v.id.as_ref() == "1").unwrap();
    assert_eq!((endpoint.transform.tx, endpoint.transform.ty), (20., 9.));
    wire.tick(350).unwrap();
    tag(&mut wire, r#"engine:tag("flip")"#);
    assert!(!wire.frame().layers.iter().any(|v| v.id.as_ref() == "3"));
}

#[test]
fn old_raw_moves_use_loop_precedence_and_do_not_replay_callbacks() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"engine:tag{"lyc",id="4",width=8,height=8,color="bbbbbb"}; engine:tag("flip")"#,
    );
    let mut a = decode_bow_archive(&standard(&r.save_to_memory().unwrap()), "BOWS").unwrap();
    let mut items = decode_bow_map_string_block_vec_section(a.find_section(26).unwrap()).unwrap();
    let lane = items.get_mut("4").unwrap();
    let mut old = lane[0].clone();
    old.name = "lytween".into();
    old.parameters = [
        ("id", "4"),
        ("param", "left"),
        ("from", "off"),
        ("to", "23px"),
        ("yoyo", "1"),
        ("repeat", "0"),
        ("time", "5"),
        ("function", "invalid_method"),
    ]
    .into_iter()
    .map(|(k, v)| (k.to_string(), v.to_string()))
    .collect();
    lane.push(old);
    a.set_section(selenis_content::encode_bow_map_string_block_vec_section(26, &items).unwrap());
    let bytes = encode_bow_archive(&a).unwrap();
    r.load_from_memory(&bytes).unwrap();
    assert_eq!(r.frame().layers[0].transform.tx, 23.);
    r.tick(12).unwrap();
    assert_eq!(r.frame().layers[0].transform.tx, 23.);
}

#[test]
fn medium_restore_decodes_before_publication_and_survives_rejection() {
    let (mut game, _) = fixture();
    tag(
        &mut game,
        r#"
        engine:tag{"var",name="sceneid",data="start"}
        local shared = {n=1}
        function verify_state() assert(shared.n==1) end
        function reject_resume()
            shared.n = 40
            engine:tag{"var",name="sceneid",data="bad"}
            error("reject prepared restore")
        end
        engine:setEventHandler{onLoad="reject_resume"}
        engine:tag{"save",file="branch.dat"}
    "#,
    );
    let data = game.save_to_memory().unwrap();
    let mut archive = decode_bow_archive(&data, "BOWS").unwrap();
    let key = u32::from_le_bytes(*b"SR01");
    let section = archive.sections.iter_mut().find(|v| v.tag == key).unwrap();
    // JSON permits trailing blanks. Exercise a large supplemental section
    // without changing a story variable, checksum or script instruction.
    section.payload.resize(192 * 1024, b' ');
    let valid = encode_bow_archive(&archive).unwrap();
    let target = archive.sections.iter_mut().find(|v| v.tag == key).unwrap();
    target.payload[0] = b'!';
    let damaged = encode_bow_archive(&archive).unwrap();
    tag(
        &mut game,
        r#"engine:tag{"var",name="sceneid",data="current"}"#,
    );
    assert!(game.load_from_memory(&damaged).is_err());
    assert_eq!(game.variable("sceneid").as_deref(), Some("current"));
    game.load_from_memory(&valid).unwrap();
    assert_eq!(game.variable("sceneid").as_deref(), Some("start"));
    let result = game.run_lua("test", br#"engine:tag{"load",file="branch.dat"}"#);
    assert!(result.unwrap_err().contains("reject prepared restore"));
    assert_eq!(game.variable("sceneid").as_deref(), Some("start"));
    tag(&mut game, "verify_state()");
    game.load_from_memory(&standard(&valid)).unwrap();
    assert_eq!(game.variable("sceneid").as_deref(), Some("start"));
}

#[test]
fn cold_restore_keeps_tween_phase_a_second_time() {
    let (mut a, _) = fixture();
    tag(
        &mut a,
        r#"
        engine:tag{"lyc",id="4",width=8,height=8,color="000000"}
        engine:tag{"lytween",id="4",param="left",from=0,to=100,time=10000}
        engine:tag("flip")"#,
    );
    for _ in 0..8 {
        a.tick(1000).unwrap();
    }
    let slot = a.save_to_memory().unwrap();
    let (mut b, _) = fixture();
    b.load_from_memory(&slot).unwrap();
    for n in [1, 16, 983] {
        a.tick(n).unwrap();
        b.tick(n).unwrap();
        assert_eq!(a.frame().layers[0].transform, b.frame().layers[0].transform);
    }
    let next = b.save_to_memory().unwrap();
    let (mut c, _) = fixture();
    c.load_from_memory(&next).unwrap();
    for n in [1, 999, 50] {
        a.tick(n).unwrap();
        c.tick(n).unwrap();
        assert_eq!(a.frame().layers[0].transform, c.frame().layers[0].transform);
    }
}
#[test]
fn failing_load_restores_local_closure_cells_and_private_reader() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        local cursor=assert(io.open("data.txt","rb"))
        assert(cursor:read(1)=="a")
        local n, hidden, missing=3,{v=7},nil
        local other=hidden
        function fail(e,p)
            n=99
            missing=true
            hidden.v=88
            hidden={v=1}
            assert(cursor:read(1)=="b")
            cursor:close()
            error("reject candidate")
        end
        function check()
            assert(n==3 and missing==nil and other==hidden and hidden.v==7)
            assert(cursor:read(2)=="bc")
        end
        engine:setEventHandler{onLoad="fail"}
        engine:tag{"save",file="save0001.dat"}"#,
    );
    let e = r
        .run_lua("reject", br#"engine:tag{"load",file="save0001.dat"}"#)
        .unwrap_err();
    assert!(e.contains("reject candidate"), "{e}");
    tag(&mut r, "check()");
}
#[test]
fn optional_music_body_tracks_presence_across_load_stop_and_resave() {
    use selenis_content::{
        decode_bow_block_section, decode_bow_u8_section, encode_bow_block_section, ScriptTag,
    };
    let (mut r, h) = fixture();
    let silent = r.save_to_memory().unwrap();
    let mut legacy = decode_bow_archive(&standard(&silent), "BOWS").unwrap();
    assert_eq!(legacy.sections.len(), 75);
    assert_eq!(
        decode_bow_u8_section(legacy.find_section(28).unwrap()).unwrap(),
        0
    );
    assert!(legacy.find_section(29).is_none());

    // Older Rust slots wrote an empty block even when no music was active.
    legacy.set_section(encode_bow_block_section(29, &ScriptTag::default()).unwrap());
    let previous = encode_bow_archive(&legacy).unwrap();
    r.load_from_memory(&previous).unwrap();
    assert!(decode_bow_archive(&r.save_to_memory().unwrap(), "BOWS")
        .unwrap()
        .find_section(29)
        .is_none());

    tag(&mut r, r#"engine:tag{"splay",file="bgm",loop=1}"#);
    let playing = standard(&r.save_to_memory().unwrap());
    let active = decode_bow_archive(&playing, "BOWS").unwrap();
    assert_eq!(active.sections.len(), 76);
    assert_eq!(
        decode_bow_u8_section(active.find_section(28).unwrap()).unwrap(),
        1
    );
    let block = decode_bow_block_section(active.find_section(29).unwrap()).unwrap();
    assert_eq!(block.name, "splay");
    let i = active.sections.iter().position(|s| s.tag == 28).unwrap();
    assert_eq!(active.sections[i + 1].tag, 29);
    h.audio.lock().unwrap().clear();
    r.load_from_memory(&playing).unwrap();
    assert!(h
        .audio
        .lock()
        .unwrap()
        .iter()
        .any(|m| matches!(m,Media::Play {file,..} if file=="bgm")));
    tag(&mut r, r#"engine:tag{"sstop"}"#);
    let stopped = decode_bow_archive(&standard(&r.save_to_memory().unwrap()), "BOWS").unwrap();
    assert_eq!(stopped.sections.len(), 75);
    assert_eq!(
        decode_bow_u8_section(stopped.find_section(28).unwrap()).unwrap(),
        0
    );
    assert!(stopped.find_section(29).is_none());
    assert!(stopped.find_section(31).is_some());

    let mut incomplete = active;
    incomplete.sections.retain(|s| s.tag != 29);
    let (mut other, _) = fixture();
    tag(&mut other, r#"engine:tag{"var",name="keep",data=23}"#);
    assert!(other
        .load_from_memory(&encode_bow_archive(&incomplete).unwrap())
        .is_err());
    assert_eq!(other.variable("keep").as_deref(), Some("23"));
}

#[test]
fn loop_fading_out_cannot_reappear_on_slot_load() {
    let (mut r, h) = fixture();
    tag(
        &mut r,
        r#"engine:tag{"splay",file="bgm",loop=1};engine:tag{"sfadeout",time=500}"#,
    );
    let bytes = r.save_to_memory().unwrap();
    assert!(decode_bow_archive(&bytes, "BOWS")
        .unwrap()
        .find_section(29)
        .is_none());
    for wire in [standard(&bytes), bytes] {
        h.audio.lock().unwrap().clear();
        r.load_from_memory(&wire).unwrap();
        assert!(!h
            .audio
            .lock()
            .unwrap()
            .iter()
            .any(|m| matches!(m, Media::Play { .. })));
    }
}
#[test]
fn frozen_transition_and_wire_restore_do_not_follow_a_reused_channel() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"engine:tag{"video",id="4",file="small.ogv",loop=0};engine:tag("flip")"#,
    );
    let wire = standard(&r.save_to_memory().unwrap());
    tag(
        &mut r,
        r#"engine:tag{"video",id="4",file="wide.ogv",loop=0};engine:tag{"trans",type=1,time=80}"#,
    );
    let f = r.frame();
    let old = &f.transition.as_ref().unwrap().previous;
    assert!(matches!(&old[0].source,Source::Pixels(p) if p.rgba[0]==13));
    assert_eq!(f.layers[0].bounds.width, 1280.);
    r.tick(100).unwrap();
    r.load_from_memory(&wire).unwrap();
    assert_eq!(r.frame().layers[0].bounds.width, 320.);
    let (mut cold, _) = fixture();
    cold.load_from_memory(&wire).unwrap();
    assert_eq!(cold.frame().layers[0].bounds.width, 320.);
    tag(
        &mut cold,
        r#"engine:tag{"lydel",id="4"};engine:tag{"trans",type=1,time=100}"#,
    );
    assert!(matches!(
        cold.frame().transition.unwrap().previous[0].source,
        Source::Pixels(_)
    ));
}
#[test]
fn hidden_film_key_owns_an_actor_until_real_detach() {
    let (mut r, h) = fixture();
    tag(
        &mut r,
        r#"
        actor=assert(engine:createEmoteLayer{id="2",files={"a.psb"}})
        engine:tag{"anime",mode="init",id="2",loop=-1}
        engine:tag{"anime",mode="add",id="2",time=100,file="button.png"}
        engine:tag{"anime",mode="end",id="2",time=200}
        engine:tag("flip")"#,
    );
    r.tick(1).unwrap();
    let old = r.frame();
    r.tick(50).unwrap();
    assert!(Arc::ptr_eq(&old.layers, &r.frame().layers));
    r.tick(60).unwrap();
    assert!(matches!(r.frame().layers[0].source, Source::Image(_)));
    assert!(h.retired.lock().unwrap().is_empty());
    let wire = r.save_to_memory().unwrap();
    r.load_from_memory(&wire).unwrap();
    let count = h.steps.lock().unwrap().len();
    r.tick(100).unwrap();
    assert!(matches!(r.frame().layers[0].source, Source::Emote(_)));
    assert_eq!(h.steps.lock().unwrap().len(), count + 1);
    tag(&mut r, r#"engine:tag{"lydel",id="2"};engine:tag("flip")"#);
    r.tick(10).unwrap();
    assert_eq!(h.retired.lock().unwrap().len(), 2);
}
#[test]
fn transformed_links_obey_the_published_projection_and_clip() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        seen=0
        function pressed(e,p) seen=seen+1 end
        engine:tag{"chgmsg",id="4.1",layered=1}
        engine:tag{"link",handler="calllua",["function"]="pressed"}
        engine:tag{"print",data="hello"}
        engine:tag("/link")
        engine:tag{"lyprop",id="4",left=200,top=70,xscale=125}
        engine:tag("flip")"#,
    );
    let f = r.frame();
    let d = f
        .layers
        .iter()
        .find(|d| matches!(d.source, Source::Text(_)))
        .unwrap();
    let (x, y) = d
        .transform
        .point(d.bounds.width * 0.5, d.bounds.height * 0.5);
    tap(&mut r, x - 200., y - 70.);
    tag(&mut r, "assert(seen==0)");
    tap(&mut r, x, y);
    tag(
        &mut r,
        r#"assert(seen==1);engine:tag{"lyprop",id="4",clip="0,0,1,1"};engine:tag("flip")"#,
    );
    tap(&mut r, x, y);
    tag(&mut r, "assert(seen==1)");
}
#[test]
fn slider_capture_begins_in_clip_and_keeps_last_valid_move() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        engine:tag{"slider",id="7.1",width=64,background_path="button.png",
          controller_path="thumb.png",var_name="volume",var_min=0,var_max=100}
        engine:tag{"lyprop",id="7",clip="0,0,30,32"}
        engine:tag("flip")"#,
    );
    for (down, expected) in [(40., "0"), (10., "100")] {
        r.input(Input::Down {
            id: 1,
            x: down,
            y: 10.,
        })
        .unwrap();
        r.input(Input::Move {
            id: 1,
            x: 60.,
            y: 10.,
        })
        .unwrap();
        r.tick(16).unwrap();
        assert_eq!(r.variable("volume").as_deref(), Some(expected));
        r.input(Input::Cancel).unwrap();
        r.tick(16).unwrap();
        tag(&mut r, "assert(engine:getMousePoint().x==-1)");
    }
}
#[test]
fn cancellation_discards_unfinished_rollover_but_not_a_completed_tap() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        hits=0
        function over(e,p) hits=hits+1 end
        engine:tag{"lyc",id="2",file="button.png"}
        engine:tag{"lyevent",id="2",type="rollover",mode="init",handler="calllua",["function"]="over"}
        engine:tag("flip")"#,
    );
    r.input(Input::Down {
        id: 1,
        x: 10.,
        y: 8.,
    })
    .unwrap();
    r.input(Input::Cancel).unwrap();
    r.tick(17).unwrap();
    tag(&mut r, "assert(hits==0 and engine:getMousePoint().x==-1)");
    r.input(Input::Down {
        id: 1,
        x: 10.,
        y: 8.,
    })
    .unwrap();
    r.input(Input::Up {
        id: 1,
        x: 10.,
        y: 8.,
    })
    .unwrap();
    r.input(Input::Down {
        id: 3,
        x: 9.,
        y: 1.,
    })
    .unwrap();
    r.input(Input::Cancel).unwrap();
    r.tick(17).unwrap();
    tag(&mut r, "assert(hits==1)");
}
#[test]
fn zero_wait_revoked_by_replacement_or_a_real_new_input() {
    for replace in [false, true] {
        let (mut r, _) = fixture();
        tag(
            &mut r,
            r#"
        function click(e,p) e:tag{"wait",input=1,time=0} end
        function out(e,p) rolls=rolls+1 end
        rolls=0
        function button()
        engine:tag{"lyc",id="1",file="button.png"}
        engine:tag{"lyevent",id="1",type="click",mode="init",handler="calllua",["function"]="click"}
        engine:tag{"lyevent",id="1",type="rollout",mode="init",handler="calllua",["function"]="out"}
        engine:tag("flip")
        end
        button()"#,
        );
        tap(&mut r, 4., 4.);
        if replace {
            tag(&mut r, "button()");
        } else {
            r.input(Input::Key {
                code: 65,
                down: true,
            })
            .unwrap();
        }
        r.tick(16).unwrap();
        tag(&mut r, "assert(engine:getMousePoint().x==-1)");
        tag(
            &mut r,
            if replace {
                "assert(rolls==0)"
            } else {
                "assert(rolls==1)"
            },
        );
    }
}
#[test]
fn physical_key_pulse_uses_two_ticks_and_independent_keys() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        n=0
        function check(e,p)
          n=n+1
          if n==1 then assert(e:isDown(8) and e:isDownEdge(8) and e:isDecide(8) and e:isDown(32) and not e:isUpEdge(8)) end
          if n==2 then assert(not e:isDown(8) and e:isUpEdge(8) and not e:isDecide(8)) end
          if n==3 then assert(not e:isUpEdge(8)) end
          ok=n
        end
        engine:setEventHandler{onEnterFrame="check"}"#,
    );
    for (code, down) in [(8, true), (8, false), (32, true)] {
        r.input(Input::Key { code, down }).unwrap();
    }
    for _ in 0..3 {
        r.tick(16).unwrap();
    }
    tag(&mut r, "assert(ok==3)");
}
#[test]
fn late_film_eof_retires_once_even_when_the_image_does_not_change() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        engine:tag{"anime",mode="init",id="1",file="button.png",loop=0}
        engine:tag{"anime",mode="end",id="1",time=100}
        engine:tag("flip")"#,
    );
    let old = r.frame();
    for dt in [16, 50, 34, 1000] {
        r.tick(dt).unwrap();
        assert!(Arc::ptr_eq(&old.layers, &r.frame().layers));
    }
}

#[test]
fn collecting_dead_file_handles_must_not_abort_a_live_load() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        local it=assert(io.open("data.txt","rb")):lines()
        function reject()
            assert(it()=="abcdef")
            error("rollback after gc")
        end
        function check_reader() assert(it()=="abcdef") end
        engine:setEventHandler{onLoad="reject"}
        engine:tag{"save",file="save0001.dat"}
        for i=1,48 do
            local f=assert(io.open("data.txt","rb"))
            if i%2==0 then f:close() end
        end
        collectgarbage("collect")"#,
    );
    let e = r
        .run_lua("reject", br#"engine:tag{"load",file="save0001.dat"}"#)
        .unwrap_err();
    assert!(e.contains("rollback after gc"), "{e}");
    tag(&mut r, "check_reader()");
    let good = r.save_to_memory().unwrap();
    r.load_from_memory(&good).unwrap();
}

#[test]
fn named_load_keeps_only_the_outgoing_pose_and_frozen_video_until_transition_end() {
    let (mut game, host) = fixture();
    tag(
        &mut game,
        r#"
        engine:tag{"video",id="4",file="wide.ogv",loop=0}
        engine:tag("flip")
        engine:tag{"save",file="slot.dat"}
        old=assert(engine:createEmoteLayer{id="2",files={"a.psb"}})
        engine:tag{"video",id="4",file="small.ogv",loop=0}
        engine:tag("flip")
    "#,
    );
    game.tick(16).unwrap();
    let actor = game
        .frame()
        .layers
        .iter()
        .find_map(|draw| match &draw.source {
            Source::Emote(id) => Some(*id),
            _ => None,
        })
        .unwrap();
    tag(
        &mut game,
        r#"engine:tag{"load",file="slot.dat",type=1,time=250}"#,
    );
    let before = game.frame().transition.unwrap().previous;
    assert!(before.iter().any(|d| d.source == Source::Emote(actor)));
    assert!(before
        .iter()
        .any(|d| matches!(&d.source, Source::Pixels(p) if p.rgba[0] == 13)));
    assert!(!host.retired.lock().unwrap().contains(&actor));
    tag(
        &mut game,
        "assert(not pcall(function() old:isAnimating() end))",
    );
    game.tick(125).unwrap();
    assert!(!host.retired.lock().unwrap().contains(&actor));
    game.tick(130).unwrap();
    assert!(game.frame().transition.is_none());
    assert_eq!(&*host.retired.lock().unwrap(), &[actor]);
}

#[test]
fn auto_waits_for_named_se() {
    let (mut r, host) = fixture();
    tag(
        &mut r,
        r#"
        engine:tag{'automode',syncse='vo'}
        engine:tag{'exec',command='automode',mode=1}
        engine:tag{'seplay',id='vo',file='voice.ogg'}
        engine:tag('@')
    "#,
    );
    r.tick(16).unwrap();
    assert!(host.playback("se:vo").playing);
    r.tick(1100).unwrap();
    assert_eq!(
        r.status(),
        Status::Waiting,
        "an explicitly synchronized se is still playing"
    );
    tag(&mut r, "engine:tag{'sestop',id='vo'}");
    r.tick(16).unwrap();
    assert_ne!(r.status(), Status::Waiting);
}

#[test]
fn auto_stop_policy() {
    for (flag, expected) in [("0", "1"), ("1", "0")] {
        let (mut r, _) = fixture();
        tag(&mut r, &format!(
            "engine:tag{{'automode',stopbystop='{flag}'}};engine:tag{{'exec',command='automode',mode=1}};engine:tag('stop')"
        ));
        assert_eq!(r.status(), Status::Stopped);
        assert_eq!(
            r.variable("s.status.automode").as_deref(),
            Some(expected),
            "stopbystop={flag}"
        );
    }
}

#[test]
fn auto_flags_written_to_standard_sections() {
    let (mut r, _) = fixture();
    tag(&mut r, "engine:tag{'automode',syncse='voice,mouth',stopbystop='0'};engine:tag{'automode',allow='1'}");
    let bytes = standard(&r.save_to_memory().unwrap());
    let a = decode_bow_archive(&bytes, "BOWS").unwrap();
    let voices =
        selenis_content::decode_bow_string_vec_section(a.find_section(35).unwrap()).unwrap();
    let stop = selenis_content::decode_bow_u8_section(a.find_section(58).unwrap()).unwrap();
    assert_eq!(
        (voices, stop),
        (vec!["voice".to_string(), "mouth".to_string()], 0)
    );
    for saved in [bytes, r.save_to_memory().unwrap()] {
        let (mut target, _) = fixture();
        target.load_from_memory(&saved).unwrap();
        tag(
            &mut target,
            "engine:tag{'exec',command='automode',mode=1};engine:tag('stop')",
        );
        assert_eq!(target.variable("s.status.automode").as_deref(), Some("1"));
        tag(
            &mut target,
            "engine:tag{'seplay',id='mouth',file='line.ogg'};engine:tag('@')",
        );
        target.tick(16).unwrap();
        target.tick(1100).unwrap();
        assert_eq!(target.status(), Status::Waiting);
        tag(&mut target, "engine:tag{'sestop',id='mouth'}");
        target.tick(16).unwrap();
        assert_ne!(target.status(), Status::Waiting);
    }
}

#[test]
fn auto_cancel_from_nested_handler() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        "engine:tag{'exec',command='automode',mode=1};engine:tag('@')",
    );
    r.tick(16).unwrap();
    assert_eq!(r.execution_state().wait, "auto");
    tag(
        &mut r,
        r#"
        function disable_auto(e) e:tag{'exec',command='automode',mode=0} end
        selenis.dispatchEvent{'test',handler='calllua',['function']='disable_auto'}
    "#,
    );
    r.tick(16).unwrap();
    assert_eq!(r.variable("s.status.automode").as_deref(), Some("0"));
    assert_eq!(r.status(), Status::Waiting);
    r.tick(1100).unwrap();
    assert_eq!(
        r.status(),
        Status::Waiting,
        "stale auto deadline advanced the caller"
    );
    r.input(Input::Advance).unwrap();
    r.tick(16).unwrap();
    assert_ne!(r.status(), Status::Waiting);
}

#[test]
fn skip_replaces_same_named_effect() {
    let (mut r, host) = fixture();
    tag(&mut r, "engine:tag{'seplay',id='fx',file='old.ogg',loop=1}");
    assert!(host.playback("se:fx").playing);
    tag(
        &mut r,
        r#"
        engine:tag{'exec',command='skip',mode=1}
        engine:tag{'seplay',id='fx',file='suppressed.ogg',skippable=1}
    "#,
    );
    assert_eq!(r.variable("s.status.commandskip").as_deref(), Some("1"));
    assert!(
        !host.playback("se:fx").playing,
        "skip must suppress the new sound after stopping the old one"
    );
    let requests = host.audio.lock().unwrap();
    assert!(!requests
        .iter()
        .any(|x| matches!(x, Media::Play{file,..} if file=="suppressed.ogg")));
}

#[test]
fn skip_does_not_suppress_music() {
    let (mut r, host) = fixture();
    tag(
        &mut r,
        r#"
        engine:tag{'exec',command='skip',mode=1}
        engine:tag{'splay',file='bgm.ogg',skippable=1}
    "#,
    );
    assert!(
        host.playback("bgm").playing,
        "seplay suppression must not affect splay"
    );
}

#[test]
fn tween_sync_beats_delete() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        engine:tag{'lyc',id='1',width=4,height=4,color='ffffff'}
        engine:tag('flip')
        engine:tag{'lytween',id='1',param='left',to=12,time=10,sync=1,delete=1}
    "#,
    );
    assert_eq!(r.frame().layers.len(), 1);
    r.tick(16).unwrap();
    tag(&mut r, "engine:tag('flip')");
    let f = r.frame();
    assert_eq!(f.layers.len(), 1, "the sync completion must exclude delete");
    assert_eq!(f.layers[0].transform.tx, 12.);
}

#[test]
fn main_numeric_spelling() {
    let (mut r, _) = fixture();
    tag(&mut r, "engine:tag{'var',name='test.num',data='0012'}");
    assert_eq!(r.variable("test.num").as_deref(), Some("0012"));
    tag(
        &mut r,
        "engine:tag{'var',name='test.num',system='length',source='abcdefghijkl'}",
    );
    assert_eq!(
        r.variable("test.num").as_deref(),
        Some("0012"),
        "main SetInteger should retain the equal numeric spelling"
    );
}

#[test]
fn text_center_append_matches_one_shot() {
    fn positions(piece: &str) -> Vec<(f32, f32)> {
        let (mut r, _) = fixture();
        tag(
            &mut r,
            "engine:tag{'font',width=100,size=20,align='center'}",
        );
        tag(&mut r, piece);
        r.frame()
            .layers
            .iter()
            .map(|d| (d.transform.tx, d.transform.ty))
            .collect()
    }
    let whole = positions("engine:tag{'print',data='AB'}");
    assert_eq!(whole.len(), 2);
    assert_eq!(
        positions("engine:tag{'print',data='A'};engine:tag{'print',data='B'}"),
        whole
    );
}

#[test]
fn layered_reselection_preserves_published_message() {
    let (mut r, _) = fixture();
    tag(&mut r, "engine:tag{'chgmsg',id='4',layered=1,stack=0};engine:tag{'print',data='A'};engine:tag('flip')");
    assert_eq!(r.frame().layers.len(), 1);
    tag(
        &mut r,
        "engine:tag{'chgmsg',id='4',layered=1,stack=0};engine:tag{'print',data='B'}",
    );
    assert_eq!(
        r.frame().layers.len(),
        1,
        "explicit replacement of a layered message leaked to CURRENT"
    );
    tag(&mut r, "engine:tag('flip')");
    assert_eq!(r.frame().layers.len(), 2);
}

#[test]
fn layered_message_numeric_spelling() {
    let (mut r, _) = fixture();
    tag(&mut r, "engine:tag{'chgmsg',id='04',layered=1,stack=0};engine:tag{'print',data='A'};engine:tag('flip')");
    assert!(r
        .frame()
        .layers
        .iter()
        .any(|v| matches!(&v.source, Source::Text(t) if t.text=="A")));
}

#[test]
fn hold_threshold() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        count=0
        engine:setUseTouchHold(true)
        function edge(e) if e:isPush(143) then count=count+1 end end
        engine:setEventHandler{onEnterFrame='edge'}
    "#,
    );
    r.input(Input::Down {
        id: 1,
        x: 100.,
        y: 100.,
    })
    .unwrap();
    r.tick(1).unwrap();
    r.tick(600).unwrap();
    tag(&mut r, "assert(count==0, '600ms should not trigger hold')");
    r.tick(400).unwrap();
    tag(&mut r, "assert(count==1, '1001ms should trigger one hold')");
}

#[test]
fn hold_tolerates_small_drift() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        count=0
        engine:setUseTouchHold(true)
        function edge(e) if e:isPush(143) then count=count+1 end end
        engine:setEventHandler{onEnterFrame='edge'}
    "#,
    );
    r.input(Input::Down {
        id: 1,
        x: 100.,
        y: 100.,
    })
    .unwrap();
    r.tick(1).unwrap();
    r.input(Input::Move {
        id: 1,
        x: 101.,
        y: 101.,
    })
    .unwrap();
    r.tick(500).unwrap();
    r.tick(501).unwrap();
    tag(
        &mut r,
        "assert(count==1, 'a single unit of drift must not cancel hold')",
    );
}

#[test]
fn diagonal_drag_below_flick_axes() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        count=0
        engine:setFlickSensitivity(40)
        function edge(e) for key=151,154 do if e:isPush(key) or e:isDecide(key) then count=count+1 end end end
        engine:setEventHandler{onEnterFrame='edge'}
    "#,
    );
    r.input(Input::Down {
        id: 1,
        x: 100.,
        y: 100.,
    })
    .unwrap();
    r.tick(16).unwrap();
    r.input(Input::Move {
        id: 1,
        x: 130.,
        y: 130.,
    })
    .unwrap();
    r.tick(16).unwrap();
    r.input(Input::Up {
        id: 1,
        x: 130.,
        y: 130.,
    })
    .unwrap();
    r.tick(16).unwrap();
    r.tick(16).unwrap();
    tag(&mut r, "assert(count==0, 'each axis is below threshold')");
}

#[test]
fn all_fingers_released() {
    let (mut r, _) = fixture();
    for id in 0..6 {
        r.input(Input::Down {
            id,
            x: 100.,
            y: 100.,
        })
        .unwrap();
    }
    r.tick(16).unwrap();
    for id in 0..6 {
        r.input(Input::Up {
            id,
            x: 100.,
            y: 100.,
        })
        .unwrap();
    }
    r.tick(16).unwrap();
    r.tick(16).unwrap();
    tag(&mut r, "assert(engine:getTouchCount()==0); for i=138,142 do assert(not engine:isDown(i),'stuck key '..i) end");
}

#[test]
fn raw_filter_updates_later_key() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        hits=''
        for _,k in ipairs{8,32} do engine:tag{'setonpush',key=k} end
        engine:setEventFilter(function(e,n,p)
            hits=hits..p.key..' '
            if p.key=='8' then e:overrideKey{key=32,status=0} end
            return 2
        end)
    "#,
    );
    for code in [8, 32] {
        r.input(Input::Key { code, down: true }).unwrap();
    }
    r.tick(16).unwrap();
    tag(&mut r, "assert(hits=='8 ', hits)");
}

#[test]
fn voice_is_not_inherently_skippable() {
    let (mut r, host) = fixture();
    tag(
        &mut r,
        r#"
        engine:tag{'exec',command='skip',mode=1}
        engine:tag{'voice',id='vo',file='speech.ogg',skippable=0}
    "#,
    );
    assert_eq!(r.variable("s.status.commandskip").as_deref(), Some("1"));
    assert!(
        host.playback("se:vo").playing,
        "voice explicitly requested skippable=0"
    );
}

#[test]
fn movie_click_cannot_dispatch_underlying_button() {
    let (mut r, h) = fixture();
    tag(
        &mut r,
        r#"
        behind=0
        function button(e) behind=behind+1 end
        engine:tag{'lyc',id='1',file='button.png'}
        engine:tag{'lyevent',id='1',type='click',mode='init',handler='calllua',['function']='button'}
        engine:tag('flip')
        engine:setEventFilter(function(e,n,p)
            if n=='lyevent' and p.type=='click' then behind=behind+1 end
            return 2
        end)
        engine:tag{'video',file='clip.ogv',skip=1}
    "#,
    );
    assert!(h.playback("video").playing);
    tap(&mut r, 4., 4.);
    assert!(!h.playback("video").playing);
    tag(&mut r, "assert(behind==0,'click leaked through movie')");
}

#[test]
fn movie_ends_touch_hold_mode() {
    let (mut r, h) = fixture();
    tag(
        &mut r,
        r#"
        count=0
        function keys(e) if e:isPush(143) then count=count+1 end end
        engine:setEventHandler{onEnterFrame='keys'}
        engine:setUseTouchHold(true)
        engine:tag{'video',file='clip.ogv',skip=0}
    "#,
    );
    r.input(Input::Down {
        id: 1,
        x: 20.,
        y: 20.,
    })
    .unwrap();
    r.tick(16).unwrap();
    r.tick(600).unwrap();
    r.tick(500).unwrap();
    assert!(h.playback("video").playing);
    tag(
        &mut r,
        "assert(count==0,'unexpected touch hold in a movie')",
    );
}

#[test]
fn auto_defaults_to_stop_and_preserves_unrelated_timer() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        "engine:tag{'exec',command='automode',mode=1};engine:tag('stop')",
    );
    assert_eq!(r.variable("s.status.automode").as_deref(), Some("0"));
    tag(&mut r, "engine:tag{'exec',command='automode',mode=1};engine:tag{'wait',time=200};engine:tag{'exec',command='automode',mode=0}");
    r.tick(200).unwrap();
    assert_eq!(r.execution_state().wait, "timer");
    r.tick(1).unwrap();
    assert_ne!(r.status(), Status::Waiting);
}

#[test]
fn named_auto_sync_does_not_wait_for_unrelated_voice() {
    let (mut r, _) = fixture();
    tag(&mut r, "engine:tag{'automode',syncse='vo'};engine:tag{'exec',command='automode',mode=1};engine:tag{'voice',id='other',file='voice.ogg'};engine:tag('@')");
    r.tick(16).unwrap();
    r.tick(1100).unwrap();
    assert_ne!(r.status(), Status::Waiting);
}

#[test]
fn layered_append_without_conversion_remains_live_and_explicit_replacement_round_trips() {
    let (mut r, _) = fixture();
    tag(&mut r, "engine:tag{'chgmsg',id='04',layered=1,stack=0};engine:tag{'print',data='A'};engine:tag('flip')");
    tag(
        &mut r,
        "engine:tag{'chgmsg',id='04',stack=0};engine:tag{'print',data='B'}",
    );
    assert_eq!(r.frame().layers.len(), 2);
    tag(
        &mut r,
        "engine:tag{'chgmsg',id='04',layered=1,stack=0};engine:tag{'print',data='C'}",
    );
    assert_eq!(r.frame().layers.len(), 2);
    let saved = r.save_to_memory().unwrap();
    let (mut r, _) = fixture();
    r.load_from_memory(&saved).unwrap();
    assert_eq!(r.frame().layers.len(), 2);
    tag(&mut r, "engine:tag('flip')");
    assert_eq!(r.frame().layers.len(), 3);
    let (mut wire, _) = fixture();
    wire.load_from_memory(&standard(&saved)).unwrap();
    assert_eq!(wire.frame().layers.len(), 3);
    assert!(wire
        .frame()
        .layers
        .iter()
        .all(|draw| draw.id.as_ref() == "4"));
}

#[test]
fn right_alignment_reaches_full_width_at_the_same_positions_as_one_print() {
    fn row(src: &str) -> Vec<f32> {
        let (mut r, _) = fixture();
        tag(&mut r, "engine:tag{'font',width=30,size=20,align='right'}");
        tag(&mut r, src);
        r.frame().layers.iter().map(|d| d.transform.tx).collect()
    }
    let whole = row("engine:tag{'print',data='ABC'}");
    assert_eq!(whole.len(), 3);
    assert_eq!(row("engine:tag{'print',data='A'};engine:tag{'print',data='B'};engine:tag{'print',data='C'}"), whole);
}

#[test]
fn raw_filter_can_enable_a_later_registered_key() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        hits=''
        for _,k in ipairs{8,32} do engine:tag{'setonpush',key=k} end
        engine:setEventFilter(function(e,n,p)
            hits=hits..p.key..' '
            if p.key=='8' then e:overrideKey{key=32,status=32} end
            return 2
        end)
    "#,
    );
    r.input(Input::Key {
        code: 8,
        down: true,
    })
    .unwrap();
    r.tick(16).unwrap();
    tag(&mut r, "assert(hits=='8 32 ', hits)");
}

#[test]
fn hold_rejects_a_prior_excursion_and_resets_on_cancel() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        hits=0
        function count_hold(e) if e:isPush(143) then hits=hits+1 end end
        engine:setEventHandler{onEnterFrame='count_hold'}
        engine:setUseTouchHold(true)
    "#,
    );
    r.input(Input::Down {
        id: 1,
        x: 0.,
        y: 0.,
    })
    .unwrap();
    r.input(Input::Move {
        id: 1,
        x: 11.,
        y: 0.,
    })
    .unwrap();
    r.input(Input::Move {
        id: 1,
        x: 0.,
        y: 0.,
    })
    .unwrap();
    r.tick(1001).unwrap();
    tag(&mut r, "assert(hits==0)");
    r.input(Input::Cancel).unwrap();
    r.input(Input::Down {
        id: 1,
        x: 1.,
        y: 1.,
    })
    .unwrap();
    r.tick(1001).unwrap();
    r.tick(1001).unwrap();
    tag(&mut r, "assert(hits==1 and not engine:isDown(138))");
}

#[test]
fn pending_sync_waits_without_publishing_or_firing_delete() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        engine:tag{'lyc',id='5',width=4,height=4,color='ffffff'}
        engine:tag{'lytween',id='5',param='left',to=15,time=40,sync=1,delete=1}
    "#,
    );
    r.tick(20).unwrap();
    assert_eq!(r.execution_state().wait, "tween");
    assert!(r.frame().layers.is_empty());
    r.tick(20).unwrap();
    assert_ne!(r.status(), Status::Waiting);
    assert!(r.frame().layers.is_empty());
    tag(&mut r, "engine:tag('flip')");
    assert_eq!(r.frame().layers[0].transform.tx, 15.);
}

#[test]
fn cancelling_touch_keeps_key_edges_in_separate_frames() {
    let (mut r, _) = fixture();
    tag(
        &mut r,
        r#"
        counts = {}
        function edges(e)
            table.insert(counts, {
                down=e:isDown(17), released=e:isUpEdge(17),
                touches=e:getTouchCount(), gesture=e:isDown(138) or e:isDecide(138)
            })
        end
        engine:setEventHandler{onEnterFrame='edges'}
    "#,
    );
    r.input(Input::Key {
        code: 17,
        down: true,
    })
    .unwrap();
    r.input(Input::Down {
        id: 2,
        x: 21.,
        y: 3.,
    })
    .unwrap();
    r.input(Input::Key {
        code: 17,
        down: false,
    })
    .unwrap();
    r.input(Input::CancelTouches).unwrap();
    r.tick(16).unwrap();
    r.tick(16).unwrap();
    tag(
        &mut r,
        r#"
        assert(counts[1].down and not counts[1].released)
        assert(not counts[2].down and counts[2].released)
        assert(counts[1].touches==0 and not counts[1].gesture)
    "#,
    );
}

#[test]
fn auto_sync_ignores_loops_but_waits_for_later_one_shot() {
    let (mut r, host) = fixture();
    tag(
        &mut r,
        r#"
        engine:tag{'automode',syncse='ambience,line'}
        engine:tag{'exec',command='automode',mode=1}
        engine:tag{'seplay',id='ambience',file='wind.ogg',loop=1}
        engine:tag{'seplay',id='line',file='line.ogg'}
        engine:tag('@')
    "#,
    );
    r.tick(16).unwrap();
    r.tick(1100).unwrap();
    assert_eq!(
        r.status(),
        Status::Waiting,
        "the named one-shot is still live"
    );
    tag(&mut r, "engine:tag{'sestop',id='line'}");
    r.tick(16).unwrap();
    assert!(host.playback("se:ambience").playing);
    assert_ne!(
        r.status(),
        Status::Waiting,
        "the named loop must not stall AUTO"
    );
}

#[test]
fn auto_sync_distinguishes_absent_and_unnamed_in_both_slot_formats() {
    for unnamed in [false, true] {
        let (mut r, _) = fixture();
        if unnamed {
            tag(&mut r, "engine:tag{'automode',syncse=''}");
        }
        let saved = r.save_to_memory().unwrap();
        let standard = standard(&saved);
        let archive = decode_bow_archive(&standard, "BOWS").unwrap();
        let names =
            selenis_content::decode_bow_string_vec_section(archive.find_section(35).unwrap())
                .unwrap();
        assert_eq!(
            names,
            if unnamed {
                vec![String::new()]
            } else {
                Vec::<String>::new()
            }
        );
        for slot in [&saved, &standard] {
            let (mut target, host) = fixture();
            target.load_from_memory(slot).unwrap();
            tag(
                &mut target,
                r#"
                engine:tag{'exec',command='automode',mode=1}
                engine:tag{'voice',id='other',file='line.ogg'}
                engine:tag{'seplay',id='',file='effect.ogg'}
                engine:tag('@')
            "#,
            );
            target.tick(16).unwrap();
            target.tick(1100).unwrap();
            assert!(host.playback("se:").playing && host.playback("se:other").playing);
            assert_eq!(target.status() == Status::Waiting, unnamed);
        }
    }
}

#[test]
fn only_first_three_touch_counts_map_to_keys() {
    for fingers in 1..=6 {
        let (mut r, _) = fixture();
        tag(
            &mut r,
            r#"
            decisions = {}
            function observe(e)
                for i=138,142 do
                    if e:isDecide(i) then table.insert(decisions,i) end
                    if i>=141 then assert(not e:isPush(i) and not e:isDown(i)) end
                end
            end
            engine:setEventHandler{onEnterFrame='observe'}
        "#,
        );
        for id in 0..fingers {
            r.input(Input::Down { id, x: 20., y: 30. }).unwrap();
            r.tick(16).unwrap();
            let active = if id < 3 { 138 + id } else { 0 };
            tag(
                &mut r,
                &format!("for k=138,142 do assert(engine:isDown(k)==(k=={active})) end"),
            );
        }
        for id in (0..fingers).rev() {
            r.input(Input::Up { id, x: 20., y: 30. }).unwrap();
            r.tick(16).unwrap();
        }
        if fingers <= 3 {
            tag(
                &mut r,
                &format!("assert(#decisions==1 and decisions[1]=={})", 137 + fingers),
            );
        } else {
            tag(&mut r, "assert(#decisions==0)");
        }
    }
}

#[test]
fn touch_cancellation_does_not_clear_adjacent_real_keys() {
    let (mut r, _) = fixture();
    for code in [141, 142] {
        r.input(Input::Key { code, down: true }).unwrap();
    }
    r.tick(16).unwrap();
    for id in 0..5 {
        r.input(Input::Down { id, x: 20., y: 30. }).unwrap();
    }
    r.tick(16).unwrap();
    r.input(Input::CancelTouches).unwrap();
    r.tick(16).unwrap();
    tag(&mut r, "assert(engine:isDown(141) and engine:isDown(142))");
    r.input(Input::Cancel).unwrap();
    r.tick(16).unwrap();
    tag(
        &mut r,
        "assert(not engine:isDown(141) and not engine:isDown(142))",
    );
}

#[test]
fn direct_skippable_se_observes_live_skip_switches() {
    let (mut r, host) = fixture();
    tag(
        &mut r,
        r#"
        engine:tag{'skip',allow=1,unread=0}
        engine:tag{'exec',command='skip',mode=1}
        engine:tag{'seplay',id='yes',file='a.ogg',skippable='-1suffix'}
        engine:tag{'seplay',id='no',file='b.ogg',skippable='00'}
    "#,
    );
    assert_eq!(r.variable("s.status.commandskip").as_deref(), Some("1"));
    assert!(!host.playback("se:yes").playing);
    assert!(host.playback("se:no").playing);
    tag(
        &mut r,
        r#"
        engine:tag{'skip',allow=0}
        engine:tag{'exec',command='skip',mode=1}
        engine:tag{'seplay',id='yes',file='a.ogg',skippable=1}
    "#,
    );
    assert!(host.playback("se:yes").playing);
}
