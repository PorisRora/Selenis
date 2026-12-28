// SPDX-License-Identifier: GPL-3.0-or-later
//! Public API only. All data here is synthetic and all writes stay in RAM.
use selenis_content::{
    decode_bow_archive, decode_bow_caret_section, encode_bow_archive, encode_bow_caret_section,
    BowCaretSnapshot, EngineCharset, Resources, SaveDataPath, SaveStore,
};
use selenis_runtime::*;
use std::sync::{Arc, Mutex};

fn runtime(
    files: &[(&str, &[u8])],
    host: Arc<dyn Host>,
    options: Options,
    store: Arc<SaveStore>,
) -> Runtime {
    let resources =
        Resources::from_memory(files.iter().map(|(name, data)| (*name, data.to_vec()))).unwrap();
    Runtime::new(Arc::new(resources), Some(store), host, options).unwrap()
}
fn basic(src: &str) -> Runtime {
    let mut r = runtime(
        &[("main.iet", src.as_bytes())],
        Arc::new(()),
        Options::default(),
        Arc::new(SaveStore::memory()),
    );
    r.boot("main.iet").unwrap();
    r
}

#[test]
fn load_filter_direct_replacement_and_click_wait() {
    let mut r = basic(
        r#"[lua]
      hits=0
      engine:setTagFilter({ cmd=function(e,p)
        hits=hits+1
        e:tag{"var", name="answer",data=p.n}
        return 1
      end })
      function enter(e) e:tag{"var",name="frame",data=e:getFrameNumber()} end
      engine:setEventHandler{onEnterFrame="enter"}
    [/lua][var name=x data=41][cmd n="$x+1"][@][var name=after data=1][stop]"#,
    );
    assert_eq!(r.status(), Status::Running);
    r.tick(16).unwrap();
    assert_eq!(r.variable("answer").as_deref(), Some("42"));
    assert_eq!(r.variable("frame").as_deref(), Some("1"));
    assert_eq!(r.status(), Status::Waiting);
    assert!(r.variable("after").is_none());
    r.run_lua("probe", b"assert(hits==1 and engine:getScriptStatus()==1)")
        .unwrap();
    r.input(Input::Advance).unwrap();
    r.tick(16).unwrap();
    assert_eq!(r.status(), Status::Stopped);
    assert_eq!(r.variable("after").as_deref(), Some("1"));
}

#[test]
fn queued_commands_and_suspended_scope_restore() {
    let mut r = runtime(
        &[
            (
                "main.iet",
                b"[var name=x data=7][call file=sub][var name=endvalue data=$x][stop]",
            ),
            (
                "sub.iet",
                b"[var name=x data=8 writelocal=1][wait time=10][return]",
            ),
        ],
        Arc::new(()),
        Options::default(),
        Arc::new(SaveStore::memory()),
    );
    r.boot("main").unwrap();
    r.tick(1).unwrap();
    assert_eq!(r.variable("x").as_deref(), Some("8"));
    r.run_lua(
        "check",
        b"local t=engine:getScriptStack();assert(#t==2 and t[1].file=='main.iet')",
    )
    .unwrap();
    r.tick(10).unwrap();
    assert_eq!(r.status(), Status::Waiting);
    r.tick(1).unwrap();
    assert_eq!(r.status(), Status::Stopped);
    assert_eq!(r.variable("endvalue").as_deref(), Some("7"));
}
#[test]
fn malformed_lua_is_reported_and_missing_image_keeps_prior_bank() {
    let mut r = basic("[stop]");
    assert!(r
        .run_lua("bad", b"error('sync failure')")
        .unwrap_err()
        .contains("sync failure"));
    r.run_lua(
        "layer",
        br#"
        engine:tag{"lyc",id="10",width=7,height=4,color="ff0000"}
        engine:tag{"lyprop",id="10",left=11,top=6}
    "#,
    )
    .unwrap();
    assert!(r.frame().layers.is_empty());
    r.run_lua("show", b"engine:tag('flip')").unwrap();
    let first = r.frame();
    assert_eq!(first.layers[0].transform.tx, 11.);
    r.run_lua(
        "error",
        br#"engine:tag{"lyc",id="10",file="gone.png"}; engine:tag("flip")"#,
    )
    .unwrap();
    assert!(Arc::ptr_eq(&first.layers, &r.frame().layers));
    r.run_lua("second", br#"engine:tag{"lyprop",id="10",left=12}"#)
        .unwrap();
    assert_eq!(r.frame().layers[0].transform.tx, 11.);
    r.run_lua("second", b"engine:tag('flip')").unwrap();
    assert_eq!(r.frame().layers[0].transform.tx, 12.);
    assert_eq!(first.layers[0].transform.tx, 11.);
}

#[test]
fn plain_native_archive_and_supplement_round_trip() {
    let mut r =
        basic("[var name=x data=2][lyc id=1 width=10 height=8 color=00ff00][flip][@][stop]");
    r.tick(16).unwrap();
    let bytes = r.save_to_memory().unwrap();
    let mut a = decode_bow_archive(&bytes, "BOWS").unwrap();
    let cursor = decode_bow_caret_section(a.find_section(3).unwrap()).unwrap();
    assert_eq!(cursor.path, "main.iet");
    assert_eq!(cursor.field1, 1);
    r.run_lua(
        "alter",
        br#"engine:tag{"var",name="x",data=17}; engine:tag{"var",name="g.keep",data=5}"#,
    )
    .unwrap();
    r.load_from_memory(&bytes).unwrap();
    assert_eq!(r.variable("x").as_deref(), Some("2"));
    assert_eq!(r.variable("g.keep").as_deref(), Some("5"));
    a.sections.retain(|s| s.tag <= 84);
    let legacy = encode_bow_archive(&a).unwrap();
    r.load_from_memory(&legacy).unwrap();
    assert_eq!(r.frame().layers[0].source, Source::Solid(0x00ff00));
    let pos = r.position();
    a.set_section(
        encode_bow_caret_section(
            3,
            &BowCaretSnapshot {
                path: "missing.iet".into(),
                ..Default::default()
            },
        )
        .unwrap(),
    );
    assert!(r
        .load_from_memory(&encode_bow_archive(&a).unwrap())
        .is_err());
    assert_eq!(r.position(), pos);
    assert_eq!(r.frame().layers.len(), 1);
    assert!(r.load_from_memory(&bytes[..6]).is_err());
    assert_eq!(r.position(), pos);
}

#[test]
fn failed_disk_callback_rolls_back_aliases_and_registry() {
    let mut r = basic("[stop]");
    r.tick(1).unwrap();
    r.run_lua(
        "setup",
        br#"
      state={items={n=4}}
      saved_ref=state.items
      state.self=state
      function fail(e,p)
        state.items.n=9
        state.extra={}
        e:tag{"var",name="z",data=99}
        e:setEventHandler{onLoad="replacement"}
        error("restore rejected")
      end
      engine:setEventHandler{onLoad="fail"}
      engine:tag{"save",file="slot01.dat"}
      engine:tag{"var",name="z",data=26}
    "#,
    )
    .unwrap();
    let result = r.run_lua("load", br#"engine:tag{"load",file="slot01.dat"}"#);
    assert!(result.unwrap_err().contains("restore rejected"));
    assert_eq!(r.variable("z").as_deref(), Some("26"));
    r.run_lua("check",b"assert(state.self==state and saved_ref==state.items and saved_ref.n==4 and state.extra==nil)").unwrap();
}

#[derive(Default)]
struct Stub {
    actor_log: Mutex<Vec<(u64, String, Vec<Arg>)>>,
    dialogs: Mutex<Vec<u64>>,
}
impl Host for Stub {
    fn begin_dialog(&self, id: u64, _: &Dialog) -> Result<Option<(i32, String)>> {
        self.dialogs.lock().unwrap().push(id);
        Ok(None)
    }
    fn emote_version(&self) -> &str {
        "test"
    }
    fn create_emote(&self, e: &Emote) -> Result<()> {
        if e.files != ["base.psb", "actor.psb"] {
            return Err("file order changed".into());
        }
        Ok(())
    }
    fn emote_call(&self, id: u64, m: &str, args: &[Arg]) -> Result<Vec<Arg>> {
        self.actor_log
            .lock()
            .unwrap()
            .push((id, m.into(), args.to_vec()));
        Ok(vec![])
    }
}
#[test]
fn modal_keeps_ticket_on_bad_cp932_then_accepts_cancel() {
    let stub = Arc::new(Stub::default());
    let mut r = runtime(
        &[(
            "main.iet",
            b"[dialog title=Name message=Enter varname=ok textfield=answer][stop]",
        )],
        stub.clone(),
        Options {
            charset: EngineCharset::Cp932,
            ..Options::default()
        },
        Arc::new(SaveStore::memory()),
    );
    r.boot("main").unwrap();
    r.tick(9).unwrap();
    let ticket = stub.dialogs.lock().unwrap()[0];
    assert!(r.finish_dialog(ticket + 1, 0, "ok").is_err());
    assert!(r.finish_dialog(ticket, 0, "😀").is_err());
    r.finish_dialog(ticket, -1, "😀").unwrap();
    assert!(r.finish_dialog(ticket, 0, "ok").is_err());
    assert_eq!(r.variable("ok").as_deref(), Some("0"));
    r.tick(9).unwrap();
    assert_eq!(r.status(), Status::Stopped);
}
#[test]
fn actor_progress_uses_display_time_and_explicit_clone_identity() {
    let stub = Arc::new(Stub::default());
    let mut r = runtime(
        &[("main.iet", b"[stop]")],
        stub.clone(),
        Options::default(),
        Arc::new(SaveStore::memory()),
    );
    r.boot("main").unwrap();
    r.run_lua(
        "actor",
        br#"
        actor=engine:createEmoteLayer{id="9",files={"base.psb","actor.psb"}}
        assert(actor and engine:getEmoteLayer{id="9"}==nil)
        assert(engine:getEmoteLayer{id="9",next=true})
        clone=actor:clone()
        actor:assignState(clone)
        engine:tag("flip")
    "#,
    )
    .unwrap();
    r.tick(20).unwrap();
    r.tick(2000).unwrap();
    r.run_lua(
        "hide",
        br#"engine:tag{"lyprop",id="9",visible=0};engine:tag("flip")"#,
    )
    .unwrap();
    r.tick(20).unwrap();
    let calls = stub.actor_log.lock().unwrap();
    assert_eq!(calls[0].2, calls[1].2);
    assert_eq!(calls[2].2, vec![Arg::Number(0.)]);
    assert!(
        (match calls[3].2[0] {
            Arg::Number(v) => v,
            _ => 0.,
        } - 60.)
            .abs()
            < 0.001
    );
    assert_eq!(calls.len(), 4);
}

struct Deferred;
impl Host for Deferred {
    fn emote_version(&self) -> &str {
        "deferred"
    }
}
#[test]
fn two_d_without_model_methods_and_private_io() {
    let mut r = runtime(
        &[],
        Arc::new(Deferred),
        Options::default(),
        Arc::new(SaveStore::memory()),
    );
    r.run_lua("services",br#"
      assert(engine.createEmoteLayer==nil and engine.getEmoteLayer==nil and engine.getEmoteVersion==nil)
      local t={s=string.char(0,255)}
      t.same=t
      local blob=pluto.persist({},t)
      engine:tag{"var",name="save_blob",data=blob}
      local recovered=pluto.unpersist({},engine:var("save_blob"))
      assert(recovered==recovered.same and recovered.s==t.s)
      local file=assert(io.open("save/out.dat","wb"))
      file:write(blob)
      assert(file:close())
      local reader=assert(io.open("out.dat","rb"))
      assert(reader:read("*a")==blob)
      reader:close()
      assert(not pcall(io.open,"../bad","w"))
    "#).unwrap();
}

#[test]
fn utf8_asb_source_stays_utf8_with_cp932_project_default() {
    fn string(out: &mut Vec<u8>, s: &str) {
        out.extend_from_slice(&(s.len() as u32).to_le_bytes());
        out.extend_from_slice(s.as_bytes());
        out.push(0);
    }
    let mut bytes = b"ASB\0\0".to_vec();
    bytes.extend_from_slice(&1u32.to_le_bytes());
    bytes.extend_from_slice(&0u32.to_le_bytes());
    string(&mut bytes, "lua");
    bytes.extend_from_slice(&1u32.to_le_bytes());
    bytes.extend_from_slice(&1u32.to_le_bytes());
    string(&mut bytes, "script");
    string(&mut bytes, "engine:tag{'var',name='unicode',data='日本語'}");
    let mut r = runtime(
        &[("story.asb", &bytes)],
        Arc::new(()),
        Options {
            charset: EngineCharset::Cp932,
            ..Options::default()
        },
        Arc::new(SaveStore::memory()),
    );
    r.boot("story.asb").unwrap();
    assert_eq!(r.variable("unicode").as_deref(), Some("日本語"));
}

struct ConfiguredSave(SaveDataPath);
impl Host for ConfiguredSave {
    fn save_path(&self) -> Option<SaveDataPath> {
        Some(self.0.clone())
    }
}
#[test]
fn mounted_directory_is_applied_only_once() {
    let root = if cfg!(windows) { "D:/test" } else { "/test" };
    let path = SaveDataPath::select(root, "custom/").unwrap();
    let store = Arc::new(SaveStore::memory());
    let mut r = runtime(
        &[],
        Arc::new(ConfiguredSave(path)),
        Options::default(),
        store.clone(),
    );
    r.run_lua(
        "relative",
        br#"
        local io_path=engine:var('s.savepath')..'slot.bin'
        local f=assert(io.open(io_path,'wb'))
        f:write('value')
        f:close()
    "#,
    )
    .unwrap();
    assert_eq!(store.read("slot.bin").unwrap().unwrap(), b"value");
    assert!(!store.contains("custom/slot.bin"));
}

#[derive(Default)]
struct SurfaceHost;
impl Host for SurfaceHost {
    fn image_size(&self, path: &str) -> Result<Option<(u32, u32)>> {
        Ok(match path {
            "button.png" | "grain.png" => Some((64, 32)),
            "thumb.png" => Some((8, 32)),
            _ => None,
        })
    }
    fn font_names(&self) -> Vec<String> {
        vec!["Test Mono".into()]
    }
    fn pc_touch_compat(&self) -> bool {
        true
    }
}

#[test]
fn script_surface_wait_is_released_by_frame_handler() {
    let src = br#"[lua]
        function frame(e)
          if e:getScriptStatus()==4 and not e:isLoadingSurface(nil) then e:setScriptStatus(0) end
        end
        function bind(e,p)
          e:bindSurfaceAsync("button.png")
          e:setScriptStatus(4)
          e:setEventHandler{onEnterFrame="frame"}
        end
    [/lua][calllua function=bind][var name=ready data=1][stop]"#;
    let mut r = runtime(
        &[("main.iet", src)],
        Arc::new(SurfaceHost),
        Options::default(),
        Arc::new(SaveStore::memory()),
    );
    r.boot("main.iet").unwrap();
    r.tick(0).unwrap();
    assert_eq!(r.status(), Status::Waiting);
    assert!(r.variable("ready").is_none());
    r.tick(16).unwrap();
    assert_eq!(r.variable("ready").as_deref(), Some("1"));
    assert_eq!(r.status(), Status::Stopped);
}

#[test]
fn late_shader_binding_replaces_one_bank_and_preserves_old_frame() {
    let mut r = runtime(
        &[("effect.glsl", b"void main(){}")],
        Arc::new(SurfaceHost),
        Options::default(),
        Arc::new(SaveStore::memory()),
    );
    r.run_lua("setup",br#"
        engine:tag{"lyc",id="1",file="button.png"}
        engine:tag{"lyprop",id="1",shader="grain",shaderconstant="low,pair",low="0.25",pair="2, 0.5",shadertexture="textureUser",textureUser="grain.png"}
        engine:tag("flip")
    "#).unwrap();
    let before = r.frame();
    assert!(before.layers[0].shader.is_none());
    r.run_lua(
        "register",
        br#"engine:tag{"lyshader",id="grain",file="effect.glsl"}"#,
    )
    .unwrap();
    let after = r.frame();
    let d = &after.layers[0];
    assert_eq!(d.shader.as_deref(), Some("effect.glsl"));
    assert_eq!(d.shader_parameters.as_ref().unwrap()[1].1, [2., 0.5]);
    assert_eq!(&*d.shader_textures.as_ref().unwrap()[0].1, "grain.png");
    r.run_lua(
        "clear",
        br#"engine:tag{"lyprop",id="1",shaderconstant=""};engine:tag("flip")"#,
    )
    .unwrap();
    assert!(r.frame().layers[0].shader_parameters.is_none());
    assert!(r.frame().layers[0].shader_textures.is_some());
    assert!(d.shader_parameters.is_some());
}

#[test]
fn slider_clamps_and_updates_relative_value() {
    let mut r = runtime(
        &[("main.iet", b"[stop]")],
        Arc::new(SurfaceHost),
        Options::default(),
        Arc::new(SaveStore::memory()),
    );
    r.boot("main").unwrap();
    r.run_lua(
        "setup",
        br#"
        engine:tag{"var",name="volume",data=10}
        engine:tag{"slider",id="3",width=64,x=0,y=0,background_path="button.png",
           controller_path="thumb.png",var_name="volume",var_min=10,var_max=110}
        engine:tag("flip")
        seen=0
        selenis.setSliderCallback("3",function(n) seen=n end)
    "#,
    )
    .unwrap();
    r.tick(1).unwrap();
    assert_eq!(r.frame().layers.len(), 2);
    r.input(Input::Down {
        id: 1,
        x: 14.,
        y: 10.,
    })
    .unwrap();
    r.tick(1).unwrap();
    r.input(Input::Move {
        id: 1,
        x: 100.,
        y: 10.,
    })
    .unwrap();
    r.tick(1).unwrap();
    assert_eq!(r.variable("volume").as_deref(), Some("100"));
    r.run_lua("callback", b"assert(seen==100)").unwrap();
    r.input(Input::Cancel).unwrap();
    r.tick(1).unwrap();
    assert_eq!(r.status(), Status::Stopped);
}

#[test]
fn text_selection_glyph_and_unread_skip() {
    let mut r=basic("[chgmsg id=dialog][lyc id=8 width=5 height=6 color=ffffff][glyph layer=8 homing=1 left=3][flip][print data=AB][@][rp][stop]");
    r.tick(1).unwrap();
    assert_eq!(
        r.variable("s.current_message_layer").as_deref(),
        Some("dialog")
    );
    let frame = r.frame();
    let glyph = frame.layers.iter().find(|d| d.id.as_ref() == "8").unwrap();
    assert_eq!(glyph.transform.tx, 27.);
    r.input(Input::Advance).unwrap();
    r.tick(1).unwrap();
    assert_eq!(r.status(), Status::Stopped);
    assert!(!r
        .frame()
        .layers
        .iter()
        .any(|d| matches!(d.source, Source::Text(_))));
}
#[test]
fn file_lines_and_chunked_reads_stay_in_the_virtual_mount() {
    let mut r = runtime(
        &[("input", b"abc\r\ndef")],
        Arc::new(()),
        Options::default(),
        Arc::new(SaveStore::memory()),
    );
    r.run_lua(
        "input",
        br#"
        local f=assert(io.open("input"))
        assert(f:read(2)=="ab")
        assert(f:seek("set",0)==0)
        local rows={}
        for line in f:lines() do rows[#rows+1]=line end
        assert(#rows==2 and rows[1]=="abc" and rows[2]=="def")
        assert(io.close(f))
        assert(io.type(f)=="closed file")
    "#,
    )
    .unwrap();
}
#[test]
fn pc_tap_only_delays_matching_zero_wait_once() {
    let mut r = runtime(
        &[("main.iet", b"[stop]")],
        Arc::new(SurfaceHost),
        Options::default(),
        Arc::new(SaveStore::memory()),
    );
    r.boot("main").unwrap();
    r.run_lua(
        "events",
        br#"
      function clicked(e,p) e:tag{"wait",input=1,time=0} end
      function out(e,p) e:tag{"var",name="out",data=1} end
      engine:tag{"lyc",id="2",file="button.png"}
      engine:tag{"lyevent",id="2",type="click",mode="init",handler="calllua",["function"]="clicked"}
      engine:tag{"lyevent",id="2",type="rollout",mode="init",handler="calllua",["function"]="out"}
      engine:tag("flip")
    "#,
    )
    .unwrap();
    r.tick(10).unwrap();
    r.input(Input::Down {
        id: 4,
        x: 10.,
        y: 12.,
    })
    .unwrap();
    r.input(Input::Up {
        id: 4,
        x: 10.,
        y: 12.,
    })
    .unwrap();
    r.tick(10).unwrap();
    assert_eq!(r.status(), Status::Waiting);
    r.tick(10).unwrap();
    r.run_lua("hold", b"assert(engine:getMousePoint().x==10)")
        .unwrap();
    assert!(r.variable("out").is_none());
    r.tick(10).unwrap();
    r.run_lua("cleared", b"assert(engine:getMousePoint().x==-1)")
        .unwrap();
    assert_eq!(r.variable("out").as_deref(), Some("1"));
}

#[test]
fn timed_wait_out_reads_expired_reason_until_callback_returns() {
    let mut r = basic(
        r#"[lua]
          function leave(e)
            outgoing = e:getScriptWaitReason().time
          end
          engine:setEventHandler{onClickWaitOut="leave"}
        [/lua][wait time=2 input=1][stop]"#,
    );
    r.tick(10).unwrap();
    assert_eq!(r.status(), Status::Waiting);
    r.tick(5).unwrap();
    assert_eq!(r.status(), Status::Stopped);
    r.run_lua(
        "check",
        b"assert(outgoing == 12 and engine:getScriptWaitReason().time == nil)",
    )
    .unwrap();
}

#[test]
fn click_handler_precedes_raw_key_filter_and_uses_registration_name() {
    let mut r = runtime(
        &[("main.iet", b"[stop]")],
        Arc::new(SurfaceHost),
        Options::default(),
        Arc::new(SaveStore::memory()),
    );
    r.boot("main").unwrap();
    r.run_lua(
        "events",
        br#"
          trace=""
          engine:setEventFilter(function(e, name, p)
            trace=trace..name..(p.type or "").." "
            return 0
          end)
          function clicked(e,p) trace=trace.."clicked " end
          function key(e,p)
            if e:getMousePoint().x == 10 then trace=trace.."key " end
          end
          function out(e,p) trace=trace.."out " end
          engine:tag{"lyc",id="2",file="button.png"}
          engine:tag{"lyevent",id="2",type="click",mode="init",handler="calllua",["function"]="clicked"}
          engine:tag{"lyevent",id="2",type="rollout",mode="init",handler="calllua",["function"]="out"}
          engine:tag{"setonpush",key=1,handler="calllua",["function"]="key"}
          engine:tag("flip")
        "#,
    ).unwrap();
    r.tick(10).unwrap();
    r.input(Input::Down {
        id: 4,
        x: 10.,
        y: 12.,
    })
    .unwrap();
    r.tick(10).unwrap();
    r.input(Input::Up {
        id: 4,
        x: 10.,
        y: 12.,
    })
    .unwrap();
    r.tick(10).unwrap();
    r.run_lua(
        "filter",
        b"assert(trace=='lyeventclick clicked setonpush key ',trace)",
    )
    .unwrap();
    r.tick(10).unwrap();
    r.run_lua(
        "call",
        b"assert(trace=='lyeventclick clicked setonpush key lyeventrollout out ',trace)",
    )
    .unwrap();
    assert_eq!(r.status(), Status::Stopped);
}

#[test]
fn decision_override_masks_one_frame_without_eating_the_next_real_press() {
    let mut r = basic("[@][var name=step data=1][@][var name=step data=2][stop]");
    r.tick(16).unwrap();
    r.run_lua("mask", b"engine:overrideKey{status=0}").unwrap();
    r.input(Input::Advance).unwrap();
    r.tick(16).unwrap();
    assert!(r.variable("step").is_none());
    r.input(Input::Advance).unwrap();
    r.tick(16).unwrap();
    assert_eq!(r.variable("step").as_deref(), Some("1"));
    r.run_lua("press", b"engine:overrideKey{key=138,status=32}")
        .unwrap();
    r.tick(16).unwrap();
    assert_eq!(r.variable("step").as_deref(), Some("2"));
    r.run_lua("check", b"assert(not engine:isDecide(138))")
        .unwrap();
}

#[test]
fn scripted_decision_pulse_expires_while_touch_is_held() {
    let mut c = basic("[keyconfig role=0 keys=124][@][@][stop]");
    c.tick(16).unwrap();
    assert_eq!(c.execution_state().decision_keys, vec![124]);
    c.input(Input::Down {
        id: 1,
        x: 1.,
        y: 1.,
    })
    .unwrap();
    c.run_lua(
        "decision",
        b"engine:overrideKey{status=0} engine:overrideKey{key=124,status=32}",
    )
    .unwrap();
    c.tick(16).unwrap();
    let first = c.position();
    c.tick(16).unwrap();
    assert_eq!(c.position(), first);
    assert_eq!(c.status(), Status::Waiting);
    c.run_lua(
        "check",
        b"assert(engine:isDown(1) and not engine:isDecide(124))",
    )
    .unwrap();
}

#[test]
fn large_lua_checkpoint_keeps_table_identity_on_both_outcomes() {
    let mut r = basic("[stop]");
    r.tick(1).unwrap();
    r.run_lua(
        "setup",
        br#"
        rows = {}
        for i=1,10000 do
            local item={n=i, name="row"..i}
            rows[i]=item
            rows[item]=i
            item.owner=rows
        end
        leaf=rows[9543]
        meta={__index=function() error("must not index via metatable") end}
        setmetatable(leaf,meta)
        function reject()
            rows[9543]=nil
            rows[leaf]=0
            setmetatable(leaf,nil)
            leaf.n=0
            leaf.extra={1,2}
            meta.__index=nil
            engine:tag{"var",name="lost",data=7}
            error("rollback large state")
        end
        engine:setEventHandler{onLoad="reject"}
        engine:tag{"save",file="large.dat"}
    "#,
    )
    .unwrap();
    let before = r.save_to_memory().unwrap();
    r.load_from_memory(&before).unwrap();
    let error = r
        .run_lua("attempt", br#"engine:tag{"load",file="large.dat"}"#)
        .unwrap_err();
    assert!(error.contains("rollback large state"), "{error}");
    r.run_lua(
        "verify",
        br#"
        assert(leaf==rows[9543] and rows[leaf]==9543 and leaf.owner==rows)
        assert(leaf.n==9543 and rawget(leaf,"extra")==nil)
        assert(getmetatable(leaf)==meta and type(meta.__index)=="function")
        assert(rows[rows[10000]]==10000)
    "#,
    )
    .unwrap();
    assert!(r.variable("lost").is_none());
}

#[test]
fn pointer_warp_is_a_host_capability() {
    for allow_script_pointer_warp in [false, true] {
        let opts = Options {
            allow_script_pointer_warp,
            ..Options::default()
        };
        let mut r = runtime(
            &[("main.iet", b"[stop]")],
            Arc::new(()),
            opts,
            Arc::new(SaveStore::memory()),
        );
        r.boot("main.iet").unwrap();
        r.input(Input::Move {
            id: 0,
            x: 10.,
            y: 20.,
        })
        .unwrap();
        r.tick(1).unwrap();
        r.run_lua("warp", br#"engine:tag{"mouse",left=44,top=88}"#)
            .unwrap();
        r.run_lua(
            "check",
            if allow_script_pointer_warp {
                b"local p=engine:getMousePoint() assert(p.x==44 and p.y==88)"
            } else {
                b"local p=engine:getMousePoint() assert(p.x==10 and p.y==20)"
            },
        )
        .unwrap();
    }
}

#[test]
fn an_event_temporarily_suspends_the_timer_without_leaving_it() {
    let mut r = basic(
        r#"[lua]
        trace = ""
        function enter(e) trace=trace.."i"..tostring(e:getScriptWaitReason().time) end
        function leave(e) trace=trace.."o"..tostring(e:getScriptWaitReason().time) end
        function inspect(e) trace=trace.."h"..e:getScriptStatus() end
        engine:setEventHandler{onClickWaitIn="enter",onClickWaitOut="leave"}
    [/lua][wait time=20 input=1][wait time=1 input=0][stop]"#,
    );
    r.tick(10).unwrap();
    r.run_lua(
        "queue",
        br#"selenis.dispatchEvent{"custom", handler="calllua", ["function"]="inspect"}"#,
    )
    .unwrap();
    r.tick(5).unwrap();
    r.run_lua(
        "pending",
        b"assert(trace=='i30h0' and engine:getScriptWaitReason().time==30,trace)",
    )
    .unwrap();
    r.tick(15).unwrap();
    r.run_lua("equal", b"assert(trace=='i30h0',trace)").unwrap();
    r.tick(1).unwrap();
    r.tick(2).unwrap();
    assert_eq!(r.status(), Status::Stopped);
    r.run_lua("released", b"assert(trace=='i30h0o30',trace)")
        .unwrap();
}

#[test]
fn transition_clicks_restore_as_one_batch_before_the_next_wait() {
    for skip in [false, true] {
        let mut r = basic(
            r#"[lua]
            trace=""
            function record(e,p) trace=trace.."h"..p.w end
            function enter(e) trace=trace.."i" end
            function leave(e)
                trace=trace..(e:getScriptWaitReason().time and "o" or "!")
            end
            engine:setEventHandler{onClickWaitIn="enter",onClickWaitOut="leave"}
            engine:setEventFilter(function(e,name,p)
                trace=trace.."f"..p.w
                if p.w=="b" then return 1 end
                return 0
            end)
        [/lua][trans type=1 time=30 input=1][wait time=0 input=1][stop]"#,
        );
        r.tick(10).unwrap();
        r.run_lua(
            "pressed",
            br#"
            for _,w in ipairs({"a","b","c"}) do
                selenis.dispatchEvent{"held",w=w,handler="calllua",["function"]="record"}
            end
            assert(trace=="")
        "#,
        )
        .unwrap();
        assert_eq!(r.execution_state().deferred, 3);
        if skip {
            r.input(Input::Advance).unwrap();
            r.tick(5).unwrap();
            r.run_lua("published", b"assert(trace=='fcfbfa',trace)")
                .unwrap();
            r.tick(5).unwrap();
        } else {
            r.tick(30).unwrap();
        }
        assert!(!r.execution_state().transition);
        assert_eq!(r.execution_state().deferred, 0);
        r.run_lua("resumed", b"assert(trace=='fcfbfahahci',trace)")
            .unwrap();
        r.tick(1).unwrap();
        assert_eq!(r.status(), Status::Stopped);
        r.run_lua("available", b"assert(trace=='fcfbfahahcio',trace)")
            .unwrap();
    }
}

#[test]
fn lua51_long_read_formats_keep_binary_save_bytes_and_eof_rules() {
    let mut r = basic("[stop]");
    r.run_lua(
        "file",
        br#"
        local data="A\000\255\r\nZ"
        local out=assert(io.open('prefs.dat','wb'))
        out:write(data)
        io.close(out)
        local f=assert(io.open('prefs.dat','rb'))
        assert(f:read('*all')==data)
        assert(f:read('*a')=='' and f:read('*all')=='')
        assert(not pcall(function() f:read('*wrong') end))
        f:close()
        f=assert(io.open('prefs.dat','rb'))
        assert(f:read('*line')=='A\000\255' and f:read('*l')=='Z')
        assert(f:read('*line')==nil)
        f:close()
    "#,
    )
    .unwrap();
}

#[test]
fn a_menu_wait_does_not_reshow_hidden_dialogue() {
    let mut r = basic("[print data=kept][wait time=1][sceout][wait time=0][stop]");
    r.tick(1).unwrap();
    assert!(!r.frame().layers.is_empty());
    r.tick(5).unwrap();
    r.tick(5).unwrap();
    assert_eq!(r.status(), Status::Stopped);
    assert!(r.frame().layers.is_empty());
    r.run_lua("show", b"engine:tag{'scein'}").unwrap();
    assert!(!r.frame().layers.is_empty());
}

#[test]
fn stop_during_fade_keeps_the_hide_clock_until_the_last_frame() {
    let mut r=basic("[scetween type=hide mode=add time=30 param=alpha diff=-255][print data=kept][wait time=1][sceout][stop]");
    r.tick(1).unwrap();
    r.tick(3).unwrap();
    r.tick(10).unwrap();
    assert_eq!(r.status(), Status::Stopped);
    assert!(!r.frame().layers.is_empty());
    r.tick(20).unwrap();
    assert!(r.frame().layers.is_empty());
}

fn playback_wait(mode: &str, click: &str) -> Runtime {
    let mut r = basic("[wait time=99999 input=1][var name=extra data=1][stop]");
    r.tick(16).unwrap();
    let config = format!(
        r#"
        engine:tag{{"keyconfig",role="0",keys="41,42,43,44"}}
        engine:tag{{"keyconfig",role="4",keys="41"}}
        engine:tag{{"keyconfig",role="10",keys="42"}}
        engine:tag{{"keyconfig",role="11",keys="43"}}
        engine:tag{{"keyconfig",role="13",keys="44"}}
        -- The test isolates cancel-role routing. A non-cancelling advance
        -- reaches [stop], which by default would turn AUTO off on its own.
        engine:tag{{"automode",allow="1",stopbyclick="{click}",stopbystop="0"}}
        engine:tag{{"automode",allow="1"}}
        engine:tag{{"exec",command="{mode}",mode="1"}}"#
    );
    r.run_lua("mode", config.as_bytes()).unwrap();
    r
}

fn decision(r: &mut Runtime, code: i32) {
    r.input(Input::Key { code, down: true }).unwrap();
    r.tick(16).unwrap();
}

#[test]
fn auto_and_command_skip_use_different_cancel_roles() {
    for (mode, click, key, flag) in [
        ("automode", "1", 42, "s.status.automode"),
        ("automode", "0", 43, "s.status.automode"),
        ("skip", "1", 44, "s.status.commandskip"),
    ] {
        let mut r = playback_wait(mode, click);
        assert_eq!(r.variable(flag).as_deref(), Some("1"));
        decision(&mut r, key);
        assert_eq!(r.variable(flag).as_deref(), Some("0"));
        assert_eq!(r.position().1, 1);
        assert!(r.variable("extra").is_none());
    }
}

#[test]
fn unrelated_roles_do_not_cancel_playback() {
    for (mode, click, key, flag) in [
        ("automode", "1", 41, "s.status.automode"),
        ("automode", "0", 42, "s.status.automode"),
        ("automode", "1", 43, "s.status.automode"),
        ("skip", "1", 42, "s.status.commandskip"),
    ] {
        let mut r = playback_wait(mode, click);
        decision(&mut r, key);
        assert_eq!(r.variable(flag).as_deref(), Some("1"));
    }
}

#[test]
fn cancelling_skip_owns_the_edge_before_raw_handlers() {
    let mut r = playback_wait("skip", "1");
    r.run_lua(
        "event",
        br#"
        calls=0
        function forbidden() calls=calls+100 end
        function stopped() calls=calls+1 end
        engine:tag{"setonpush",key="44",handler="calllua",["function"]="forbidden"}
        engine:tag{"setoncommandskipout",handler="calllua",["function"]="stopped"}
    "#,
    )
    .unwrap();
    decision(&mut r, 44);
    r.run_lua("check", b"assert(calls==0)").unwrap();
    assert_eq!(r.variable("s.status.commandskip").as_deref(), Some("0"));
    r.tick(16).unwrap();
    r.run_lua("check", b"assert(calls==1)").unwrap();
    assert_eq!(r.position().1, 1);
}

#[test]
fn auto_click_policy_round_trips_in_native_and_supplemented_saves() {
    for (click, exit) in [("0", 43), ("1", 42)] {
        let mut r = playback_wait("automode", click);
        let saved = r.save_to_memory().unwrap();
        let mut archive = decode_bow_archive(&saved, "BOWS").unwrap();
        assert_eq!(
            selenis_content::decode_bow_u8_section(archive.find_section(57).unwrap()).unwrap(),
            u8::from(click == "1")
        );
        archive
            .sections
            .retain(|s| !matches!(&s.tag.to_le_bytes(), b"SR01" | b"SR02"));
        assert_eq!(archive.sections.len(), 75);
        assert!(archive.find_section(29).is_none());
        let standard = encode_bow_archive(&archive).unwrap();
        for bytes in [&saved, &standard] {
            let mut loaded = basic("[wait time=99999 input=1][var name=extra data=1][stop]");
            loaded.load_from_memory(bytes).unwrap();
            decision(&mut loaded, exit);
            assert_eq!(loaded.variable("s.status.automode").as_deref(), Some("0"));
            assert_eq!(loaded.position().1, 1);
        }
    }
}

#[test]
fn clearing_a_hidden_page_does_not_hide_its_replacement_or_restore_old_ink() {
    for previous in ["", "[print data=OLD]"] {
        let mut r = basic(&format!(
            concat!(
                "[chgmsg id=speaker][scetween type=out mode=add time=750 param=alpha diff=-255]",
                "{}[sceout][/chgmsg][wait time=1]",
                "[chgmsg id=speaker][rp][print data=NEW][/chgmsg][stop]"
            ),
            previous
        ));
        r.tick(1).unwrap();
        assert!(r.frame().layers.is_empty());
        r.tick(30).unwrap();
        assert_eq!(r.status(), Status::Stopped);
        for dt in [0, 1000] {
            r.tick(dt).unwrap();
            let frame = r.frame();
            let visible: String = frame
                .layers
                .iter()
                .filter_map(|d| match &d.source {
                    Source::Text(s) if d.id.as_ref() == "speaker" => Some(s.text.as_str()),
                    _ => None,
                })
                .collect();
            assert_eq!(visible, "NEW");
        }
    }
}

#[test]
fn shared_root_alias_into_isolated() {
    let root = if cfg!(windows) { "D:/audit" } else { "/audit" };
    let shared = SaveDataPath::from_host(root, format!("{root}/shared/")).unwrap();
    let isolated = SaveDataPath::select(root, "save").unwrap();
    assert_eq!(shared.directory(), "");
    assert_eq!(isolated.directory(), "save");
    let create = |path, store| {
        let mut r = runtime(
            &[("main.iet", b"[var name=story data=27][@][stop]")],
            Arc::new(ConfiguredSave(path)),
            Options::default(),
            store,
        );
        r.boot("main.iet").unwrap();
        r.tick(16).unwrap();
        r
    };
    let mut source = create(shared.clone(), Arc::new(SaveStore::memory()));
    source
        .run_lua(
            "alias",
            br#"engine:setMagicPath{"shots",engine:var("s.savepath")}"#,
        )
        .unwrap();
    let bytes = source.save_to_memory().unwrap();
    let mut same = create(shared, Arc::new(SaveStore::memory()));
    same.load_from_memory(&bytes).unwrap();
    let store = Arc::new(SaveStore::memory());
    let mut other = create(isolated, store.clone());
    other
        .run_lua("before", br#"engine:tag{"var",name="story",data=41}"#)
        .unwrap();
    other
        .load_from_memory(&bytes)
        .expect("a save-root alias must follow a shared-to-isolated import");
    assert_eq!(other.variable("story").as_deref(), Some("27"));
    let isolated_slot = other.save_to_memory().unwrap();
    let alias = |bytes: &[u8]| {
        let a = decode_bow_archive(bytes, "BOWS").unwrap();
        let section = a.find_section(u32::from_le_bytes(*b"SR01")).unwrap();
        let data: serde_json::Value = serde_json::from_slice(&section.payload).unwrap();
        data["game"]["aliases"]["shots"]
            .as_str()
            .unwrap()
            .to_owned()
    };
    assert_eq!(alias(&isolated_slot), "save");
    same.load_from_memory(&isolated_slot).unwrap();
    assert_eq!(alias(&same.save_to_memory().unwrap()), ".");
    let mut legacy = decode_bow_archive(&bytes, "BOWS").unwrap();
    let state = legacy
        .sections
        .iter_mut()
        .find(|s| s.tag == u32::from_le_bytes(*b"SR01"))
        .unwrap();
    let mut json: serde_json::Value = serde_json::from_slice(&state.payload).unwrap();
    json.as_object_mut().unwrap().remove("save_aliases");
    state.payload = serde_json::to_vec(&json).unwrap();
    other
        .load_from_memory(&encode_bow_archive(&legacy).unwrap())
        .unwrap();
    assert_eq!(alias(&other.save_to_memory().unwrap()), "save");
    assert!(store.list("").unwrap().is_empty());
}

#[test]
fn named_wire_load_preserves_explicit_crossfade() {
    let store = Arc::new(SaveStore::memory());
    let mut r = runtime(
        &[(
            "main.iet",
            b"[lyc id=1 width=5 height=6 color=00ff00][flip][@][stop]",
        )],
        Arc::new(()),
        Options::default(),
        store.clone(),
    );
    r.boot("main.iet").unwrap();
    r.tick(16).unwrap();
    let mut a = decode_bow_archive(&r.save_to_memory().unwrap(), "BOWS").unwrap();
    a.sections.retain(|s| s.tag <= 84);
    store
        .write("slot.dat", &encode_bow_archive(&a).unwrap())
        .unwrap();
    r.run_lua(
        "before",
        br#"engine:tag{"lyc",id="1",width=5,height=6,color="ff0000"}; engine:tag("flip")"#,
    )
    .unwrap();
    assert_eq!(r.frame().layers[0].source, Source::Solid(0xff0000));
    r.run_lua(
        "load",
        br#"engine:tag{"load",file="slot.dat",type=1,time=300}"#,
    )
    .unwrap();
    let f = r.frame();
    assert_eq!(f.layers[0].source, Source::Solid(0x00ff00));
    let transition = f
        .transition
        .as_ref()
        .expect("load(type=1,time=300) must start a crossfade");
    assert_eq!(transition.previous[0].source, Source::Solid(0xff0000));
    r.tick(150).unwrap();
    assert!(r.frame().transition.is_some());
    r.tick(160).unwrap();
    assert!(r.frame().transition.is_none());
}

#[test]
fn named_load_persists_globals_before_replacing_story() {
    let store = Arc::new(SaveStore::memory());
    let mut r = runtime(
        &[("main.iet", b"[var name=scene data=5][@][stop]")],
        Arc::new(()),
        Options::default(),
        store.clone(),
    );
    r.boot("main.iet").unwrap();
    r.tick(16).unwrap();
    r.run_lua(
        "save",
        br#"
        engine:tag{"save",file="slot.dat"}
        engine:tag{"var",name="g.mark",data=77}
        engine:tag{"var",name="s.mark",data=88}
        engine:tag{"var",name="scene",data=6}
        "#,
    )
    .unwrap();
    r.run_lua("load", br#"engine:tag{"load",file="slot.dat"}"#)
        .unwrap();
    assert_eq!(r.variable("scene").as_deref(), Some("5"));
    assert_eq!(r.variable("g.mark").as_deref(), Some("77"));
    assert_eq!(r.variable("s.mark").as_deref(), Some("88"));
    let (g, _) =
        selenis_content::decode_bowg_global_data(&store.read("saveg.dat").unwrap().unwrap())
            .unwrap();
    let s = selenis_content::decode_bowx_system_data(&store.read("system.dat").unwrap().unwrap())
        .unwrap();
    assert_eq!(
        (
            g.get("g.mark").map(String::as_str),
            s.get("s.mark").map(String::as_str)
        ),
        (Some("77"), Some("88")),
        "named load retained the values in memory but failed to persist them",
    );
}

#[test]
fn wire_load_keeps_boot_shader_registration() {
    let mut r = runtime(
        &[
            ("main.iet", b"[@][stop]"),
            ("effect.glsl", b"void main(){}"),
        ],
        Arc::new(SurfaceHost),
        Options::default(),
        Arc::new(SaveStore::memory()),
    );
    r.boot("main.iet").unwrap();
    r.tick(16).unwrap();
    r.run_lua(
        "boot_shader",
        br#"
        engine:tag{"lyshader",id="grain",file="effect.glsl"}
        engine:tag{"lyc",id="1",file="button.png"}
        engine:tag{"lyprop",id="1",shader="grain"}
        engine:tag("flip")
        "#,
    )
    .unwrap();
    assert_eq!(r.frame().layers[0].shader.as_deref(), Some("effect.glsl"));
    let bytes = r.save_to_memory().unwrap();
    r.load_from_memory(&bytes).unwrap();
    assert_eq!(r.frame().layers[0].shader.as_deref(), Some("effect.glsl"));
    let mut a = decode_bow_archive(&bytes, "BOWS").unwrap();
    a.sections.retain(|s| s.tag <= 84);
    r.load_from_memory(&encode_bow_archive(&a).unwrap())
        .unwrap();
    assert_eq!(r.frame().layers[0].shader.as_deref(), Some("effect.glsl"));
}

#[test]
fn deleted_handle_cannot_overwrite_replacement() {
    let mut r = basic("[stop]");
    r.run_lua(
        "reuse",
        br#"
        local path = "save/file.bin"
        local original = assert(io.open(path, "wb"))
        assert(original:write("first"))
        assert(original:flush())
        assert(os.remove(path))
        local other = assert(io.open(path, "wb"))
        assert(other:write("replacement"))
        assert(other:close())
        original:write("stale")
        original:close()
        local check = assert(io.open(path, "rb"))
        local got = check:read("*a")
        check:close()
        assert(got == "replacement", "stale writer overwrote replacement: "..got)
        "#,
    )
    .unwrap();
}

#[test]
fn renamed_writer_follows_its_live_file() {
    let mut r = basic("[stop]");
    r.run_lua(
        "rename",
        br#"
        local original = assert(io.open("save/a.bin", "wb"))
        assert(original:write("first"))
        assert(original:flush())
        assert(os.rename("save/a.bin", "save/b.bin"))
        assert(original:write("second"))
        assert(original:close())
        local check = assert(io.open("save/b.bin", "rb"))
        local got = check:read("*a")
        check:close()
        assert(got == "firstsecond", "post-rename bytes lost from new file: "..got)
        assert(not io.open("save/a.bin", "rb"), "old name was recreated")
        "#,
    )
    .unwrap();
}

#[test]
fn append_update_starts_at_zero_and_appends_at_eof() {
    let mut r = basic("[stop]");
    r.run_lua(
        "append",
        br#"
        local path = "save/file.bin"
        local first = assert(io.open(path, "wb"))
        assert(first:write("test"))
        assert(first:close())
        local writer = assert(io.open(path, "a+"))
        assert(writer:read("*a") == "test", "a+ lost the initial read cursor")
        writer:seek("set", 0)
        assert(writer:write("!"))
        assert(writer:close())
        local check = assert(io.open(path, "rb"))
        assert(check:read("*a") == "test!")
        check:close()
        "#,
    )
    .unwrap();
}

#[test]
fn append_empty_close_creates_a_file() {
    let mut r = basic("[stop]");
    r.run_lua(
        "append_empty",
        br#"
        local new = assert(io.open("save/append.bin", "a"))
        assert(new:close())
        local check = assert(io.open("save/append.bin", "rb"), "append must create a missing file")
        assert(check:read("*a") == "")
        check:close()
        "#,
    )
    .unwrap();
}

#[test]
fn explode_partial_delimiter_matches_wire_helper() {
    let expected =
        selenis_content::engine_explode(EngineCharset::Utf8, b"x::a:", b"::", b"\\").unwrap();
    assert_eq!(expected.len(), 3);
    let mut r = basic("[stop]");
    r.run_lua(
        "explode",
        br#"engine:tag{"var",name="arr",system="explode",source="x::a:",delimiter="::"}"#,
    )
    .unwrap();
    assert_eq!(r.variable("arr.size").as_deref(), Some("3"));
    for (i, bytes) in expected.iter().enumerate() {
        assert_eq!(
            r.variable(&format!("arr.{i}")).as_deref(),
            Some(std::str::from_utf8(bytes).unwrap())
        );
    }
}

#[test]
fn pluto_never_emits_an_unreadable_repeated_value() {
    let mut r = basic("[stop]");
    r.run_lua(
        "pluto_roundtrip",
        br#"
        local s = string.rep("z", 65536)
        local entries = {}
        for i=1,514 do entries[i]=s end
        local ok, data = pcall(pluto.persist, {}, entries)
        assert(not ok and string.find(tostring(data), "referenced values exceed memory budget", 1, true))
        entries[514] = nil
        local restored = pluto.unpersist({}, pluto.persist({}, entries))
        assert(restored[1] == s and restored[513] == s)
        "#,
    ).unwrap();
}

#[test]
fn missing_named_load_rule_rolls_back_scene_and_lua() {
    let mut r = basic("[lyc id=1 width=5 height=6 color=00ff00][flip][@][stop]");
    r.tick(16).unwrap();
    r.run_lua(
        "setup",
        br#"
        function loaded(e)
            visits = visits + 1
            e:tag{"var",name="scene",data=88}
        end
        visits = 0
        engine:setEventHandler{onLoad="loaded"}
        engine:tag{"save",file="slot.dat"}
        engine:tag{"lyc",id="1",color="ff0000",width=5,height=6}
        engine:tag("flip")
        engine:tag{"var",name="scene",data=7}
        "#,
    )
    .unwrap();
    let before = r.frame();
    let err = r
        .run_lua(
            "load_bad",
            br#"engine:tag{"load",file="slot.dat",type=2,rule="missing.png",time=300}"#,
        )
        .unwrap_err();
    assert!(err.contains("transition rule"), "{err}");
    assert!(r.frame().transition.is_none());
    assert_eq!(r.frame().layers, before.layers);
    assert_eq!(r.variable("scene").as_deref(), Some("7"));
    r.run_lua("rollback", b"assert(visits==0)").unwrap();
    r.run_lua(
        "retry",
        br#"engine:tag{"load",file="slot.dat"}; assert(visits==1)"#,
    )
    .unwrap();
    assert!(r.frame().transition.is_none());
    assert_eq!(r.variable("scene").as_deref(), Some("88"));
}

#[test]
fn append_writers_share_live_eof_and_keep_independent_read_positions() {
    let mut r = basic("[stop]");
    r.run_lua(
        "shared_io",
        br#"
        local a = assert(io.open("save/flags.bin", "a+"))
        local b = assert(io.open("flags.bin", "a+"))
        assert(a:write("a"))
        assert(b:read(1) == "a")
        assert(b:write("b"))
        assert(a:write("c"))
        assert(b:read(1) == "c")
        b:close()
        a:seek("set", 0)
        assert(a:read("*all") == "abc")
        a:close()
        "#,
    )
    .unwrap();
}

#[test]
fn scripted_load_crossfade_starts_at_the_last_visible_frame() {
    for standard in [false, true] {
        let store = Arc::new(SaveStore::memory());
        let mut r = runtime(
            &[(
                "main.iet",
                b"[lyc id=1 width=8 height=6 color=ff0000][flip][@][stop]",
            )],
            Arc::new(()),
            Options::default(),
            store.clone(),
        );
        r.boot("main.iet").unwrap();
        r.tick(16).unwrap();
        r.run_lua(
            "menu",
            br#"
            function fromMenu(e)
                e:tag{"lyc",id="1",width=8,height=6,color="00ff00"}
                if emit then e:tag{"flip"} end
                if fail then error("cancel restoration") end
                if fade then e:tag{"trans",type=1,time=250} end
            end
            engine:setEventHandler{onLoad="fromMenu"}
            engine:tag{"save",file="test.dat"}
            engine:tag{"lyc",id="1",width=8,height=6,color="0000ff"}
            engine:tag{"flip"}
            "#,
        )
        .unwrap();
        if standard {
            let mut a =
                decode_bow_archive(&store.read("test.dat").unwrap().unwrap(), "BOWS").unwrap();
            a.sections.retain(|s| s.tag <= 84);
            store
                .write("test.dat", &encode_bow_archive(&a).unwrap())
                .unwrap();
        }
        assert!(r
            .run_lua(
                "reject",
                br#"fail=true; engine:tag{"load",file="test.dat"}"#
            )
            .is_err());
        assert!(r.frame().transition.is_none());
        assert_eq!(r.frame().layers[0].source, Source::Solid(0x0000ff));
        r.run_lua(
            "accepted",
            br#"fail=false; fade=true; engine:tag{"load",file="test.dat"}"#,
        )
        .unwrap();
        let f = r.frame();
        let t = f.transition.unwrap();
        assert_eq!(t.progress, 0.0);
        assert_eq!(t.previous[0].source, Source::Solid(0x0000ff));
        assert_eq!(f.layers[0].source, Source::Solid(0x00ff00));
        r.tick(125).unwrap();
        assert_eq!(r.frame().transition.unwrap().progress, 0.5);
        r.tick(125).unwrap();
        assert!(r.frame().transition.is_none());
        assert_eq!(r.frame().layers[0].source, Source::Solid(0x00ff00));
    }
}

#[test]
fn a_named_load_origin_lasts_only_until_publication() {
    let mut r = basic("[lyc id=1 width=7 height=4 color=ff0000][flip][@][stop]");
    r.tick(16).unwrap();
    r.run_lua(
        "seed",
        br#"
        function no_op(e) end
        engine:setEventHandler{onLoad="no_op"}
        engine:tag{"save",file="test.dat"}
        engine:tag{"lyc",id="1",width=7,height=4,color="0000ff"}
        engine:tag{"flip"}
        engine:tag{"load",file="test.dat"}
        engine:tag{"lyc",id="1",width=7,height=4,color="00ff00"}
        engine:tag{"trans",type=1,time=10}
    "#,
    )
    .unwrap();
    assert_eq!(
        r.frame().transition.unwrap().previous[0].source,
        Source::Solid(0x0000ff)
    );
    r.tick(16).unwrap();
    r.run_lua(
        "explicit",
        br#"
        engine:tag{"load",file="test.dat"}
        engine:tag{"flip"}
        engine:tag{"trans",type=1,time=10}
    "#,
    )
    .unwrap();
    assert_eq!(
        r.frame().transition.unwrap().previous[0].source,
        Source::Solid(0xff0000)
    );
    r.tick(16).unwrap();
    r.run_lua(
        "standalone",
        br#"
        engine:tag{"lyc",id="1",width=7,height=4,color="0000ff"}
        engine:tag{"flip"}
        engine:tag{"load",file="test.dat"}
    "#,
    )
    .unwrap();
    assert_eq!(r.frame().layers[0].source, Source::Solid(0xff0000));
    r.run_lua("unrelated", br#"engine:tag{"trans",type=1,time=10}"#)
        .unwrap();
    assert_eq!(
        r.frame().transition.unwrap().previous[0].source,
        Source::Solid(0xff0000)
    );
}

#[test]
fn named_load_keeps_the_outgoing_frame_across_script_only_waits() {
    for standard in [false, true] {
        let store = Arc::new(SaveStore::memory());
        let mut r = runtime(
            &[(
                "main.iet",
                b"[lyc id=1 width=8 height=6 color=ff0000][flip][@][stop]",
            )],
            Arc::new(()),
            Options::default(),
            store.clone(),
        );
        r.boot("main.iet").unwrap();
        r.tick(16).unwrap();
        r.run_lua(
            "make-slot",
            br#"
            function restore(e)
                e:tag{"wait",time=1,input=0}
                e:enqueueTag{"wait",time=1,input=0}
                e:enqueueTag{"lyc",id="1",width=8,height=6,color="00ff00"}
                e:enqueueTag{"trans",type=1,time=60,input=0}
            end
            engine:setEventHandler{onLoad="restore"}
            engine:tag{"save",file="slot.dat"}
            engine:tag{"lyc",id="1",width=8,height=6,color="000000"}
            engine:tag{"flip"}
        "#,
        )
        .unwrap();
        if standard {
            let mut a =
                decode_bow_archive(&store.read("slot.dat").unwrap().unwrap(), "BOWS").unwrap();
            a.sections.retain(|s| s.tag <= 84);
            store
                .write("slot.dat", &encode_bow_archive(&a).unwrap())
                .unwrap();
        }
        let bytes = store.read("slot.dat").unwrap();
        r.run_lua("read", br#"engine:tag{"load",file="slot.dat"}"#)
            .unwrap();
        for _ in 0..2 {
            assert_eq!(r.execution_state().status_code, 4);
            assert!(r.frame().transition.is_none());
            assert_eq!(r.frame().layers[0].source, Source::Solid(0));
            r.tick(17).unwrap();
        }
        let f = r.frame();
        assert_eq!(f.layers[0].source, Source::Solid(0x00ff00));
        assert_eq!(f.transition.unwrap().previous[0].source, Source::Solid(0));
        r.tick(70).unwrap();
        assert_eq!(r.frame().layers[0].source, Source::Solid(0x00ff00));
        assert_eq!(store.read("slot.dat").unwrap(), bytes);
    }
}

#[test]
fn an_interactive_wait_or_flip_releases_the_old_load_screen() {
    for (input, publish) in [(1, false), (0, true)] {
        let mut r = basic("[lyc id=1 width=8 height=6 color=ff0000][flip][@][stop]");
        r.tick(16).unwrap();
        let callback = format!(
            r#"
            function restored(e)
                e:tag{{"wait",input={input},time=80}}
                if {publish} then e:tag{{"flip"}} end
            end
            engine:setEventHandler{{onLoad="restored"}}
            engine:tag{{"save",file="save.dat"}}
            engine:tag{{"lyc",id="1",width=8,height=6,color="000000"}}
            engine:tag{{"flip"}}
            engine:tag{{"load",file="save.dat"}}
        "#
        );
        r.run_lua("load", callback.as_bytes()).unwrap();
        assert_eq!(r.frame().layers[0].source, Source::Solid(0xff0000));
    }
}

#[test]
fn invisible_restored_layer_cannot_take_a_press() {
    let mut r = basic("[lyc id=1 width=80 height=60 color=ff0000][flip][@][stop]");
    r.tick(16).unwrap();
    r.run_lua(
        "masked",
        br#"
        function hit() error("a hidden layer was clicked") end
        function restored(e)
            e:tag{"wait",input=0,time=100}
        end
        engine:setEventHandler{onLoad="restored"}
        engine:tag{"lyevent",id="1",type="click",mode="init",handler="calllua",["function"]="hit"}
        engine:tag{"save",file="save.dat"}
        engine:tag{"lyc",id="1",width=80,height=60,color="000000"}
        engine:tag{"flip"}
        engine:tag{"load",file="save.dat"}
    "#,
    )
    .unwrap();
    r.input(Input::Down {
        id: 0,
        x: 4.,
        y: 4.,
    })
    .unwrap();
    r.tick(16).unwrap();
    r.input(Input::Up {
        id: 0,
        x: 4.,
        y: 4.,
    })
    .unwrap();
    r.tick(16).unwrap();
    assert_eq!(r.frame().layers[0].source, Source::Solid(0));
    r.tick(96).unwrap();
    assert_eq!(r.frame().layers[0].source, Source::Solid(0xff0000));
}

fn load_under_mask(standard: bool) -> Runtime {
    let store = Arc::new(SaveStore::memory());
    let mut r = runtime(
        &[(
            "main.iet",
            b"[lyc id=1 width=80 height=60 color=ff0000][flip][@][stop]",
        )],
        Arc::new(()),
        Options::default(),
        store.clone(),
    );
    r.boot("main.iet").unwrap();
    r.tick(16).unwrap();
    r.run_lua(
        "setup",
        br#"
        function restored(e)
            e:tag{"wait",input=0,time=24}
            e:enqueueTag{"flip"}
            e:enqueueTag{"wait",input=1,time=5000}
        end
        engine:setEventHandler{onLoad="restored"}
        engine:tag{"save",file="slot.dat"}
        engine:tag{"lyc",id="1",width=80,height=60,color="000000"}
        engine:tag{"flip"}
        "#,
    )
    .unwrap();
    if standard {
        let bytes = store.read("slot.dat").unwrap().unwrap();
        let mut archive = decode_bow_archive(&bytes, "BOWS").unwrap();
        archive.sections.retain(|s| s.tag <= 84);
        store
            .write("slot.dat", &encode_bow_archive(&archive).unwrap())
            .unwrap();
    }
    r.run_lua("load", br#"engine:tag{"load",file="slot.dat"}"#)
        .unwrap();
    r
}

#[test]
fn failing_a_second_load_does_not_discard_the_first_load_mask() {
    for standard in [false, true] {
        let mut r = load_under_mask(standard);
        let before = r.frame();
        assert_eq!(before.layers[0].source, Source::Solid(0));
        let error = r
            .run_lua(
                "reject second transition",
                br#"engine:tag{"load",file="slot.dat",type=2,rule="missing.png",time=300}"#,
            )
            .unwrap_err();
        assert!(error.contains("transition rule"), "{error}");
        assert_eq!(r.frame().layers, before.layers);
        r.tick(16).unwrap();
        assert_eq!(r.frame().layers, before.layers);
        r.tick(16).unwrap();
        assert_eq!(r.frame().layers[0].source, Source::Solid(0xff0000));
        assert_eq!(r.execution_state().status_code, 1);
    }
}

fn masked_press(standard: bool) -> Runtime {
    let mut r = load_under_mask(standard);
    r.input(Input::Down {
        id: 7,
        x: 4.,
        y: 4.,
    })
    .unwrap();
    r.tick(16).unwrap();
    assert_eq!(r.frame().layers[0].source, Source::Solid(0));
    r.run_lua("held", b"assert(engine:isDown(138))").unwrap();
    r.tick(16).unwrap();
    assert_eq!(r.frame().layers[0].source, Source::Solid(0xff0000));
    assert_eq!(r.execution_state().status_code, 1);
    r
}

#[test]
fn contact_begun_under_a_load_mask_cannot_advance_after_publication() {
    for standard in [false, true] {
        let mut r = masked_press(standard);
        let lift = Input::Up {
            id: 7,
            x: 4.,
            y: 4.,
        };
        r.input(lift).unwrap();
        r.tick(16).unwrap();
        r.run_lua("lifted", b"assert(not engine:isDown(138))")
            .unwrap();
        assert_eq!(r.execution_state().status_code, 1);
        r.input(Input::Down {
            id: 7,
            x: 4.,
            y: 4.,
        })
        .unwrap();
        r.input(lift).unwrap();
        r.tick(16).unwrap();
        assert_eq!(r.status(), Status::Stopped);
    }
}

#[test]
fn contact_begun_under_a_load_mask_cannot_activate_a_published_link() {
    let mut r = masked_press(false);
    r.run_lua(
        "link",
        br#"
        hits=0
        function hit() hits=hits+1 end
        engine:tag{"chgmsg",id="4.1",layered=1}
        engine:tag{"link",handler="calllua",["function"]="hit"}
        engine:tag{"print",data="hello"}
        engine:tag("/link")
        engine:tag("flip")
        "#,
    )
    .unwrap();
    let frame = r.frame();
    let text = frame
        .layers
        .iter()
        .find(|d| matches!(d.source, Source::Text(_)))
        .unwrap();
    let (x, y) = text
        .transform
        .point(text.bounds.width / 2., text.bounds.height / 2.);
    r.input(Input::Move { id: 7, x, y }).unwrap();
    r.input(Input::Up { id: 7, x, y }).unwrap();
    r.tick(16).unwrap();
    r.run_lua("old gesture", b"assert(hits==0)").unwrap();
    r.input(Input::Down { id: 7, x, y }).unwrap();
    r.input(Input::Up { id: 7, x, y }).unwrap();
    r.tick(16).unwrap();
    r.run_lua("new gesture", b"assert(hits==1)").unwrap();
}

fn put_link(r: &mut Runtime, handler: &str) -> (f32, f32) {
    let setup = format!(
        r#"
        hits=hits or 0
        function first() hits=hits+1 end
        function second() hits=hits+10 end
        engine:tag{{"chgmsg",id="4.1",layered=1}}
        engine:tag{{"rp",backlog=0}}
        engine:tag{{"link",handler="calllua",["function"]="{handler}"}}
        engine:tag{{"print",data="hello"}}
        engine:tag("/link")
        engine:tag("flip")
    "#
    );
    r.run_lua("link", setup.as_bytes()).unwrap();
    let frame = r.frame();
    let text = frame
        .layers
        .iter()
        .rev()
        .find(|d| matches!(d.source, Source::Text(_)))
        .unwrap();
    text.transform
        .point(text.bounds.width / 2., text.bounds.height / 2.)
}

#[test]
fn stale_text_link_release_neither_fires_nor_falls_through() {
    for (before, after) in [
        (false, "second"),
        (true, "second"),
        (true, "first"),
        (true, ""),
    ] {
        let mut r = basic("[@][stop]");
        r.tick(16).unwrap();
        let (x, y) = put_link(&mut r, "first");
        let clear = br#"engine:tag{"rp",backlog=0} engine:tag("flip")"#;
        if !before {
            r.run_lua("initially empty", clear).unwrap();
        }
        r.input(Input::Down { id: 1, x, y }).unwrap();
        r.tick(16).unwrap();
        if after.is_empty() {
            r.run_lua("gone", clear).unwrap();
        } else {
            assert_eq!(put_link(&mut r, after), (x, y));
        }
        r.run_lua(
            "new input handler",
            br#"
            function raw() hits=hits+100 end
            engine:tag{"setonpush",key=1,handler="calllua",["function"]="raw"}
        "#,
        )
        .unwrap();
        r.input(Input::Up { id: 1, x, y }).unwrap();
        r.tick(16).unwrap();
        r.run_lua("no click", b"assert(hits==0 and not engine:isDown(138))")
            .unwrap();
        assert_eq!(r.status(), Status::Waiting);
        r.run_lua("unbind", br#"engine:tag{"delonpush",key=1}"#)
            .unwrap();
        r.input(Input::Down { id: 1, x, y }).unwrap();
        r.input(Input::Up { id: 1, x, y }).unwrap();
        r.tick(16).unwrap();
        match after {
            "" => assert_eq!(r.status(), Status::Stopped),
            "first" => r.run_lua("new tap", b"assert(hits==1)").unwrap(),
            _ => r.run_lua("new tap", b"assert(hits==10)").unwrap(),
        }
    }
}

#[test]
fn link_allows_a_slide_between_glyphs_after_an_unrelated_flip() {
    let mut r = basic("[@][stop]");
    r.tick(16).unwrap();
    let (x, y) = put_link(&mut r, "first");
    r.input(Input::Down { id: 1, x, y }).unwrap();
    r.tick(16).unwrap();
    r.run_lua(
        "other",
        br#"engine:tag{"lyc",id="2",width=1,height=1,color="00ff00"} engine:tag("flip")"#,
    )
    .unwrap();
    let frame = r.frame();
    let next = frame
        .layers
        .iter()
        .rev()
        .filter(|d| matches!(d.source, Source::Text(_)))
        .nth(1)
        .unwrap();
    let (x2, y2) = next
        .transform
        .point(next.bounds.width / 2., next.bounds.height / 2.);
    assert_ne!((x, y), (x2, y2));
    r.input(Input::Move {
        id: 1,
        x: x2,
        y: y2,
    })
    .unwrap();
    r.input(Input::Up {
        id: 1,
        x: x2,
        y: y2,
    })
    .unwrap();
    r.tick(16).unwrap();
    r.run_lua("once", b"assert(hits==1)").unwrap();
    assert_eq!(r.status(), Status::Waiting);
}

#[test]
fn losing_a_button_during_a_press_does_not_trigger_the_next_raw_handler() {
    let mut r = basic("[@][stop]");
    r.tick(16).unwrap();
    r.run_lua(
        "start",
        br#"
        hits=0
        function fail() hits=hits+1 end
        engine:tag{"lyc",id="3",width=70,height=40,color="ff0000"}
        engine:tag{"lyevent",id="3",type="click",mode="init",handler="calllua",["function"]="fail"}
        engine:tag("flip")
    "#,
    )
    .unwrap();
    r.input(Input::Down {
        id: 1,
        x: 8.,
        y: 8.,
    })
    .unwrap();
    r.tick(16).unwrap();
    r.run_lua(
        "new screen",
        br#"
        engine:tag{"lydel",id="3"}
        engine:tag{"setonpush",key=1,handler="calllua",["function"]="fail"}
        engine:tag("flip")
    "#,
    )
    .unwrap();
    r.input(Input::Up {
        id: 1,
        x: 8.,
        y: 8.,
    })
    .unwrap();
    r.tick(16).unwrap();
    assert_eq!(r.status(), Status::Waiting);
    r.tick(16).unwrap();
    r.run_lua("stale", b"assert(hits==0)").unwrap();
    r.input(Input::Down {
        id: 1,
        x: 8.,
        y: 8.,
    })
    .unwrap();
    r.input(Input::Up {
        id: 1,
        x: 8.,
        y: 8.,
    })
    .unwrap();
    r.tick(16).unwrap();
    // A fresh raw-key callback runs from the script FIFO on the next tick.
    assert_eq!(r.status(), Status::Running);
    r.tick(16).unwrap();
    r.run_lua("new", b"assert(hits==1)").unwrap();
    assert_eq!(r.status(), Status::Waiting);
}
