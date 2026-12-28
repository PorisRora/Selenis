// SPDX-License-Identifier: GPL-3.0-or-later
//! The same stop issued in onLoad must reach the same mixer as ordinary Lua.
//! Both archives are synthetic. The standard case strips private sections.
use selenis_android::{
    content::{decode_bow_archive, encode_bow_archive, PackagedGame, Resources, SaveStore},
    host::HostOptions,
    session::Session,
};
use std::sync::Arc;

const FILE: &str = "slot.dat";
const LOOP: &str = r#"engine:tag{"seplay",id="rain",file="tone.wav",loop=1,pan=-1000}"#;
const MUSIC: &str = r#"engine:tag{"splay",file="tone.wav",loop=1,pan=-1000}"#;
const LOAD: &[u8] = b"engine:tag{'load',file='slot.dat'}";

fn pcm() -> Vec<u8> {
    let n = 48_000u32;
    let mut bytes = b"RIFF".to_vec();
    bytes.extend((36 + 2 * n).to_le_bytes());
    bytes.extend(b"WAVEfmt \x10\0\0\0\x01\0\x01\0");
    bytes.extend(n.to_le_bytes());
    bytes.extend((n * 2).to_le_bytes());
    bytes.extend(b"\x02\0\x10\0data");
    bytes.extend((2 * n).to_le_bytes());
    for _ in 0..n {
        bytes.extend(10000i16.to_le_bytes());
    }
    bytes
}

fn setup(track: &str, operation: &str, standard: bool) -> Session {
    let store = Arc::new(SaveStore::memory());
    let files = Resources::from_memory([
        (
            "system.ini",
            b"[ANDROID]\nBOOT=boot.lua\nWIDTH=320\nHEIGHT=180\nCHARSET=2\n".to_vec(),
        ),
        ("boot.lua", b"ready = true".to_vec()),
        ("tone.wav", pcm()),
    ])
    .unwrap();
    let game = PackagedGame::from_resources(Arc::new(files), "ANDROID").unwrap();
    let mut s =
        Session::start(game, Some(store.clone()), HostOptions::default(), "android").unwrap();
    s.host.media.set_output_active(true);
    let src = format!(
        "function loaded(e)\n{operation}\nend\nengine:setEventHandler{{onLoad='loaded'}}\n{track}"
    );
    s.runtime.run_lua("setup", src.as_bytes()).unwrap();
    let mut saved = s.runtime.save_to_memory().unwrap();
    if standard {
        let mut archive = decode_bow_archive(&saved, "BOWS").unwrap();
        archive.sections.retain(|item| item.tag <= 84);
        saved = encode_bow_archive(&archive).unwrap();
    }
    store.write(FILE, &saved).unwrap();
    s
}

// The first sample in each 10 ms block is enough to distinguish a ramp
// from both an instant stop and a full-volume restart. No Android device.
fn sample(s: &mut Session) -> Vec<i16> {
    let mut left = Vec::new();
    for _ in 0..16 {
        let mut out = [0i16; 960];
        s.host.media.mix(&mut out);
        left.push(out[0]);
        s.step(10).unwrap();
    }
    left
}

fn compared(track: &str, channel: &str, stop: &str, standard: bool) {
    let mut normal = setup(track, stop, standard);
    normal.runtime.run_lua("normal", b"loaded(engine)").unwrap();
    let expected = sample(&mut normal);
    assert!(expected[0] > expected[4] && expected[4] > 0);
    assert!(expected[10..].iter().all(|v| *v == 0));
    assert!(!normal.host.media.playback(channel).playing);

    let mut resumed = setup(track, stop, standard);
    resumed.runtime.run_lua("restore", LOAD).unwrap();
    let actual = sample(&mut resumed);
    assert_eq!(actual, expected, "standard={standard}, channel={channel}");
    assert!(!resumed.host.media.playback(channel).playing);
}

#[test]
fn standard_slot_se_stops_with_a_ramp() {
    compared(
        LOOP,
        "se:rain",
        "e:tag{'sefadeout',id='rain',time=80}",
        true,
    );
}

#[test]
fn supplemented_slot_se_stops_with_a_ramp() {
    compared(LOOP, "se:rain", "e:tag{'sestop',id='rain',time=80}", false);
}

#[test]
fn standard_slot_bgm_stops_with_a_ramp() {
    compared(MUSIC, "bgm", "e:tag{'sfadeout',time=80}", true);
}

#[test]
fn supplemented_slot_bgm_stops_with_a_ramp() {
    compared(MUSIC, "bgm", "e:tag{'sstop',time=80}", false);
}

#[test]
fn a_wait_for_a_fading_effect_can_finish() {
    for standard in [false, true] {
        let mut s = setup(
            LOOP,
            "e:tag{'sefadeout',id='rain',time=80}\ne:tag{'wait',se='rain'}",
            standard,
        );
        s.runtime.run_lua("restore", LOAD).unwrap();
        assert_eq!(s.runtime.execution_state().wait, "audio");
        let _ = sample(&mut s);
        assert_eq!(s.runtime.execution_state().wait, "none");
        assert!(!s.host.media.playback("se:rain").playing);
    }
}

#[test]
fn zero_stop_replacement_and_rollback_are_independent() {
    for standard in [false, true] {
        let mut stop = setup(LOOP, "e:tag{'sestop',id='rain'}", standard);
        stop.runtime.run_lua("restore", LOAD).unwrap();
        assert!(!stop.host.media.playback("se:rain").playing);
        let mut replace = setup(
            LOOP,
            r#"
            e:tag{"sestop",id="rain",time=80}
            e:tag{"seplay",id="rain",file="tone.wav",loop=1,pan=1000}
            "#,
            standard,
        );
        replace.runtime.run_lua("restore", LOAD).unwrap();
        assert!(sample(&mut replace).iter().all(|v| *v == 0));
        assert!(replace.host.media.playback("se:rain").playing);

        let mut rejected = setup(
            LOOP,
            "e:tag{'sestop',id='rain',time=80}\nerror('test rejection')",
            standard,
        );
        assert!(rejected.runtime.run_lua("reject", LOAD).is_err());
        assert!(sample(&mut rejected).iter().all(|v| *v == 10_000));
        assert!(rejected.host.media.playback("se:rain").playing);
    }
}

#[test]
fn observing_the_new_mix_does_not_disarm_a_pending_stop() {
    let op = r#"
        e:tag{"var",name="before",system="get_sound_info",id="rain"}
        e:tag{"sestop",id="rain",time=20}
        e:tag{"sefadeout",id="rain",time=80}
        e:tag{"sepan",id="rain",pan=-1000}
        e:tag{"var",name="after",system="get_sound_info",id="rain"}
        assert(tonumber(e:var("before.playing")) == 1)
        assert(tonumber(e:var("after.playing")) == 1)
    "#;
    compared(LOOP, "se:rain", op, true);
    compared(LOOP, "se:rain", op, false);
}

#[test]
fn invalid_publication_cannot_stop_the_live_mixer() {
    use selenis_android::runtime::{Media, MediaKind};

    let mut s = setup(LOOP, "", false);
    let play = Media::Play {
        id: "se:rain".into(),
        file: "tone.wav".into(),
        kind: MediaKind::Sound,
        looping: true,
        volume: 1.,
        pan: 1.,
        fade_ms: 0,
        crossfade: false,
        start_ms: 0,
    };
    let stop = Media::Stop {
        id: "se:rain".into(),
        fade_ms: 80,
    };
    let other = Media::Stop {
        id: "se:other".into(),
        fade_ms: 80,
    };
    let missing = Media::Play {
        id: "se:late".into(),
        file: "missing.wav".into(),
        kind: MediaKind::Sound,
        looping: false,
        volume: 1.,
        pan: 0.,
        fade_ms: 0,
        crossfade: false,
        start_ms: 0,
    };
    let gain = Media::Volume {
        id: "se:rain".into(),
        volume: 0.5,
        fade_ms: 35,
    };
    let pan = Media::Pan {
        id: "se:rain".into(),
        pan: 0.5,
        fade_ms: 50,
    };
    for commands in [
        vec![gain.clone()],
        vec![play.clone(), gain.clone(), gain.clone()],
        vec![play.clone(), stop.clone(), pan.clone()],
        vec![play.clone(), pan.clone(), gain],
        vec![play.clone(), pan.clone(), pan],
        vec![
            play.clone(),
            Media::Volume {
                id: "se:rain".into(),
                volume: f32::NAN,
                fade_ms: 5,
            },
        ],
        vec![
            play.clone(),
            Media::Pan {
                id: "se:rain".into(),
                pan: f32::INFINITY,
                fade_ms: 5,
            },
        ],
        vec![
            play.clone(),
            Media::Pan {
                id: "se:other".into(),
                pan: 1.,
                fade_ms: 5,
            },
        ],
        vec![
            play.clone(),
            Media::Volume {
                id: "se:rain".into(),
                volume: 0.,
                fade_ms: 0,
            },
        ],
        vec![stop.clone()],
        vec![play.clone(), other],
        vec![play.clone(), stop.clone(), stop.clone()],
        vec![play.clone(), stop.clone(), play.clone()],
        vec![play, stop, missing],
    ] {
        let bank = s.host.media.restore_bank();
        assert!(bank.publish(&commands).is_err());
    }
    assert!(sample(&mut s).iter().all(|v| *v == 10_000));
    assert!(s.host.media.playback("se:rain").playing);
}

// A callback starts in a frozen candidate mixer. Its first 160 ms should
// match normal dispatch exactly on both channels, including ramp boundaries.
fn stereo_trace(s: &mut Session) -> Vec<i16> {
    let mut result = Vec::with_capacity(16 * 960);
    for _ in 0..16 {
        let mut samples = [0_i16; 960];
        s.host.media.mix(&mut samples);
        result.extend(samples);
        s.step(10).unwrap();
    }
    result
}

fn compare_restore(track: &str, action: &str, standard: bool) {
    let mut live = setup(track, action, standard);
    let mut restored = setup(track, action, standard);
    live.runtime.run_lua("normal", b"loaded(engine)").unwrap();
    restored.runtime.run_lua("restore", LOAD).unwrap();
    let expected = stereo_trace(&mut live);
    let actual = stereo_trace(&mut restored);
    if let Some(i) = expected.iter().zip(&actual).position(|(a, b)| a != b) {
        panic!(
            "{standard} {action}: frame {}, side {} expected {}, got {}",
            i / 2,
            i % 2,
            expected[i],
            actual[i]
        );
    }
}

#[test]
fn callback_fade_in_gain_pan_and_stop_match_normal_audio() {
    for standard in [true, false] {
        for (track, action) in [
            ("", "e:tag{'sefadein',file='tone.wav',id='rain',loop=1,time=80}"),
            ("", "e:tag{'sfadein',file='tone.wav',loop=1,time=80}"),
            ("", "e:tag{'sxfade',file='tone.wav',loop=1,time=80}"),
            (LOOP,"e:tag{'sefade',id='rain',gain=250,time=80}"),
            (MUSIC,"e:tag{'span',pan=400,time=79} e:tag{'sfade',gain=600,time=99}"),
            (LOOP,"e:tag{'sepan',id='rain',time=52,pan=0} e:tag{'sepan',id='rain',time=80,pan=880}"),
            (LOOP,"e:tag{'sefade',id='rain',gain=260} e:tag{'sefade',id='rain',gain=920,time=55}"),
            (LOOP,"e:tag{'sefade',id='rain',gain=300,time=50} e:tag{'sefade',id='rain',gain=620}"),
            (LOOP,"e:tag{'sefade',id='rain',gain=300,time=98} e:tag{'seplay',id='rain',file='tone.wav',loop=1}"),
            ("","e:tag{'sefadein',file='tone.wav',id='rain',time=80,loop=1} e:tag{'sestop',id='rain',time=90}"),
            (LOOP,r#"
                e:tag{'var',system='get_sound_info',name='a',id='rain'}
                e:tag{'sefade',id='rain',time=35,gain=410}
                e:tag{'sepan',id='rain',time=60,pan=976}
                e:tag{'var',system='get_sound_info',name='b',id='rain'}
                assert(tonumber(e:var('b.pan'))==976 and tonumber(e:var('b.gain'))==410)
                e:tag{'sestop',id='rain',time=110}
            "#),
        ] {
            compare_restore(track, action, standard);
        }
    }
}

#[test]
fn an_archived_opening_fade_is_not_a_new_callback_command() {
    for standard in [true, false] {
        for tag in ["sfadein", "sefadein"] {
            let id = if tag == "sfadein" { "" } else { "id='rain'," };
            let track =
                format!("engine:tag{{'{tag}',{id}file='tone.wav',pan=-1000,time=80,loop=1}}");
            let mut s = setup(&track, "", standard);
            assert_eq!(sample(&mut s)[0], 0);
            s.runtime.run_lua("read", LOAD).unwrap();
            assert!(sample(&mut s).iter().all(|&v| v == 10_000));
        }
    }
}

#[test]
fn rejected_callback_cannot_arm_live_envelopes() {
    for standard in [true, false] {
        let mut s = setup(
            LOOP,
            r#"
           e:tag{'sepan',id='rain',pan=1000,time=20}
           e:tag{'sefade',id='rain',time=30,gain=0}
           e:tag{'var',system='get_sound_info',name='b',id='rain'}
           error('reject candidate')
        "#,
            standard,
        );
        assert!(s.runtime.run_lua("rollback", LOAD).is_err());
        let samples = stereo_trace(&mut s);
        let (frames, tail) = samples.as_chunks::<2>();
        assert!(tail.is_empty() && !frames.is_empty());
        assert!(frames.iter().all(|pair| *pair == [10_000, 0]));
    }
}
