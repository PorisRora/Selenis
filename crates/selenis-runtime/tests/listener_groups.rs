// SPDX-License-Identifier: GPL-3.0-or-later
//! Group toggles affect typed listeners on attached descendants only.
use selenis_content::{decode_bow_archive, encode_bow_archive, Resources, SaveStore};
use selenis_runtime::{Input, Options, Runtime};
use std::sync::Arc;

fn menu() -> Runtime {
    let resources = Resources::from_memory([("main.iet", b"[stop]".to_vec())]).unwrap();
    let mut r = Runtime::new(
        Arc::new(resources),
        Some(Arc::new(SaveStore::memory())),
        Arc::new(()),
        Options::default(),
    )
    .unwrap();
    r.boot("main").unwrap();
    r.run_lua("buttons",br#"
        clicks=""
        function clicked(e,p) clicks=clicks..p.k end
        function toggle(id,mode)
            engine:tag{"lyevent",id=id,type="click",mode=mode}
        end
        function button(id,x,k)
            engine:tag{"lyc",id=id,width=20,height=20,color="112233"}
            engine:tag{"lyprop",id=id,left=x}
            engine:tag{"lyevent",id=id,mode="init",type="click",handler="calllua",["function"]="clicked",k=k}
        end
        button("4.1.0",0,"a")
        button("4.2.0",25,"b")
        button("40.1.0",50,"c")
        toggle("4.1.0","disable")
        toggle("4.2.0","disable")
        engine:tag("flip")
        toggle("4","enable")
    "#).unwrap();
    r.tick(16).unwrap();
    r
}

fn tap(r: &mut Runtime, x: f32) {
    r.input(Input::Down { id: 0, x, y: 6. }).unwrap();
    r.tick(16).unwrap();
    r.input(Input::Up { id: 0, x, y: 6. }).unwrap();
    r.tick(16).unwrap();
    r.tick(16).unwrap();
}

#[test]
fn group_toggle_reaches_nested_buttons_and_keeps_adjacent_paths_separate() {
    let mut r = menu();
    tap(&mut r, 7.);
    tap(&mut r, 32.);
    r.run_lua("lock", b"assert(clicks=='ab',clicks);toggle('4','disable')")
        .unwrap();
    tap(&mut r, 7.);
    tap(&mut r, 32.);
    tap(&mut r, 57.);
    r.run_lua(
        "unlock",
        b"assert(clicks=='abc',clicks);toggle('4.1','enable');toggle('4','reset')",
    )
    .unwrap();
    tap(&mut r, 7.);
    tap(&mut r, 32.);
    r.run_lua("check", b"assert(clicks=='abca',clicks)")
        .unwrap();
}

#[test]
fn property_fork_shares_only_listeners_and_replacement_never_aliases() {
    let mut r = menu();
    r.run_lua("move", br#"engine:tag{"lyprop",id="4.1.0",left=100}"#)
        .unwrap();
    let state = r.save_to_memory().unwrap();
    r.load_from_memory(&state).unwrap();
    r.run_lua("lock", b"toggle('4','disable')").unwrap();
    tap(&mut r, 7.);
    r.run_lua("unlock", b"assert(clicks=='');toggle('4','enable')")
        .unwrap();
    tap(&mut r, 107.);
    tap(&mut r, 7.);
    r.run_lua(
        "replace",
        b"assert(clicks=='a',clicks);button('4.1.0',100,'d');toggle('4.1.0','disable')",
    )
    .unwrap();
    tap(&mut r, 7.);
    r.run_lua("publish", b"assert(clicks=='aa',clicks);engine:tag('flip')")
        .unwrap();
    tap(&mut r, 107.);
    r.run_lua("check", b"assert(clicks=='aa',clicks);toggle('4','enable')")
        .unwrap();
    tap(&mut r, 107.);
    r.run_lua("new", b"assert(clicks=='aad',clicks)").unwrap();
}

#[test]
fn native_section_26_keeps_the_final_leaf_state_without_sr01() {
    let mut r = menu();
    r.run_lua("group", b"toggle('4','disable');toggle('4.2','enable')")
        .unwrap();
    let mut a = decode_bow_archive(&r.save_to_memory().unwrap(), "BOWS").unwrap();
    a.sections.retain(|s| s.tag != u32::from_le_bytes(*b"SR01"));
    r.load_from_memory(&encode_bow_archive(&a).unwrap())
        .unwrap();
    tap(&mut r, 7.);
    tap(&mut r, 32.);
    r.run_lua("check", b"assert(clicks=='b',clicks)").unwrap();
}

#[test]
fn transparent_hotspot_is_live_after_binding_and_follows_current_not_next() {
    let mut r = menu();
    let old = r.frame().layers;
    r.run_lua(
        "overlay",
        br#"
        engine:tag{"lyc",id="60.1",width=17,height=15,color="ffffff"}
        engine:tag{"lyprop",id="60.1",alpha=0}
        engine:tag("flip")
    "#,
    )
    .unwrap();
    r.tick(16).unwrap();
    assert_eq!(r.frame().layers, old);
    r.run_lua("bind",br#"
        engine:tag{"lyevent",id="60.1",mode="init",type="click",handler="calllua",["function"]="clicked",k="t"}
        engine:tag{"lyprop",id="60.1",left=100}
    "#).unwrap();
    tap(&mut r, 7.);
    r.run_lua(
        "before",
        b"assert(clicks=='t',clicks);toggle('60','disable')",
    )
    .unwrap();
    tap(&mut r, 7.);
    r.run_lua(
        "publish",
        b"assert(clicks=='ta',clicks);toggle('60','enable');engine:tag('flip')",
    )
    .unwrap();
    r.tick(16).unwrap();
    tap(&mut r, 107.);
    r.run_lua("after", b"assert(clicks=='tat',clicks)").unwrap();
    assert_eq!(r.frame().layers, old);
}

#[test]
fn zero_alpha_drag_surface_and_click_survive_both_archive_paths() {
    let mut r = menu();
    r.run_lua("drag",br#"
        function dragged(e,p) clicks=clicks..p.k end
        engine:tag{"lyc",id="5.1",width=16,height=16,color="ffffff"}
        engine:tag{"lyprop",id="5.1",alpha=0,draggable=1}
        engine:tag{"lyevent",id="5.1",type="dragin",mode="init",handler="calllua",["function"]="dragged",k="i"}
        engine:tag{"lyevent",id="5.1",type="dragout",mode="init",handler="calllua",["function"]="dragged",k="o"}
        engine:tag("flip")
    "#).unwrap();
    r.tick(16).unwrap();
    let data = r.save_to_memory().unwrap();
    let mut a = decode_bow_archive(&data, "BOWS").unwrap();
    a.sections.retain(|s| s.tag != u32::from_le_bytes(*b"SR01"));
    for bytes in [data, encode_bow_archive(&a).unwrap()] {
        r.load_from_memory(&bytes).unwrap();
        r.run_lua("reset", b"clicks=''").unwrap();
        assert!(r.frame().layers.iter().all(|d| d.id.as_ref() != "5.1"));
        tap(&mut r, 7.);
        r.run_lua("events", b"assert(clicks=='ioa',clicks)")
            .unwrap();
        r.input(Input::Down {
            id: 1,
            x: 7.,
            y: 6.,
        })
        .unwrap();
        r.tick(16).unwrap();
        r.input(Input::Cancel).unwrap();
        r.tick(16).unwrap();
        r.run_lua("cancel", b"assert(clicks=='ioai',clicks)")
            .unwrap();
    }
}

#[test]
fn hidden_and_zero_alpha_are_not_interchangeable() {
    let mut r = menu();
    r.run_lua("pass",br#"
        button("67",0,"t")
        engine:tag{"lyprop",id="67",alpha=0}
        engine:tag{"lyevent",id="67",type="click",mode="init",handler="calllua",["function"]="clicked",k="t",penetration=1}
        engine:tag("flip")
    "#).unwrap();
    r.tick(16).unwrap();
    tap(&mut r, 7.);
    r.run_lua(
        "hidden",
        br#"
        assert(clicks=="ta",clicks)
        engine:tag{"lyprop",id="67",visible=0}
        engine:tag("flip")
    "#,
    )
    .unwrap();
    r.tick(16).unwrap();
    tap(&mut r, 7.);
    r.run_lua("result", b"assert(clicks=='taa',clicks)")
        .unwrap();
}
