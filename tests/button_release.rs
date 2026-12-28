// SPDX-License-Identifier: GPL-3.0-or-later
//! Host-independent tests for the lifetime of a plain layer press and a PC touch.
use selenis_android::{
    content::Resources,
    runtime::{Host, Input, Options, Runtime},
};
use std::sync::Arc;

struct TouchHost;
impl Host for TouchHost {
    fn pc_touch_compat(&self) -> bool {
        true
    }
}

fn lua(r: &mut Runtime, code: &str) {
    r.run_lua("press-guard", code.as_bytes()).unwrap();
}

fn menu() -> Runtime {
    let files = Resources::from_memory([("main.iet", b"[stop]".to_vec())]).unwrap();
    let mut r = Runtime::new(
        Arc::new(files),
        None,
        Arc::new(TouchHost),
        Options::default(),
    )
    .unwrap();
    r.boot("main.iet").unwrap();
    r.tick(16).unwrap();
    lua(
        &mut r,
        r#"
        old, new = 0, 0
        function hit_old() old = old+1 end
        function hit_new() new = new+1 end
        function create(fn)
            engine:tag{"lyc",id="2",width=64,height=32,color="ffffff"}
            engine:tag{"lyevent",id="2",type="click",mode="init",
                       handler="calllua",["function"]=fn}
        end
        create("hit_old")
        engine:tag("flip")
        "#,
    );
    r.tick(16).unwrap();
    r
}

fn touch(r: &mut Runtime, down: bool) {
    let point = if down {
        Input::Down {
            id: 4,
            x: 10.,
            y: 8.,
        }
    } else {
        Input::Up {
            id: 4,
            x: 10.,
            y: 8.,
        }
    };
    r.input(point).unwrap();
    r.tick(16).unwrap();
}

#[test]
fn stationary_release_cannot_hit_a_button_that_moved_after_down() {
    let mut r = menu();
    touch(&mut r, true);
    lua(
        &mut r,
        r#"engine:tag{"lyprop",id="2",left=96} engine:tag("flip")"#,
    );
    touch(&mut r, false);
    lua(&mut r, "assert(old==0 and new==0, old..'/'..new)");
}

#[test]
fn stationary_release_cannot_hit_a_hidden_button() {
    let mut r = menu();
    touch(&mut r, true);
    lua(
        &mut r,
        r#"engine:tag{"lyprop",id="2",visible=0} engine:tag("flip")"#,
    );
    touch(&mut r, false);
    lua(&mut r, "assert(old==0 and new==0, old..'/'..new)");
}

#[test]
fn same_identifier_on_a_new_page_does_not_inherit_a_press() {
    let mut r = menu();
    touch(&mut r, true);
    lua(&mut r, r#"create("hit_new") engine:tag("flip")"#);
    touch(&mut r, false);
    lua(&mut r, "assert(old==0 and new==0, old..'/'..new)");
    r.tick(16).unwrap();
    touch(&mut r, true);
    touch(&mut r, false);
    lua(&mut r, "assert(old==0 and new==1)");
}

#[test]
fn ordinary_release_preserves_unpublished_edits_and_in_bounds_property_forks() {
    for command in [
        r#"engine:tag{"lyprop",id="2",left=96}"#,
        r#"create("hit_new")"#,
        r#"engine:tag{"lyprop",id="2",left=2} engine:tag("flip")"#,
        r#"engine:tag{"lyprop",id="2",alpha=192} engine:tag("flip")"#,
    ] {
        let mut r = menu();
        touch(&mut r, true);
        lua(&mut r, command);
        touch(&mut r, false);
        r.tick(16).unwrap();
        lua(&mut r, "assert(old==1 and new==0, old..'/'..new)");
    }
}

#[test]
fn pc_release_hold_requires_the_real_up_to_equal_the_touch_origin() {
    for same in [true, false] {
        let mut r = menu();
        lua(
            &mut r,
            r#"
            function hit_old(e) e:tag{"wait",input=1,time=0} end
            function left(e) e:tag{"var",name="out",data=1} end
            engine:tag{"lyevent",id="2",type="rollout",mode="init",
                       handler="calllua",["function"]="left"}
            engine:tag("flip")
            "#,
        );
        r.input(Input::Down {
            id: 4,
            x: 10.,
            y: 8.,
        })
        .unwrap();
        r.input(Input::Up {
            id: 4,
            x: if same { 10. } else { 24. },
            y: 8.,
        })
        .unwrap();
        r.tick(16).unwrap();
        r.tick(16).unwrap();
        assert_eq!(r.variable("out").is_none(), same);
        r.tick(16).unwrap();
        assert_eq!(r.variable("out").as_deref(), Some("1"));
    }
}

#[test]
fn a_new_blocking_overlay_cannot_pass_a_press_through_to_an_old_button() {
    for (penetration, expected) in [(0, 0), (1, 1)] {
        let mut r = menu();
        touch(&mut r, true);
        lua(
            &mut r,
            &format!(
                r#"
            engine:tag{{"lyc",id="9",width=64,height=32,color="001122"}}
            engine:tag{{"lyevent",id="9",type="click",mode="init",handler="calllua",
                        ["function"]="hit_new",penetration={penetration}}}
            engine:tag("flip")
        "#
            ),
        );
        touch(&mut r, false);
        lua(
            &mut r,
            &format!("assert(old=={expected} and new==0,old..'/'..new)"),
        );
    }
}
