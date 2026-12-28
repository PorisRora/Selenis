// SPDX-License-Identifier: GPL-3.0-or-later
use selenis_android::{
    content::{PackagedGame, Resources, SaveStore},
    host::HostOptions,
    session::Session,
};
use std::sync::Arc;

fn pcm(frames: usize) -> Vec<u8> {
    let mut bytes = b"RIFF".to_vec();
    bytes.extend((36 + frames as u32 * 2).to_le_bytes());
    bytes.extend(b"WAVEfmt \x10\0\0\0\x01\0\x01\0");
    bytes.extend(48000u32.to_le_bytes());
    bytes.extend(96000u32.to_le_bytes());
    bytes.extend(b"\x02\0\x10\0data");
    bytes.extend((frames as u32 * 2).to_le_bytes());
    for _ in 0..frames {
        bytes.extend(10000i16.to_le_bytes());
    }
    bytes
}
fn session() -> Session {
    session_with_store(Arc::new(SaveStore::memory()))
}
fn session_with_store(store: Arc<SaveStore>) -> Session {
    let mut truncated = pcm(144_000);
    truncated.truncate(44 + 24_000 * 2);
    let files = Resources::from_memory([
        (
            "system.ini",
            b"[ANDROID]\nBOOT=boot.lua\nWIDTH=320\nHEIGHT=180\nCHARSET=2\n".to_vec(),
        ),
        ("boot.lua", b"ready=true".to_vec()),
        ("tone.wav", pcm(960)),
        ("truncated.wav", truncated),
    ])
    .unwrap();
    let game = PackagedGame::from_resources(Arc::new(files), "ANDROID").unwrap();
    Session::start(game, Some(store), HostOptions::default(), "android").unwrap()
}
#[test]
fn late_decoder_error_does_not_end_session() {
    let mut s = session();
    s.runtime
        .run_lua("start", b"engine:tag{'seplay',id='a',file='truncated.wav'}")
        .unwrap();
    assert!(
        s.host.media.playback("se:a").playing,
        "fixture must have a valid preroll"
    );
    s.runtime
        .run_lua(
            "other",
            b"engine:tag{'seplay',id='b',file='tone.wav',loop=1}",
        )
        .unwrap();
    let result = s.step(200);
    assert!(s
        .host
        .drain_log()
        .unwrap()
        .iter()
        .any(|(_, s)| s.contains("unreadable media stream")));
    assert!(s.host.media.playback("se:b").playing);
    assert!(
        result.is_ok(),
        "late decode error terminated the frame: {:?}",
        result.err()
    );
    assert!(!s.host.media.playback("se:a").playing);
    s.runtime
        .run_lua("next", b"engine:tag{'seplay',id='a',file='tone.wav'}")
        .unwrap();
    assert!(s.host.media.playback("se:a").playing);
}
#[test]
fn failed_named_effect_replacement_stops_old_loop() {
    let mut s = session();
    s.runtime
        .run_lua(
            "old",
            b"engine:tag{'seplay',id='rain',file='tone.wav',loop=1}",
        )
        .unwrap();
    assert!(s.host.media.playback("se:rain").playing);
    s.runtime
        .run_lua(
            "missing",
            b"engine:tag{'seplay',id='rain',file='missing.wav'}",
        )
        .unwrap();
    assert!(
        !s.host.media.playback("se:rain").playing,
        "ordinary gameplay must stop prior SE before open"
    );
}

#[test]
fn music_open_failure_retires_live_voices_without_replacing_the_last_loop_command() {
    use selenis_android::content::{
        decode_bow_archive, decode_bow_block_section, decode_bow_u8_section,
    };
    let mut s = session();
    s.runtime
        .run_lua("track", b"engine:tag{'splay',file='tone.wav'}")
        .unwrap();
    assert!(s.host.media.playback("bgm").playing);
    s.runtime
        .run_lua(
            "transition",
            b"engine:tag{'sxfade',file='missing.wav',time=50}",
        )
        .unwrap();
    assert!(!s.host.media.playback("bgm").playing);
    let mut out = [0; 960];
    s.host.media.mix(&mut out);
    assert!(out.iter().any(|v| *v != 0));
    s.runtime
        .run_lua("missing", b"engine:tag{'splay',file='missing.wav'}")
        .unwrap();
    s.host.media.mix(&mut out);
    assert_eq!(out, [0; 960]);
    let saved = s.runtime.save_to_memory().unwrap();
    let archive = decode_bow_archive(&saved, "BOWS").unwrap();
    assert_eq!(
        decode_bow_u8_section(archive.find_section(28).unwrap()).unwrap(),
        1
    );
    assert_eq!(
        decode_bow_block_section(archive.find_section(29).unwrap())
            .unwrap()
            .name,
        "splay"
    );
    s.runtime.run_lua("forget", b"engine:tag{'sstop'}").unwrap();
    let cleared = decode_bow_archive(&s.runtime.save_to_memory().unwrap(), "BOWS").unwrap();
    assert_eq!(
        decode_bow_u8_section(cleared.find_section(28).unwrap()).unwrap(),
        0
    );
    s.runtime
        .run_lua("once", b"engine:tag{'splay',file='tone.wav',loop=0}")
        .unwrap();
    let once = decode_bow_archive(&s.runtime.save_to_memory().unwrap(), "BOWS").unwrap();
    assert_eq!(
        decode_bow_u8_section(once.find_section(28).unwrap()).unwrap(),
        0
    );
}

#[test]
fn named_load_only_plays_saved_loops_and_the_new_script_cue() {
    use selenis_android::content::{decode_bow_archive, encode_bow_archive};

    let store = Arc::new(SaveStore::memory());
    let mut s = session_with_store(store.clone());
    s.host.media.set_output_active(true);
    s.runtime
        .run_lua(
            "setup",
            br#"
            finished = {}
            function heard(e,p) table.insert(finished, p.id) end
            function loaded(e)
                for _,id in ipairs{"button", "voice"} do
                    e:tag{"var",name="info",system="get_sound_info",id=id}
                    assert(tonumber(e:var("info.playing")) == 0, id)
                end
                e:tag{"seplay",id="new",file="tone.wav",pan=-1000}
                e:tag{"setonsoundfinish",id="new",handler="calllua",["function"]="heard"}
            end
            engine:setEventHandler{onLoad="loaded"}
            engine:tag{"splay",file="tone.wav",loop=1,gain=0}
            engine:tag{"seplay",id="rain",file="tone.wav",loop=1,gain=0}
            engine:tag{"seplay",id="button",file="tone.wav"}
            engine:tag{"setonsoundfinish",id="button",handler="calllua",["function"]="heard"}
            engine:tag{"voice",id="voice",file="tone.wav"}
            "#,
        )
        .unwrap();
    s.host.media.mix(&mut [0; 480]);
    assert_eq!(s.host.media.playback("se:button").position_ms, 5);
    assert_eq!(s.host.media.playback("se:voice").position_ms, 5);

    // A memory snapshot also represents older SR01 files that stored in-flight cues.
    let saved = s.runtime.save_to_memory().unwrap();
    let mut standard = decode_bow_archive(&saved, "BOWS").unwrap();
    standard.sections.retain(|section| section.tag <= 84);
    let standard = encode_bow_archive(&standard).unwrap();
    for (slot, position) in [(&standard, 0), (&saved, 5)] {
        store.write("slot.dat", slot).unwrap();
        s.runtime
            .run_lua("load", b"finished={} engine:tag{'load',file='slot.dat'}")
            .unwrap();
        for id in ["bgm", "se:rain"] {
            let track = s.host.media.playback(id);
            assert!(track.playing);
            assert_eq!(track.position_ms, position);
        }
        assert!(!s.host.media.playback("se:voice").playing);
        assert!(!s.host.media.playback("se:button").playing);
        let mut out = [0; 1920];
        s.host.media.mix(&mut out);
        assert!(out
            .as_chunks::<2>()
            .0
            .iter()
            .all(|frame| *frame == [10_000, 0]));
        s.step(1).unwrap();
        s.runtime
            .run_lua("finished", b"assert(#finished==1 and finished[1]=='new')")
            .unwrap();
    }
}

#[test]
fn memory_restore_keeps_the_waited_for_cue_and_its_listener() {
    let mut s = session();
    s.host.media.set_output_active(true);
    s.runtime
        .run_lua(
            "setup",
            br#"
            calls=0
            function heard() calls=calls+1 end
            engine:tag{"seplay",id="line",file="tone.wav"}
            engine:tag{"seplay",id="other",file="tone.wav"}
            engine:tag{"setonsoundfinish",id="line",handler="calllua",["function"]="heard"}
            engine:tag{"wait",se="line"}
            "#,
        )
        .unwrap();
    s.host.media.mix(&mut [0; 480]);
    let bytes = s.runtime.save_to_memory().unwrap();
    s.host.media.mix(&mut [0; 480]);
    s.runtime.load_from_memory(&bytes).unwrap();
    assert_eq!(s.host.media.playback("se:other").position_ms, 5);
    assert_eq!(s.host.media.playback("se:line").position_ms, 5);
    s.step(1).unwrap();
    assert_eq!(s.runtime.execution_state().wait, "audio");
    s.host.media.mix(&mut [0; 1440]);
    s.step(1).unwrap();
    assert_eq!(s.runtime.execution_state().wait, "none");
    s.runtime.run_lua("finished", b"assert(calls==1)").unwrap();
}

#[test]
fn rejected_named_load_keeps_the_live_cue_and_its_listener() {
    let mut s = session();
    s.host.media.set_output_active(true);
    s.runtime
        .run_lua(
            "setup",
            br#"
            calls=0
            function heard() calls=calls+1 end
            function reject(e)
                e:tag{"seplay",id="candidate",file="tone.wav"}
                e:tag{"var",name="info",system="get_sound_info",id="candidate"}
                assert(tonumber(e:var("info.playing")) == 1)
                error("reject staged cue")
            end
            engine:setEventHandler{onLoad="reject"}
            engine:tag{"save",file="slot.dat"}
            engine:tag{"seplay",id="live",file="tone.wav",pan=1000}
            engine:tag{"setonsoundfinish",id="live",handler="calllua",["function"]="heard"}
            "#,
        )
        .unwrap();
    s.host.media.mix(&mut [0; 480]);
    let err = s
        .runtime
        .run_lua("load", b"engine:tag{'load',file='slot.dat'}")
        .unwrap_err();
    assert!(err.contains("reject staged cue"), "{err}");
    assert!(!s.host.media.playback("se:candidate").playing);
    assert_eq!(s.host.media.playback("se:live").position_ms, 5);
    let mut out = [1; 1920];
    s.host.media.mix(&mut out);
    assert!(out[..1440]
        .as_chunks::<2>()
        .0
        .iter()
        .all(|frame| *frame == [0, 10_000]));
    assert_eq!(out[1440..], [0; 480]);
    s.step(1).unwrap();
    s.runtime.run_lua("finished", b"assert(calls==1)").unwrap();
}

#[test]
fn named_load_keeps_only_the_effect_blocking_the_saved_wait() {
    for (mode, reason) in [
        ("engine:tag{'wait',se='line'}", "audio"),
        (
            "engine:tag{'automode',syncse='line'} \
             engine:tag{'exec',command='automode',mode=1} engine:tag('@')",
            "auto",
        ),
    ] {
        let mut s = session();
        s.host.media.set_output_active(true);
        s.runtime
            .run_lua(
                "setup",
                br#"
                engine:tag{"seplay",id="line",file="tone.wav"}
                engine:tag{"seplay",id="button",file="tone.wav"}
                "#,
            )
            .unwrap();
        s.runtime.run_lua("wait", mode.as_bytes()).unwrap();
        s.step(1).unwrap();
        s.host.media.mix(&mut [0; 480]);
        s.runtime
            .run_lua(
                "roundtrip",
                b"engine:tag{'save',file='slot.dat'} engine:tag{'load',file='slot.dat'}",
            )
            .unwrap();
        assert!(!s.host.media.playback("se:button").playing);
        assert_eq!(s.host.media.playback("se:line").position_ms, 5);
        s.step(1000).unwrap();
        s.step(1).unwrap();
        assert_eq!(s.runtime.execution_state().wait, reason);
        s.host.media.mix(&mut [0; 1440]);
        s.step(1).unwrap();
        assert_eq!(s.runtime.execution_state().wait, "none");
    }
}

#[test]
fn simultaneous_short_effects_keep_independent_positions_gain_and_pan() {
    let mut s = session();
    s.host.media.set_output_active(true);
    s.runtime
        .run_lua(
            "first",
            b"engine:tag{'seplay',id='a',file='tone.wav',pan=-1000}",
        )
        .unwrap();
    let mut block = [0; 960];
    s.host.media.mix(&mut block);
    assert!(block
        .as_chunks::<2>()
        .0
        .iter()
        .all(|frame| *frame == [10_000, 0]));
    s.runtime
        .run_lua(
            "second",
            b"engine:tag{'seplay',id='b',file='tone',pan=1000,gain=500}",
        )
        .unwrap();
    s.host.media.mix(&mut block);
    assert!(block
        .as_chunks::<2>()
        .0
        .iter()
        .all(|frame| *frame == [10_000, 5000]));
    assert!(!s.host.media.playback("se:a").playing);
    assert_eq!(s.host.media.playback("se:b").position_ms, 10);
    s.host.media.mix(&mut block);
    assert!(block
        .as_chunks::<2>()
        .0
        .iter()
        .all(|frame| *frame == [0, 5000]));
    assert!(!s.host.media.playback("se:b").playing);
}
