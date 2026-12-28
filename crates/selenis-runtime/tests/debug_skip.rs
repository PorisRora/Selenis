// SPDX-License-Identifier: GPL-3.0-or-later
//! Script-index jumps use the live VM. No fixture or SDK files are needed.
use selenis_content::{Resources, SaveStore};
use selenis_runtime::*;
use std::sync::{Arc, Mutex};

#[derive(Default)]
struct Probe {
    media: Mutex<Vec<String>>,
    diagnostics: Mutex<Vec<String>>,
}

impl Host for Probe {
    fn media(&self, request: &Media) -> Result<()> {
        let item = match request {
            Media::Play {
                id,
                file,
                looping,
                start_ms,
                ..
            } => {
                if file == "reject.wav" {
                    return Err("test mixer rejected playback".into());
                }
                format!("{id}:{file}:{looping}:{start_ms}")
            }
            Media::Stop { id, .. } => format!("stop:{id}"),
            _ => return Err("unexpected mix change".into()),
        };
        self.media.lock().unwrap().push(item);
        Ok(())
    }
    fn log(&self, _: i32, diagnostic: &str) {
        self.diagnostics.lock().unwrap().push(diagnostic.into());
    }
}

fn setup(script: &str) -> (Runtime, Arc<Probe>) {
    let host = Arc::new(Probe::default());
    let game = Resources::from_memory([("main.iet", script.as_bytes().to_vec())]).unwrap();
    let mut r = Runtime::new(
        Arc::new(game),
        Some(Arc::new(SaveStore::memory())),
        host.clone(),
        Options::default(),
    )
    .unwrap();
    r.boot("main").unwrap();
    r.run_lua(
        "callbacks",
        br#"
        calls=0
        disk=0
        function disk_event() disk=disk+1 end
        function done(e,...)
            cleared = e==engine and select('#',...)==0 and selenis.info().debug_skip_target==0
            calls=calls+1
            return false, 7
        end
        engine:setEventHandler{onDebugSkipOut='done',onSave='disk_event',onLoad='disk_event'}
    "#,
    )
    .unwrap();
    (r, host)
}

#[test]
fn target_stops_execution_at_wait_not_ordinary_command_or_eof() {
    let (mut r, host) =
        setup("[wait time=999][var name=x data=7][wait time=999][var name=after data=3]");
    r.run_lua(
        "goal",
        br#"
        assert(select('#', engine:debugSkip{index=2.9, line=1})==0)
        engine:debugSkip{line=999,label='missing'}
        engine:debugSkip(false)
        assert(selenis.info().debug_skip_target==2)
    "#,
    )
    .unwrap();
    assert_eq!(host.diagnostics.lock().unwrap().len(), 2);
    r.tick(1).unwrap();
    assert_eq!(r.position().1, 3);
    assert_eq!(r.status(), Status::Running);
    assert_eq!(r.variable("x").as_deref(), Some("7"));
    assert!(r.variable("after").is_none());
    r.run_lua(
        "again",
        br#"
        assert(cleared and calls==1 and disk==0)
        engine:debugSkip{index=99999}
    "#,
    )
    .unwrap();
    r.tick(1).unwrap();
    assert_eq!(r.status(), Status::Finished);
    r.run_lua(
        "check",
        br#"
        assert(calls==1 and selenis.info().debug_skip_target==99999)
        engine:debugSkip{index=0}
        assert(selenis.info().debug_skip_target==0)
    "#,
    )
    .unwrap();
}

#[test]
fn click_wait_before_stop_keeps_one_input_boundary() {
    let (mut r, host) = setup(
        "[wait time=55 input=1][dialog message=skip][wait time=400][stop][var name=after data=1]",
    );
    r.run_lua("goal", b"engine:debugSkip{index=99999}").unwrap();
    r.tick(10).unwrap();
    assert_eq!(r.status(), Status::Waiting);
    assert_eq!(r.execution_state().deadline_ms, Some(65));
    r.run_lua("first", b"assert(calls==0)").unwrap();
    r.tick(1).unwrap();
    assert_eq!(r.position().1, 4);
    assert_eq!(r.status(), Status::Stopped);
    assert!(r.variable("after").is_none());
    r.run_lua("check", b"assert(cleared and calls==1 and disk==0)")
        .unwrap();
    assert!(host.diagnostics.lock().unwrap().is_empty());
}

#[test]
fn restores_only_surviving_visuals_and_loop_at_goal_without_early_flip() {
    let (mut r, host) = setup(concat!(
        "[lyc id=2 file=discarded.png][lydel id=2]",
        "[lyc id=1 width=32 height=16 color=FFFF0000][lyprop id=1 top=8]",
        "[calllua function=probe]",
        "[seplay id=fx file=click.wav loop=0][seplay id=amb file=wind.wav loop=1]",
        "[wait time=100][flip][stop]"
    ));
    r.run_lua(
        "jump",
        br#"
        engine:tag{"lyc",id="9",width=64,height=32,color="ff000000"}
        engine:tag("flip")
        engine:tag{"lydel",id="9"}
        function width(e)
            e:tag{"var",name="t.info",system="get_layer_info",style="map",id="1"}
            return tonumber(e:var("t.info.width"))
        end
        function probe(e) before=width(e) end
        function fixup(e)
            rebuilt=width(e)
            e:tag{"lyprop",id="1",left=32-rebuilt/2}
        end
        engine:setEventHandler{onDebugSkipOut="fixup"}
        engine:debugSkip{index=8}
    "#,
    )
    .unwrap();
    r.tick(8).unwrap();
    r.run_lua("check",b"assert(before==0 and rebuilt==32 and disk==0,tostring(before)..' -> '..tostring(rebuilt))").unwrap();
    assert_eq!(r.frame().layers.len(), 1);
    assert_eq!(r.frame().layers[0].source, Source::Solid(0));
    assert_eq!(*host.media.lock().unwrap(), ["se:amb:wind.wav:true:0"]);
    r.tick(1).unwrap();
    let frame = r.frame();
    assert_eq!(frame.layers.len(), 1);
    assert_eq!(frame.layers[0].source, Source::Solid(0xff0000));
    assert_eq!(frame.layers[0].transform.tx, 16.);
    assert_eq!(frame.layers[0].transform.ty, 8.);
    assert!(host.diagnostics.lock().unwrap().is_empty());
}

#[test]
fn callback_can_arm_another_jump_and_a_failing_slot_is_removed() {
    let (mut r, host) = setup("[wait time=99][wait time=99][wait time=99][stop]");
    r.run_lua(
        "queue",
        br#"
        function finish(e)
            calls=calls+1
            assert(selenis.info().debug_skip_target==0)
            e:debugSkip{index=3}
            if calls==2 then error("sentinel") end
        end
        engine:setEventHandler{onDebugSkipOut="finish"}
        engine:debugSkip{index=1}
    "#,
    )
    .unwrap();
    for index in [1, 3, 4] {
        r.tick(1).unwrap();
        assert_eq!(r.position().1, index);
    }
    r.run_lua(
        "check",
        b"assert(calls==2 and disk==0 and selenis.info().debug_skip_target==0)",
    )
    .unwrap();
    let log = host.diagnostics.lock().unwrap();
    assert_eq!(log.len(), 1);
    assert!(log[0].contains("sentinel"));
}

#[test]
fn failed_media_publication_compensates_and_never_notifies_success() {
    let (mut r, host) =
        setup("[seplay id=a file=ok.wav loop=1][seplay id=b file=reject.wav loop=1][stop]");
    r.run_lua("jump", b"engine:debugSkip{index=99999}").unwrap();
    let failure = r.tick(10).unwrap_err();
    assert!(
        failure.contains("test mixer rejected playback"),
        "{failure}"
    );
    assert_eq!(
        *host.media.lock().unwrap(),
        ["se:a:ok.wav:true:0", "stop:se:a"]
    );
    r.run_lua(
        "check",
        b"assert(calls==0 and disk==0 and selenis.info().debug_skip_target==0)",
    )
    .unwrap();
}

#[test]
fn seek_keeps_published_layers_and_text_until_the_real_flip() {
    let (mut r, host) = setup(concat!(
        "[lydel id=9][lyc id=2 width=16 height=8 color=FFFF0000][flip]",
        "[chgmsg id=caption][print data=A][@][print data=B][@][rp][stop]"
    ));
    r.run_lua(
        "outgoing",
        br#"
        engine:tag{"lyc",id="9",width=64,height=32,color="ff000000"}
        engine:tag("flip")
        engine:debugSkip{index=99999}
    "#,
    )
    .unwrap();
    let held = r.frame();
    assert_eq!(held.layers.len(), 1);
    assert_eq!(held.layers[0].id.as_ref(), "9");
    for n in 1..=2 {
        r.tick(16).unwrap();
        let current = r.frame();
        assert_eq!(current.time_ms, held.time_ms + n * 16);
        assert_eq!(current.number, held.number + n);
        assert_eq!(current.revision, held.revision);
        assert!(Arc::ptr_eq(&current.layers, &held.layers));
        assert_eq!(r.status(), Status::Waiting);
    }
    r.tick(16).unwrap();
    assert_eq!(r.status(), Status::Stopped);
    assert_eq!(r.frame().layers[0].id.as_ref(), "9");
    r.run_lua(
        "publish",
        b"assert(cleared and calls==1 and disk==0) engine:tag('flip')",
    )
    .unwrap();
    let frame = r.frame();
    assert_eq!(frame.layers.len(), 1);
    assert_eq!(frame.layers[0].source, Source::Solid(0xff0000));
    assert!(host.diagnostics.lock().unwrap().is_empty());
}

#[test]
fn explicit_cancel_releases_the_visual_hold_without_a_completion_event() {
    let (mut r, _) = setup("[chgmsg id=caption][print data=ABC][@][stop]");
    r.run_lua("arm", b"engine:debugSkip{index=99999}").unwrap();
    r.tick(16).unwrap();
    assert!(r.frame().layers.is_empty());
    r.run_lua("cancel", b"engine:debugSkip{index=0} assert(calls==0)")
        .unwrap();
    assert!(r
        .frame()
        .layers
        .iter()
        .any(|d| matches!(&d.source, Source::Text(_))));
    r.tick(16).unwrap();
    assert_eq!(r.status(), Status::Waiting);
}

#[test]
fn seek_keeps_implicit_anchor() {
    let src="[lyc id=1 width=100 height=40 color=ffff0000][lyprop id=1 xscale=200][wait time=100][flip][stop]";
    let (mut normal, _) = setup(src);
    normal.tick(8).unwrap();
    normal.tick(101).unwrap();
    let (mut skipped, _) = setup(src);
    skipped
        .run_lua("jump", b"engine:debugSkip{index=3}")
        .unwrap();
    skipped.tick(8).unwrap();
    skipped.tick(1).unwrap();
    assert_eq!(normal.status(), Status::Stopped);
    assert_eq!(skipped.status(), Status::Stopped);
    assert_eq!(normal.frame().layers[0].transform.tx, -50.);
    assert_eq!(
        normal.frame().layers[0].transform,
        skipped.frame().layers[0].transform
    );
}

#[test]
fn seek_respects_an_explicit_zero_anchor_on_only_one_axis() {
    let (mut skipped,_) = setup("[lyc id=1 width=100 height=40 color=ffff0000][lyprop id=1 xscale=200 yscale=200 anchorx=0][wait time=100][flip][stop]");
    skipped
        .run_lua("jump", b"engine:debugSkip{index=3}")
        .unwrap();
    skipped.tick(8).unwrap();
    skipped.tick(1).unwrap();
    let m = skipped.frame().layers[0].transform;
    assert_eq!((m.tx, m.ty), (0., -20.));
}
