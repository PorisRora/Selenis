// SPDX-License-Identifier: GPL-3.0-or-later
//! The fake decoder retains its terminal frame until Stop. All playback
//! requests, script commands and slot bytes go through the public runtime.
use selenis_content::{
    decode_bow_archive, decode_bow_map_string_block_vec_section, encode_bow_archive, Resources,
    SaveStore,
};
use selenis_runtime::{Host, Media, MediaKind, Options, Playback, Result, Runtime, Source, Status};
use std::sync::{Arc, Mutex};

#[derive(Default)]
struct VideoHost {
    calls: Mutex<Vec<Media>>,
    live: Mutex<Option<Playback>>,
}
impl Host for VideoHost {
    fn media(&self, request: &Media) -> Result<()> {
        match request {
            Media::Play {
                id,
                file,
                kind,
                start_ms,
                looping,
                ..
            } => {
                assert_eq!(id, "video:4.7");
                assert_eq!(*kind, MediaKind::Video);
                assert!(!looping);
                if file == "invalid.ogv" {
                    return Err("decode failure".into());
                }
                *self.live.lock().unwrap() = Some(Playback {
                    playing: true,
                    position_ms: *start_ms,
                    duration_ms: 900,
                    width: 320,
                    height: 180,
                    ..Playback::default()
                });
            }
            Media::Stop { id, .. } => {
                assert_eq!(id, "video:4.7");
                *self.live.lock().unwrap() = None;
            }
            _ => return Err("unexpected media request".into()),
        }
        self.calls.lock().unwrap().push(request.clone());
        Ok(())
    }
    fn playback(&self, id: &str) -> Playback {
        assert_eq!(id, "video:4.7");
        self.live.lock().unwrap().unwrap_or_default()
    }
}
impl VideoHost {
    fn at(&self, ms: u64) {
        let mut live = self.live.lock().unwrap();
        let p = live.as_mut().unwrap();
        p.position_ms = ms;
        p.playing = ms < p.duration_ms;
    }
    fn stops(&self) -> usize {
        self.calls
            .lock()
            .unwrap()
            .iter()
            .filter(|m| matches!(m, Media::Stop { .. }))
            .count()
    }
}

fn setup() -> (Runtime, Arc<VideoHost>) {
    let sources=Resources::from_memory([("main.iet",br#"[lua]
        hits=0
        function finish(e,p)
          hits=hits+1
          e:tag{"var",name="finished",data=hits}
        end
    [/lua][video id=4.7 file=clip.ogv loop=0][flip][setonvideofinish id=4.7 handler=calllua function=finish][wait video=4.7][stop]"#.to_vec())]).unwrap();
    let host = Arc::new(VideoHost::default());
    let mut runtime = Runtime::new(
        Arc::new(sources),
        Some(Arc::new(SaveStore::memory())),
        host.clone(),
        Options::default(),
    )
    .unwrap();
    runtime.boot("main.iet").unwrap();
    runtime.tick(1).unwrap();
    (runtime, host)
}

fn check_command(bytes: &[u8], expected: &str) -> Vec<u8> {
    let mut archive = decode_bow_archive(bytes, "BOWS").unwrap();
    let stage = decode_bow_map_string_block_vec_section(archive.find_section(26).unwrap()).unwrap();
    let layer = &stage["4.7"];
    assert_eq!(layer.len(), 1);
    let command = &layer[0];
    assert_eq!(command.name, "video");
    assert_eq!(command.parameters.len(), 3);
    assert_eq!(command.parameters["id"], "4.7");
    assert_eq!(command.parameters["file"], expected);
    assert_eq!(command.parameters["loop"], "0");
    archive.sections.retain(|s| s.tag <= 84);
    encode_bow_archive(&archive).unwrap()
}

#[test]
fn playing_and_finished_slots_replay_the_source_without_a_playhead() {
    let (mut r, host) = setup();
    assert_eq!(r.status(), Status::Waiting);
    host.at(437);
    let playing = r.save_to_memory().unwrap();
    let playing_wire = check_command(&playing, "clip.ogv");
    host.at(900);
    for _ in 0..4 {
        r.tick(16).unwrap();
    }
    assert_eq!(r.variable("finished").as_deref(), Some("1"));
    assert_eq!(r.status(), Status::Stopped);
    assert_eq!(
        r.frame().layers[0].source,
        Source::Video("video:4.7".into())
    );
    assert_eq!(host.stops(), 0);
    let ended = r.save_to_memory().unwrap();
    let ended_wire = check_command(&ended, "clip.ogv");
    for bytes in [playing, playing_wire, ended, ended_wire] {
        r.load_from_memory(&bytes).unwrap();
        assert!(
            matches!(host.calls.lock().unwrap().last(),Some(Media::Play{file,start_ms:0,..}) if file=="clip.ogv")
        );
        assert!(host.playback("video:4.7").playing);
        host.at(900);
        r.tick(16).unwrap();
        r.run_lua("once", b"assert(hits==1)").unwrap();
    }
}

#[test]
fn replacement_cancels_old_listener_and_only_last_bank_detach_stops() {
    let (mut r, host) = setup();
    r.run_lua(
        "bad",
        br#"engine:tag{"video",id="4.7",file="invalid.ogv",loop=0}"#,
    )
    .unwrap();
    check_command(&r.save_to_memory().unwrap(), "clip.ogv");
    r.run_lua(
        "replace",
        br#"engine:tag{"video",id="4.7",file="second.ogv",loop=0};engine:tag("flip")"#,
    )
    .unwrap();
    host.at(900);
    r.tick(20).unwrap();
    r.tick(20).unwrap();
    r.run_lua("old discarded", b"assert(hits==0)").unwrap();
    check_command(&r.save_to_memory().unwrap(), "second.ogv");
    r.run_lua("delete NEXT", br#"engine:tag{"lydel",id="4"}"#)
        .unwrap();
    assert_eq!(host.stops(), 0);
    check_command(&r.save_to_memory().unwrap(), "second.ogv");
    r.run_lua("publish", b"engine:tag('flip')").unwrap();
    assert_eq!(host.stops(), 1);
    assert!(r.frame().layers.is_empty());
    let a = decode_bow_archive(&r.save_to_memory().unwrap(), "BOWS").unwrap();
    let stage = decode_bow_map_string_block_vec_section(a.find_section(26).unwrap()).unwrap();
    assert!(!stage.contains_key("4.7"));
    r.tick(16).unwrap();
    drop(r);
    assert_eq!(host.stops(), 1);
}

#[test]
fn video_wait_resolves_next() {
    let (mut r, h) = setup();
    assert_eq!(r.status(), Status::Waiting);
    r.run_lua("remove", b"engine:tag{'lydel',id='4'}").unwrap();
    r.tick(16).unwrap();
    assert_eq!(h.stops(), 0, "CURRENT still displays the video");
    assert_eq!(r.status(), Status::Stopped, "NEXT no longer has 4.7");
}

#[test]
fn video_listener_follows_rename() {
    let (mut r, h) = setup();
    r.run_lua(
        "rename",
        b"engine:tag{'lyrename',id='4.7',to='4.9'};engine:tag{'delonvideofinish',id='4.9'}",
    )
    .unwrap();
    h.at(900);
    for _ in 0..4 {
        r.tick(16).unwrap();
    }
    assert!(
        r.variable("finished").is_none(),
        "listener survived delonvideofinish on the new id"
    );
}
