// SPDX-License-Identifier: GPL-3.0-or-later
//! A load resets pending input, not the touch policy installed by the host script.
use selenis_android::{
    content::{decode_bow_archive, encode_bow_archive, Resources, SaveStore},
    runtime::{Input, Options, Runtime},
};
use std::sync::Arc;

fn lua(r: &mut Runtime, code: &str) {
    r.run_lua("profile", code.as_bytes()).unwrap();
}

fn menu(standard: bool, callback: &str) -> Runtime {
    let files = Resources::from_memory([("main.iet", b"[stop]".to_vec())]).unwrap();
    let store = Arc::new(SaveStore::memory());
    let mut r = Runtime::new(
        Arc::new(files),
        Some(store.clone()),
        Arc::new(()),
        Options::default(),
    )
    .unwrap();
    r.boot("main.iet").unwrap();
    r.tick(16).unwrap();
    lua(
        &mut r,
        &format!("function after(e)\n{callback}\nend\nengine:setEventHandler{{onLoad='after'}}"),
    );
    let mut bytes = r.save_to_memory().unwrap();
    if standard {
        let mut archive = decode_bow_archive(&bytes, "BOWS").unwrap();
        archive.sections.retain(|s| s.tag <= 84);
        bytes = encode_bow_archive(&archive).unwrap();
    }
    store.write("slot.dat", &bytes).unwrap();
    // Change policy *after* saving. Loading cannot restore this from the slot.
    lua(
        &mut r,
        "engine:setUseMultiTouch(1) engine:setFlickSensitivity(-1)",
    );
    r
}

const LOAD: &str = "engine:tag{'load',file='slot.dat'}";

fn fingers(r: &mut Runtime, count: usize) {
    for id in [4, 6, 7] {
        r.input(Input::Down { id, x: 10., y: 8. }).unwrap();
    }
    r.tick(16).unwrap();
    lua(
        r,
        &format!("assert(engine:getTouchCount()=={count}, engine:getTouchCount())"),
    );
    r.input(Input::CancelTouches).unwrap();
    r.tick(16).unwrap();
}

fn flick(r: &mut Runtime, expected: bool) {
    lua(
        r,
        r#"
        seen = 0
        function observe(e) if e:isDecide(152) then seen=seen+1 end end
        engine:setEventHandler{onEnterFrame="observe"}
        "#,
    );
    r.input(Input::Down {
        id: 4,
        x: 10.,
        y: 8.,
    })
    .unwrap();
    r.input(Input::Move {
        id: 4,
        x: 92.,
        y: 8.,
    })
    .unwrap();
    r.input(Input::Up {
        id: 4,
        x: 92.,
        y: 8.,
    })
    .unwrap();
    r.tick(16).unwrap();
    lua(r, &format!("assert(seen=={}, seen)", i32::from(expected)));
}

#[test]
fn loading_preserves_live_touch_limit_and_discards_held_contacts() {
    for standard in [false, true] {
        let mut r = menu(standard, "");
        r.input(Input::Down {
            id: 1,
            x: 12.,
            y: 6.,
        })
        .unwrap();
        r.tick(16).unwrap();
        lua(&mut r, LOAD);
        lua(&mut r, "assert(engine:getTouchCount()==0)");
        fingers(&mut r, 1);
    }
}

#[test]
fn loading_does_not_reenable_flicks() {
    for standard in [false, true] {
        let mut r = menu(standard, "");
        lua(&mut r, LOAD);
        flick(&mut r, false);
    }
}

#[test]
fn explicit_onload_policy_overrides_persist_only_on_commit() {
    for standard in [false, true] {
        let override_policy = "e:setUseMultiTouch(2) e:setFlickSensitivity(40)";
        let mut r = menu(standard, override_policy);
        lua(&mut r, LOAD);
        fingers(&mut r, 2);
        flick(&mut r, true);

        let mut r = menu(standard, &format!("{override_policy} error('rejected')"));
        assert!(r.run_lua("rejected", LOAD.as_bytes()).is_err());
        fingers(&mut r, 1);
        flick(&mut r, false);
    }
}
