// SPDX-License-Identifier: GPL-3.0-or-later
use selenis_content::{EngineCharset, Resources, SaveStore};
use selenis_runtime::{Host, Options, Runtime};
use std::sync::{Arc, Mutex};

#[derive(Default)]
struct Reporter(Mutex<Vec<(i32, String)>>);
impl Host for Reporter {
    fn log(&self, level: i32, msg: &str) {
        self.0.lock().unwrap().push((level, msg.into()));
    }
}

fn vm() -> (Runtime, Arc<Reporter>) {
    let h = Arc::new(Reporter::default());
    let mut game = Runtime::new(
        Arc::new(Resources::from_memory([("main.iet", b"[stop]".to_vec())]).unwrap()),
        Some(Arc::new(SaveStore::memory())),
        h.clone(),
        Options {
            charset: EngineCharset::Cp932,
            ..Options::default()
        },
    )
    .unwrap();
    game.boot("main").unwrap();
    game.tick(16).unwrap();
    (game, h)
}

#[test]
fn http_body_is_raw_local_nul_terminated_and_rejects_bad_input_without_clearing() {
    let (mut a, h) = vm();
    let (b, _) = vm();
    assert!(a.http_response().is_empty());
    h.0.lock().unwrap().clear();
    a.run_lua(
        "body",
        br#"
        local hit=false
        engine:setLogFilter(function() hit=true; return 1 end)
        assert(select('#',engine:setHttpResponse(string.char(255,128,0,42)))==0)
        engine:setHttpResponse(9)
        engine:setHttpResponse({})
        engine:setHttpResponse()
        engine:setHttpResponse("extra",2)
        engine:setHttpResponse(string.rep("a",8*1024*1024+1))
        engine:restoreFontCache(2)
        assert(not hit)
    "#,
    )
    .unwrap();
    assert_eq!(a.http_response().as_ref(), &[255, 128]);
    assert!(b.http_response().is_empty());
    let logs = h.0.lock().unwrap().clone();
    assert_eq!(logs.len(), 6);
    assert!(logs.iter().all(|(level, _)| *level == 1));
    let snap = a.http_response();
    a.run_lua("clear", br#"engine:setHttpResponse("")"#)
        .unwrap();
    assert!(a.http_response().is_empty());
    assert_eq!(snap.as_ref(), &[255, 128]);
}

#[test]
fn local_post_clears_loader_value_calls_once_and_owns_an_immutable_reply() {
    let (mut a, _) = vm();
    let empty=a.dispatch_http_lua_post(br##"
        engine:setHttpResponse("discard")
        methods={noop=function(...) assert(select("#",...)==1 and (...)==engine);return "unused" end}
    "##,"methods.noop").unwrap();
    assert!(empty.call_succeeded && empty.lua_loaded && empty.body.is_empty());
    assert_eq!(empty.status_code, 200);
    assert!(!empty.keep_alive);
    let previous = a
        .dispatch_http_lua_post(
            b"function done(e) e:setHttpResponse('done') end\0error('bad')",
            "done\0ignore",
        )
        .unwrap();
    assert_eq!(previous.body.as_ref(), b"done");
    assert!(a
        .dispatch_http_lua_post(&vec![b' '; (8 << 20) + 1], "done")
        .is_err());
    assert!(a.dispatch_http_lua_post(b"", &"x".repeat(1025)).is_err());
    assert_eq!(a.http_response().as_ref(), b"done");
    let load_error = a
        .dispatch_http_lua_post(b"error('stop_loading')", "done")
        .unwrap();
    assert!(!load_error.lua_loaded && !load_error.call_succeeded);
    assert!(String::from_utf8_lossy(&load_error.body).contains("stop_loading"));
    let missing = a.dispatch_http_lua_post(b"", "not.there").unwrap();
    assert!(missing.lua_loaded && !missing.call_succeeded && !missing.body.is_empty());
    let thrown = a
        .dispatch_http_lua_post(
            b"function fail(e) e:setHttpResponse('half'); error('interrupt') end",
            "fail",
        )
        .unwrap();
    assert!(!thrown.call_succeeded && thrown.lua_loaded);
    assert!(String::from_utf8_lossy(&thrown.body).contains("interrupt"));
    assert_eq!(previous.body.as_ref(), b"done");
    assert_eq!(thrown.body, a.http_response());
}

#[test]
fn replies_are_not_slot_data_and_a_failed_restore_cannot_publish_a_new_body() {
    let (mut a, _) = vm();
    a.run_lua(
        "prepare",
        br#"
        function refuse(e) e:setHttpResponse("rejected"); error("no load") end
        engine:setEventHandler{onLoad="refuse"}
        engine:setHttpResponse("saved")
        engine:tag{"save",file="save0001.dat"}
        engine:setHttpResponse("live")
    "#,
    )
    .unwrap();
    let snap = a.save_to_memory().unwrap();
    assert!(a
        .run_lua("rollback", br#"engine:tag{"load",file="save0001.dat"}"#)
        .is_err());
    assert_eq!(a.http_response().as_ref(), b"live");
    a.run_lua("update", b"engine:setHttpResponse('current')")
        .unwrap();
    a.load_from_memory(&snap).unwrap();
    assert_eq!(a.http_response().as_ref(), b"current");
}
