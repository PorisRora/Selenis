// SPDX-License-Identifier: GPL-3.0-or-later
//! Split layer/decide buttons exercised via the public script and touch APIs.
use selenis_content::{Resources, SaveStore};
use selenis_runtime::{Input, Options, Runtime, Status};
use std::sync::Arc;

const DOWN: Input = Input::Down {
    id: 4,
    x: 12.,
    y: 12.,
};
const UP: Input = Input::Up {
    id: 4,
    x: 12.,
    y: 12.,
};

fn step(r: &mut Runtime, events: &[Input]) {
    for event in events {
        r.input(*event).unwrap();
    }
    r.tick(10).unwrap();
}

fn lua(r: &mut Runtime, code: &str) {
    r.run_lua("fixture", code.as_bytes()).unwrap();
}

fn menu(changes: &str) -> Runtime {
    let assets = Resources::from_memory([("main.iet", b"[stop]".to_vec())]).unwrap();
    let mut r = Runtime::new(
        Arc::new(assets),
        Some(Arc::new(SaveStore::memory())),
        Arc::new(()),
        Options::default(),
    )
    .unwrap();
    r.boot("main.iet").unwrap();
    step(&mut r, &[]);
    lua(
        &mut r,
        r#"
        clicks,actions,leaves,hooked=0,0,0,0
        delay=0
        function select_button(e,p) clicks=clicks+1 end
        function leave(e,p) leaves=leaves+1 end
        function decide(e,p)
            actions=actions+1
            x=e:getMousePoint().x
        end
        function update_text(e,p)
            e:enqueueTag{"wait", time=delay, input=0}
            e:enqueueTag{"calllua",["function"]="tail"}
        end
        function tail(e,p) ended=true end
        function attach(e)
            e:tag{"lyc",id="2",width=64,height=32,color="ffffff"}
            e:tag{"lyevent",id="2",type="click",mode="init",key="action",click="perform",
                handler="calllua",["function"]="select_button"}
            e:tag{"lyevent",id="2",type="rollout",mode="init",handler="calllua",["function"]="leave"}
        end
        attach(engine)
        engine:tag{"setonpush",key=1,handler="calllua",["function"]="decide"}
        engine:tag{"lyc",id="9",left=90,width=8,height=8,color="ffffff"}
        engine:tag{"lyprop",id="9",left=90}
        engine:tag("flip")
        engine:setEventFilter(function(e, name, p)
            if name=="setonpush" then
                hooked=hooked+1
                if filter_key then return 1 end
            end
            return 0
        end)
        engine:tag{"lytween",id="9",param="alpha",from=200,to=255,time=18,["function"]="update_text"}
        engine:tag("flip")
    "#,
    );
    lua(&mut r, changes);
    step(&mut r, &[DOWN]);
    r
}

#[test]
fn one_confirmation_on_either_tick_of_a_menu_yield() {
    for offset in 0..=2 {
        let mut r = menu("");
        for _ in 0..offset {
            step(&mut r, &[]);
        }
        step(&mut r, &[UP]);
        if offset == 0 {
            lua(&mut r, "assert(clicks==1 and actions==0 and leaves==0)");
            step(&mut r, &[]);
        }
        lua(
            &mut r,
            "assert(ended and clicks==1 and actions==1 and hooked==1 and leaves==0 and x==12)",
        );
        for _ in 0..4 {
            step(&mut r, &[]);
        }
        lua(
            &mut r,
            "assert(clicks==1 and actions==1 and hooked==1 and leaves==1)",
        );
        assert_eq!(r.status(), Status::Stopped);
    }
}

#[test]
fn no_contact_replay_or_wait_consumption_behind_the_action() {
    let mut r = menu(
        r#"
        function decide(e,p)
            actions=actions+1
            e:enqueueTag{"wait",input=1,time=1000}
        end
    "#,
    );
    step(&mut r, &[UP]);
    for _ in 0..5 {
        step(&mut r, &[]);
    }
    lua(&mut r, "assert(clicks==1 and actions==1 and hooked==1)");
    assert_eq!(r.status(), Status::Waiting);
}

#[test]
fn replacement_or_change_of_binding_cannot_inherit_a_release() {
    for change in [
        r#"engine:tag{"lydel",id="2"}; attach(engine); engine:tag("flip")"#,
        r#"engine:tag{"lyprop",id="2",left=200}; engine:tag("flip")"#,
        r#"engine:tag{"lyc",id="8",width=64,height=32,color="abcdef"}
           engine:tag{"lyevent",id="8",type="click",mode="init",handler="calllua",["function"]="decide"}
           engine:tag("flip")"#,
        r#"engine:tag{"setonpush",key=1,handler="calllua",["function"]="decide"}"#,
        r#"engine:tag{"delonpush",key=1}"#,
        r#"function tail(e,p) e:tag{"lydel",id="2"}; attach(e); e:tag("flip") end"#,
    ] {
        let mut r = menu("");
        step(&mut r, &[UP]);
        lua(&mut r, change);
        for _ in 0..3 {
            step(&mut r, &[]);
        }
        lua(&mut r, "assert(clicks==1 and actions==0 and hooked==0)");
    }
}

#[test]
fn cancel_focus_or_another_pointer_discards_the_pending_decision() {
    for input in [
        Input::Cancel,
        Input::CancelTouches,
        Input::Focus(false),
        DOWN,
        Input::Move {
            id: 4,
            x: 14.,
            y: 12.,
        },
    ] {
        let mut r = menu("");
        step(&mut r, &[UP]);
        step(&mut r, &[input]);
        step(&mut r, &[]);
        lua(&mut r, "assert(clicks==1 and actions==0 and hooked==0)");
    }
}

#[test]
fn queued_tail_and_key_filter_still_own_the_result() {
    for (script, expected) in [
        ("delay=1", "assert(ended and actions==0 and hooked==0)"),
        (
            "filter_key=true",
            "assert(ended and actions==0 and hooked==1)",
        ),
        (
            r#"function tail(e,p) e:tag{"wait",time=250,input=0} end"#,
            "assert(actions==0 and hooked==0)",
        ),
        (
            r#"function select_button(e,p) e:enqueueTag{"wait",input=0,time=0} end"#,
            "assert(actions==0 and hooked==0)",
        ),
    ] {
        let mut r = menu(script);
        step(&mut r, &[UP]);
        for _ in 0..4 {
            step(&mut r, &[]);
        }
        lua(&mut r, expected);
    }
}

#[test]
fn no_confirmation_from_a_leave_and_return_or_a_second_finger() {
    let mut r = menu("");
    step(
        &mut r,
        &[
            Input::Move {
                id: 4,
                x: 72.,
                y: 16.,
            },
            Input::Move {
                id: 4,
                x: 12.,
                y: 12.,
            },
            UP,
        ],
    );
    for _ in 0..3 {
        step(&mut r, &[]);
    }
    lua(&mut r, "assert(actions==0 and hooked==0)");
    let mut r = menu("");
    step(
        &mut r,
        &[
            Input::Down {
                id: 7,
                x: 15.,
                y: 15.,
            },
            UP,
            Input::Up {
                id: 7,
                x: 15.,
                y: 15.,
            },
        ],
    );
    for _ in 0..3 {
        step(&mut r, &[]);
    }
    lua(&mut r, "assert(clicks==0 and actions==0 and hooked==0)");
}

#[test]
fn late_rollout_never_reaches_reused_layer_id() {
    for offset in 0..=1 {
        let mut r = menu(
            r#"
            function target_elsewhere(e,p) foreign_out=true end
            function decide(e,p)
                actions=actions+1
                e:tag{"lydel",id="2"}
                attach(e)
                e:tag{"lyevent",id="2",type="rollout",mode="init",
                    handler="calllua",["function"]="target_elsewhere"}
                e:tag("flip")
            end
        "#,
        );
        if offset == 1 {
            step(&mut r, &[]);
        }
        step(&mut r, &[UP]);
        for _ in 0..4 {
            step(&mut r, &[]);
        }
        lua(
            &mut r,
            "assert(clicks==1 and actions==1 and hooked==1 and not foreign_out)",
        );
    }
}

#[test]
fn compact_gesture_and_fresh_press_do_not_share_confirmation() {
    let mut r = menu("");
    step(&mut r, &[UP]);
    step(&mut r, &[DOWN]);
    step(&mut r, &[UP]);
    step(&mut r, &[]);
    lua(&mut r, "assert(clicks==2 and actions==1 and hooked==1)");
    let mut r = menu("");
    step(&mut r, &[Input::CancelTouches]);
    step(&mut r, &[DOWN, UP]);
    step(&mut r, &[]);
    lua(&mut r, "assert(clicks==1 and actions==1 and hooked==1)");
}

#[test]
fn direct_layer_action_and_explicit_input_mask_are_authoritative() {
    for change in [
        r#"engine:tag{"lyevent",id="2",type="click",mode="init",
            handler="calllua",["function"]="select_button"}; engine:tag("flip")"#,
        r#"function select_button(e,p) clicks=clicks+1; e:overrideKey{key=138, status=0} end"#,
    ] {
        let mut r = menu(change);
        step(&mut r, &[UP]);
        for _ in 0..3 {
            step(&mut r, &[]);
        }
        lua(&mut r, "assert(clicks==1 and actions==0 and hooked==0)");
    }
}
