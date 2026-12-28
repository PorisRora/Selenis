// SPDX-License-Identifier: GPL-3.0-or-later
use selenis_content::{Resources, SaveStore};
use selenis_runtime::*;
use std::{
    collections::BTreeMap,
    sync::{Arc, Mutex},
};

#[derive(Default)]
struct Fixture {
    counts: Mutex<BTreeMap<u64, u32>>,
    retired: Mutex<Vec<u64>>,
    draws: Mutex<usize>,
    // Hidden, horizontal offset, variable, action progress.
    poses: Mutex<BTreeMap<u64, [u8; 4]>>,
    captures: Mutex<Vec<u64>>,
    reject_capture: Mutex<bool>,
    reject_restore: Mutex<Option<u64>>,
}
impl Host for Fixture {
    fn emote_version(&self) -> &str {
        "test"
    }
    fn create_emote(&self, req: &Emote) -> Result<()> {
        self.counts.lock().unwrap().insert(req.id, 1);
        self.poses.lock().unwrap().insert(req.id, [0; 4]);
        Ok(())
    }
    fn emote_call(&self, id: u64, name: &str, args: &[Arg]) -> Result<Vec<Arg>> {
        let mut counts = self.counts.lock().unwrap();
        let n = counts.get_mut(&id).ok_or("retired")?;
        let mut poses = self.poses.lock().unwrap();
        let state = poses[&id];
        match (name, args) {
            ("clone", [Arg::Actor(k)]) => {
                counts.insert(*k, 1);
                poses.insert(*k, state);
                Ok(vec![])
            }
            ("release", []) => {
                *n = n.saturating_sub(1);
                Ok(vec![Arg::Number(*n as f64)])
            }
            ("addRef", []) => {
                *n += 1;
                Ok(vec![Arg::Number(*n as f64)])
            }
            ("refCount", []) => Ok(vec![Arg::Number(*n as f64)]),
            ("getCoord", []) => Ok(vec![
                Arg::Number(-4.5 + f64::from(state[1])),
                Arg::Number(7.25),
            ]),
            ("getVariable", [_]) => Ok(vec![Arg::Number(f64::from(state[2]))]),
            ("isHidden", []) => Ok(vec![Arg::Bool(state[0] != 0)]),
            ("hide" | "show", []) => {
                poses.get_mut(&id).unwrap()[0] = u8::from(name == "hide");
                Ok(vec![])
            }
            ("setCoord", [Arg::Number(x), ..]) => {
                poses.get_mut(&id).unwrap()[1] = *x as u8;
                Ok(vec![])
            }
            ("setVariable", [_, Arg::Number(x), ..]) => {
                poses.get_mut(&id).unwrap()[2] = *x as u8;
                Ok(vec![])
            }
            ("getOuterForce", [Arg::String(s)]) if s == "air" => {
                Ok(vec![Arg::Number(20.), Arg::Number(-5.)])
            }
            ("getOuterForce", [Arg::String(s)]) if s == "bad" => {
                Ok(vec![Arg::Number(1.), Arg::Number(f64::MAX)])
            }
            ("assignState", [Arg::Actor(source)]) => {
                let source = poses[source];
                poses.insert(id, source);
                Ok(vec![])
            }
            ("render", []) => {
                *self.draws.lock().unwrap() += 1;
                Ok(vec![])
            }
            ("progress", [Arg::Number(delta)]) => {
                poses.get_mut(&id).unwrap()[3] += *delta as u8;
                Ok(vec![])
            }
            _ => Err(format!("unexpected call: {name} {args:?}")),
        }
    }
    fn capture_emote(&self, id: u64) -> Result<Vec<u8>> {
        self.captures.lock().unwrap().push(id);
        if *self.reject_capture.lock().unwrap() {
            return Err("capture rejected".into());
        }
        Ok(self.poses.lock().unwrap()[&id].to_vec())
    }
    fn restore_emote(&self, id: u64, bytes: &[u8]) -> Result<()> {
        if *self.reject_restore.lock().unwrap() == Some(id) {
            return Err("restore rejected".into());
        }
        self.poses
            .lock()
            .unwrap()
            .insert(id, bytes.try_into().unwrap());
        Ok(())
    }
    fn drop_emote(&self, id: u64) {
        self.counts.lock().unwrap().remove(&id);
        self.poses.lock().unwrap().remove(&id);
        self.retired.lock().unwrap().push(id);
    }
}
fn fixture() -> (Runtime, Arc<Fixture>) {
    fixture_with("main.iet", b"[stop]")
}
fn fixture_with(name: &str, source: &[u8]) -> (Runtime, Arc<Fixture>) {
    let h = Arc::new(Fixture::default());
    let assets = Resources::from_memory([(name, source.to_vec()), ("unit.psb", vec![8])]).unwrap();
    let mut r = Runtime::new(
        Arc::new(assets),
        Some(Arc::new(SaveStore::memory())),
        h.clone(),
        Options::default(),
    )
    .unwrap();
    r.boot(name).unwrap();
    r.tick(1).unwrap();
    r.run_lua("actor",br#"p=assert(engine:createEmoteLayer{id="8",files={"unit.psb"},progress=false});engine:tag("flip")"#).unwrap();
    (r, h)
}
#[test]
fn writable_pairs_preserve_short_calls_and_alias_order() {
    let (mut r, _) = fixture();
    let x = r.bind_emote_float("xout", 0.).unwrap();
    let y = r.bind_emote_float("yout", 0.).unwrap();
    assert!(r.bind_emote_float("xout", 2.).is_err());
    assert!(r.bind_emote_float("engine", 2.).is_err());
    assert!(r.bind_emote_float("bad name", 2.).is_err());
    assert!(r.bind_emote_float("bad", f32::NAN).is_err());
    r.run_lua(
        "coord",
        br#"
        assert(tostring(p)=="E-mote Player")
        local x,y=p:getCoord()
        assert(x==-4.5 and y==7.25)
        assert(select('#',p:getCoord(xout,yout))==0)
        local a,b=p:getOuterForce("air")
        assert(a==20 and b==-5)"#,
    )
    .unwrap();
    assert_eq!((x.get(), y.get()), (-4.5, 7.25));
    r.run_lua(
        "outer",
        br#"assert(select('#',p:getOuterForce("air",xout,yout))==0)"#,
    )
    .unwrap();
    assert_eq!((x.get(), y.get()), (20., -5.));
    r.run_lua("alias", b"p:getCoord(xout,xout)").unwrap();
    assert_eq!(x.get(), 7.25);
}
#[test]
fn failed_outputs_do_not_partially_write_or_forge_actor_handles() {
    let (mut r, _) = fixture();
    let x = r.bind_emote_float("xout", 2.).unwrap();
    let y = r.bind_emote_float("yout", 3.).unwrap();
    r.run_lua(
        "invalid",
        br#"
        assert(not pcall(p.getCoord,p,xout,p))
        assert(not pcall(p.getCoord,p,xout,nil))
        assert(not pcall(p.getCoord,p,xout))
        assert(not pcall(p.getCoord,p,1,2))
        assert(not pcall(p.getOuterForce,p,"air",xout,{}))
        assert(not pcall(p.getOuterForce,p,"bad",xout,yout))
        assert(not pcall(p.assignState,p,xout))"#,
    )
    .unwrap();
    assert_eq!((x.get(), y.get()), (2., 3.));
    drop(y);
    r.run_lua("expired", b"assert(not pcall(p.getCoord,p,xout,yout))")
        .unwrap();
    assert_eq!(x.get(), 2.);
}
#[test]
fn clone_is_retired_once_and_borrowed_layer_survives() {
    let (mut r, h) = fixture();
    r.run_lua(
        "lifetime",
        br#"
       local a=p:clone()
       assert(a:refCount()==1 and a:addRef()==2 and a:release()==1)
       assert(select('#',p:assignState(a))==0)
       p:assignState(nil)
       p:assignState(p)
       assert(not pcall(p.assignState,p))
       assert(not pcall(p.render,p,1))
       assert(select('#',a:render())==0)
       assert(a:release()==0 and not pcall(a.refCount,a))
       assert(not pcall(p.assignState,p,a))
       assert(not pcall(a.assignState,a,nil))
       a=nil
       collectgarbage("collect")
       assert(p:release()==0 and p:refCount()==0 and p:addRef()==1)
       p:render()"#,
    )
    .unwrap();
    assert_eq!(*h.draws.lock().unwrap(), 2);
    assert_eq!(h.retired.lock().unwrap().len(), 1);
    assert_eq!(h.counts.lock().unwrap().len(), 1);
}
#[test]
fn failed_load_restores_detached_owner_and_both_outputs() {
    let (mut r, h) = fixture();
    let x = r.bind_emote_float("xout", 77.).unwrap();
    let y = r.bind_emote_float("yout", 55.).unwrap();
    r.run_lua(
        "save",
        br#"
       clone=p:clone()
       function refused()
           clone:getCoord(xout,yout)
           assert(clone:release()==0)
           assert(not pcall(clone.refCount,clone))
           error("reject after release")
       end
       engine:setEventHandler{onLoad="refused"}
       engine:tag{"save",file="probe.dat"}"#,
    )
    .unwrap();
    let err = r
        .run_lua("restore", br#"engine:tag{"load",file="probe.dat"}"#)
        .unwrap_err();
    assert!(err.contains("reject after release"), "{err}");
    assert_eq!((x.get(), y.get()), (77., 55.));
    assert_eq!(h.counts.lock().unwrap().len(), 2);
    r.run_lua("before", b"assert(clone:refCount()==1 and p:refCount()==1)")
        .unwrap();
    r.run_lua(
        "accept",
        br#"
        function refused()
           clone:getCoord(xout,yout)
           assert(clone:release()==0)
        end
        engine:tag{"load",file="probe.dat"}"#,
    )
    .unwrap();
    assert_eq!((x.get(), y.get()), (-4.5, 7.25));
    assert_eq!(h.counts.lock().unwrap().len(), 1);
    r.run_lua(
        "after",
        b"assert(not pcall(clone.refCount,clone));assert(not pcall(p.refCount,p))",
    )
    .unwrap();
}

#[test]
fn detached_pose_is_captured_once_and_failed_load_retires_new_clones() {
    let (mut r, h) = fixture();
    r.run_lua(
        "save",
        br#"
        a=p:clone()
        a:setVariable("v", 7, 0, 0)
        function refuse()
            local stage=assert(engine:getEmoteLayer{id="8"})
            stage:hide()
            b=a:clone()
            b:setCoord(36, 0, 0, 0)
            assert(b:refCount()==1)
            a:assignState(b)
            a:hide()
            a:setVariable("v", 11, 0, 0)
            a:progress(3)
            assert(a:addRef()==2 and a:release()==1 and a:release()==0)
            error("refused")
        end
        engine:setEventHandler{onLoad="refuse"}
        engine:tag{"save",file="probe.dat"}"#,
    )
    .unwrap();
    let before = h.poses.lock().unwrap().clone();
    h.captures.lock().unwrap().clear();
    let error = r
        .run_lua("load", br#"engine:tag{"load",file="probe.dat"}"#)
        .unwrap_err();
    assert!(error.contains("refused"), "{error}");
    assert_eq!(h.captures.lock().unwrap().len(), 1);
    assert_eq!(*h.poses.lock().unwrap(), before);
    assert_eq!(h.retired.lock().unwrap().len(), 2);
    r.run_lua(
        "check",
        br#"
        assert(b==nil and not a:isHidden() and a:refCount()==1)
        assert(a:getCoord()==-4.5 and a:getVariable("v")==7)
        assert(not p:isHidden())
        function refuse()
            b=a:clone()
            b:hide()
            assert(b:release()==0)
            a:setCoord(9,0,0,0)
            a:hide()
        end
        engine:tag{"load",file="probe.dat"}
        assert(a:isHidden() and a:getCoord()==4.5)
        assert(not pcall(b.refCount,b))
    "#,
    )
    .unwrap();
    assert_eq!(h.captures.lock().unwrap().len(), 2);
    assert_eq!(h.counts.lock().unwrap().len(), 2);
}

#[test]
fn snapshot_failure_prevents_the_write_and_read_only_load_does_not_capture() {
    let (mut r, h) = fixture();
    r.run_lua(
        "save",
        br#"
        a=p:clone()
        function hook()
            assert(a:addRef()==2)
            a:hide()
        end
        engine:setEventHandler{onLoad="hook"}
        engine:tag{"save",file="probe.dat"}"#,
    )
    .unwrap();
    h.captures.lock().unwrap().clear();
    *h.reject_capture.lock().unwrap() = true;
    let error = r
        .run_lua("load", br#"engine:tag{"load",file="probe.dat"}"#)
        .unwrap_err();
    assert!(error.contains("capture rejected"), "{error}");
    r.run_lua(
        "read",
        br#"
        assert(a:refCount()==1 and not a:isHidden())
        function hook()
            local b=a:clone()
            b:hide()
            assert(b:release()==0 and not a:isHidden() and a:getCoord()==-4.5)
        end
        engine:tag{"load",file="probe.dat"}
    "#,
    )
    .unwrap();
    assert_eq!(h.captures.lock().unwrap().len(), 1);
}

#[test]
fn failed_pose_restore_still_rolls_back_other_clones_and_lua() {
    let (mut r, h) = fixture();
    r.run_lua(
        "save",
        br#"
        a=p:clone(); b=p:clone(); data={n=5}
        function hook()
            a:hide(); b:hide(); data.n=7
            error("rejected callback")
        end
        engine:setEventHandler{onLoad="hook"}
        engine:tag{"save",file="probe.dat"}"#,
    )
    .unwrap();
    // The newest clone fails first. Rollback must still restore the older one.
    *h.reject_restore.lock().unwrap() = h.counts.lock().unwrap().keys().next_back().copied();
    let error = r
        .run_lua("load", br#"engine:tag{"load",file="probe.dat"}"#)
        .unwrap_err();
    assert!(
        error.contains("rejected callback") && error.contains("restore rejected"),
        "{error}"
    );
    r.run_lua(
        "check",
        b"assert(not a:isHidden() and b:isHidden() and data.n==5)",
    )
    .unwrap();
}

#[test]
fn detached_clone_is_rolled_back_on_failed_reset_but_kept_on_success() {
    let (mut r, h) = fixture_with(
        "main.lua",
        br#"
        if a then
            a:setCoord(10,0,0,0)
            if reject then error("reset rejected") end
        end
    "#,
    );
    r.run_lua("prepare", b"a=p:clone(); reject=true").unwrap();
    let err = r.run_lua("reset", br#"engine:tag{"reset"}"#).unwrap_err();
    assert!(err.contains("reset rejected"), "{err}");
    r.run_lua(
        "success",
        br#"
        assert(a:getCoord()==-4.5 and not p:isHidden())
        reject=false
        engine:tag{"reset"}
        assert(a:getCoord()==5.5)
    "#,
    )
    .unwrap();
    assert_eq!(h.captures.lock().unwrap().len(), 2);
}

#[test]
fn late_load_transition_keeps_only_the_pose_it_publishes() {
    for publish in [false, true] {
        let (mut player, h) = fixture();
        let old = *h.counts.lock().unwrap().keys().next().unwrap();
        player
            .run_lua(
                "prepare",
                br#"
            function afterLoad() end
            engine:setEventHandler{onLoad="afterLoad"}
            engine:tag{"save",file="pose.dat"}
        "#,
            )
            .unwrap();
        let script = if publish {
            r#"engine:tag{"load",file="pose.dat"}; engine:tag{"trans",type=1,time=60}"#
        } else {
            r#"engine:tag{"load",file="pose.dat"}; engine:tag{"flip"}"#
        };
        player.run_lua("load", script.as_bytes()).unwrap();
        let retained = h.counts.lock().unwrap().clone();
        assert_eq!(retained.contains_key(&old), publish);
        assert_eq!(retained.len(), if publish { 2 } else { 1 });
        if publish {
            let t = player.frame().transition.unwrap();
            assert!(t.previous.iter().any(|d| d.source == Source::Emote(old)));
            player.tick(61).unwrap();
            assert!(player.frame().transition.is_none());
            let active = h.counts.lock().unwrap().clone();
            assert_eq!(active.len(), 1);
            assert!(!active.contains_key(&old));
        }
    }
}
