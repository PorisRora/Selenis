// SPDX-License-Identifier: GPL-3.0-or-later
//! An occupied button can have two independent owners at the same point.
//! The overlay handles dragging. The selection beneath it and its script
//! alone decide whether releasing a stationary contact performs an action.
use selenis_content::Resources;
use selenis_runtime::{Input, Options, Runtime};
use std::sync::Arc;

const DOWN: Input = Input::Down {
    id: 4,
    x: 12.,
    y: 8.,
};
const STILL: Input = Input::Move {
    id: 4,
    x: 12.,
    y: 8.,
};
const UP: Input = Input::Up {
    id: 4,
    x: 12.,
    y: 8.,
};

fn step(r: &mut Runtime, inputs: &[Input]) {
    for &event in inputs {
        r.input(event).unwrap();
    }
    r.tick(16).unwrap();
}

fn lua(r: &mut Runtime, code: &str) {
    r.run_lua("drag-button", code.as_bytes()).unwrap();
}

fn menu() -> Runtime {
    let files = Resources::from_memory([("main.iet", b"[stop]".to_vec())]).unwrap();
    let mut r = Runtime::new(Arc::new(files), None, Arc::new(()), Options::default()).unwrap();
    r.boot("main.iet").unwrap();
    step(&mut r, &[]);
    lua(
        &mut r,
        r#"
        presses, releases, drags, finished, clicks, actions, leaves = 0, 0, 0, 0, 0, 0, 0
        function track(e)
            if e:isDownEdge(1) then presses=presses+1 end
            if e:isUpEdge(1) then releases=releases+1 end
            if e:isDecide(143) then held=true end
            if e:isDecide(152) then right=true end
            if selected and e:isDown(1) then
                ready=true
                e:overrideKey{status=0}
            elseif selected and ready and sampled and e:isUpEdge(1) and not held then
                e:overrideKey{status=0}
                e:overrideKey{key=84,status=32}
            end
        end
        function enter() selected=true end
        function leave() selected=false leaves=leaves+1 end
        function click() clicks=clicks+1 end
        function drag() sampled=selected drags=drags+1 end
        function finish() finished=finished+1 end
        function act() actions=actions+1 end
        function bind(id, kind, fn)
            engine:tag{"lyevent",id=id,type=kind,mode="init",handler="calllua",["function"]=fn}
        end
        function target()
            engine:tag{"lyc",id="2",width=64,height=32,color="ffffff"}
            bind("2","rollover","enter")
            bind("2","rollout","leave")
            bind("2","click","click")
        end
        function cover()
            engine:tag{"lyc",id="8",width=64,height=32,color="ffffff"}
            engine:tag{"lyprop",id="8",alpha=0,draggable=1}
            bind("8","drag","drag")
            bind("8","dragout","finish")
        end
        target()
        cover()
        engine:tag{"setonpush",key=84,handler="calllua",["function"]="act"}
        engine:setEventHandler{onEnterFrame="track"}
        engine:tag("flip")
    "#,
    );
    step(&mut r, &[]);
    r
}

#[test]
fn short_and_stationary_taps_sample_the_overlay_before_one_release() {
    for frames in [0, 1, 2, 5] {
        let mut r = menu();
        r.input(DOWN).unwrap();
        for n in 0..frames {
            step(&mut r, &[]);
            if n == 0 {
                lua(&mut r, "assert(selected and drags==0 and not ready)");
            }
        }
        step(&mut r, &[UP]);
        for _ in 0..5 {
            step(&mut r, &[]);
        }
        lua(
            &mut r,
            "assert(presses==1 and releases==1 and finished==1 and clicks==1 and actions==1)
             assert(leaves==1 and engine:getTouchCount()==0 and not engine:isDown(1))",
        );
        lua(&mut r, &format!("assert(drags=={})", (frames - 1).max(1)));
    }
}

#[test]
fn coalesced_motion_and_stationary_holds_dispatch_once_per_held_tick() {
    let mut r = menu();
    step(&mut r, &[DOWN, STILL, STILL]);
    lua(&mut r, "assert(selected and drags==0)");
    step(&mut r, &[STILL, STILL, STILL]);
    lua(&mut r, "assert(ready and drags==1)");
    step(&mut r, &[]);
    lua(&mut r, "assert(drags==2)");
    step(&mut r, &[UP]);
    step(&mut r, &[]);
    lua(&mut r, "assert(drags==2 and finished==1 and actions==1)");
}

#[test]
fn a_deferred_release_cannot_reach_a_replacement_or_a_disabled_target() {
    for change in [
        r#"target(); engine:tag("flip")"#,
        r#"cover(); engine:tag("flip")"#,
        r#"bind("8","drag","drag")"#,
        r#"bind("2","click","click")"#,
        r#"engine:tag{"lyevent",id="8",type="dragout",mode="disable"}"#,
        r#"engine:tag{"lyevent",id="2",type="click",mode="disable"}"#,
        r#"engine:tag{"lyprop",id="8",visible=0}; engine:tag("flip")"#,
        r#"engine:tag{"lyprop",id="2",left=100}; engine:tag("flip")"#,
        r#"engine:tag{"setonpush",key=84,handler="calllua",["function"]="act"}"#,
        r#"engine:tag{"trans",type=1,time=50}"#,
        r#"engine:tag{"wait",input=0,time=100}"#,
        r#"engine:overrideKey{key=138,status=0}"#,
    ] {
        let mut r = menu();
        step(&mut r, &[DOWN, UP]);
        step(&mut r, &[]);
        lua(&mut r, "assert(drags==1 and releases==0)");
        lua(&mut r, change);
        for _ in 0..10 {
            step(&mut r, &[]);
        }
        lua(
            &mut r,
            "assert(releases==0 and actions==0 and clicks==0 and finished==0)
             assert(engine:getTouchCount()==0 and not engine:isDown(1))",
        );
    }
}

#[test]
fn unpublished_geometry_does_not_replace_the_contact_owner() {
    let mut r = menu();
    step(&mut r, &[DOWN, UP]);
    lua(&mut r, r#"engine:tag{"lyprop",id="2",left=100}"#);
    for _ in 0..4 {
        step(&mut r, &[]);
    }
    lua(&mut r, "assert(drags==1 and actions==1 and clicks==1)");
}

#[test]
fn interruption_or_new_input_discards_the_old_release() {
    for event in [
        Input::CancelTouches,
        Input::Cancel,
        Input::Focus(false),
        Input::Key {
            code: 17,
            down: true,
        },
        Input::Down {
            id: 4,
            x: 200.,
            y: 8.,
        },
    ] {
        let mut r = menu();
        step(&mut r, &[DOWN, UP]);
        step(&mut r, &[event]);
        step(&mut r, &[]);
        lua(
            &mut r,
            "assert(releases==0 and actions==0 and drags==0 and finished==0 and clicks==0)",
        );
        match event {
            Input::Key { .. } => lua(&mut r, "assert(engine:isDown(17))"),
            Input::Down { .. } => {
                lua(
                    &mut r,
                    "assert(engine:getTouchCount()==1 and engine:getMousePoint().x==200)",
                );
                step(&mut r, &[UP]);
            }
            _ => {}
        }
        lua(&mut r, "assert(engine:getTouchCount()==0)");
    }
}

#[test]
fn preserved_gesture_boundaries_do_not_become_short_taps() {
    let mut r = menu();
    step(&mut r, &[DOWN]);
    step(
        &mut r,
        &[Input::Move {
            id: 4,
            x: 125.,
            y: 8.,
        }],
    );
    step(&mut r, &[UP]);
    step(&mut r, &[]);
    lua(
        &mut r,
        "assert(right and drags==1 and finished==1 and actions==0 and clicks==0)",
    );

    let mut r = menu();
    step(&mut r, &[DOWN]);
    step(
        &mut r,
        &[Input::Down {
            id: 6,
            x: 12.,
            y: 8.,
        }],
    );
    step(
        &mut r,
        &[
            UP,
            Input::Up {
                id: 6,
                x: 12.,
                y: 8.,
            },
        ],
    );
    step(&mut r, &[]);
    lua(
        &mut r,
        "assert(drags==0 and finished==0 and actions==0 and clicks==0 and engine:getTouchCount()==0)",
    );

    let mut r = menu();
    lua(&mut r, "engine:setUseTouchHold(true)");
    step(&mut r, &[DOWN]);
    step(&mut r, &[]);
    r.tick(1000).unwrap();
    step(&mut r, &[UP]);
    step(&mut r, &[]);
    lua(
        &mut r,
        "assert(held and finished==1 and actions==0 and clicks==0)",
    );

    let mut r = menu();
    step(&mut r, &[DOWN, UP]);
    r.tick(501).unwrap();
    step(&mut r, &[]);
    lua(
        &mut r,
        "assert(engine:getTouchCount()==0 and actions==0 and clicks==0 and finished==0)",
    );
}

#[test]
fn ordinary_buttons_and_incomplete_drag_bindings_keep_same_tick_taps() {
    for change in [
        r#"engine:tag{"lydel",id="8"}; engine:tag("flip")"#,
        r#"engine:tag{"lyevent",id="8",type="drag",mode="reset"}"#,
        r#"engine:tag{"lyevent",id="8",type="dragout",mode="reset"}"#,
        r#"engine:tag{"lyevent",id="2",type="rollover",mode="reset"}"#,
        r#"engine:tag{"lyevent",id="8",type="drag",mode="init",file="main.iet",
                       handler="calllua",["function"]="drag"}"#,
        r#"engine:tag{"lydel",id="8"}
           engine:tag{"lyc",id="1",width=64,height=32,color="ffffff"}
           engine:tag{"lyprop",id="1",draggable=1}
           bind("1","drag","drag")
           bind("1","dragout","finish")
           engine:tag("flip")"#,
    ] {
        let mut r = menu();
        lua(&mut r, change);
        step(&mut r, &[DOWN, UP]);
        lua(
            &mut r,
            "assert(presses==1 and releases==1 and clicks==1 and actions==0)
             assert(drags==0 and engine:getTouchCount()==0)",
        );
    }
}

#[test]
fn replacing_both_layers_on_release_cannot_roll_out_the_new_page() {
    let mut r = menu();
    lua(
        &mut r,
        r#"
        function foreign() transferred=true end
        function finish()
            finished=finished+1
            target()
            cover()
            bind("8","rollout","foreign")
            bind("2","rollout","foreign")
            engine:tag("flip")
        end
    "#,
    );
    step(&mut r, &[DOWN, UP]);
    for _ in 0..5 {
        step(&mut r, &[]);
    }
    lua(&mut r, "assert(finished==1 and not transferred)");
}
