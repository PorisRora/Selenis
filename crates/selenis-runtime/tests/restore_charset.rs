// SPDX-License-Identifier: GPL-3.0-or-later
//! The UTF-8 ASB loader may install a filter even if direct Lua calls use CP932.
use selenis_content::{EngineCharset, Resources, SaveStore};
use selenis_runtime::{Host, Options, Runtime};
use std::sync::Arc;

struct TestHost;
impl Host for TestHost {}

fn script() -> Vec<u8> {
    fn text(out: &mut Vec<u8>, s: &str) {
        out.extend((s.len() as u32).to_le_bytes());
        out.extend(s.as_bytes());
        out.push(0);
    }
    let mut b = b"ASB\0\0".to_vec();
    b.extend(3u32.to_le_bytes());
    for (name, key, value) in [
        (
            "lua",
            "script",
            r#"
            engine:setTagFilter({cmd=function(e,p) length=#p.msg;return 1 end})
            function onload()
                engine:setTagFilter({cmd=function() length=-1;return 1 end})
                error("rejected binding")
            end
            engine:setEventHandler{onLoad="onload"}
        "#,
        ),
        ("cmd", "msg", "あ"),
        ("stop", "", ""),
    ] {
        b.extend(0u32.to_le_bytes());
        text(&mut b, name);
        b.extend(1i32.to_le_bytes());
        b.extend(u32::from(!key.is_empty()).to_le_bytes());
        if !key.is_empty() {
            text(&mut b, key);
            text(&mut b, value);
        }
    }
    b
}

#[test]
fn restores_filter_with_its_original_charset_after_rejected_load() {
    let mut r = Runtime::new(
        Arc::new(Resources::from_memory([("main.asb", script())]).unwrap()),
        Some(Arc::new(SaveStore::memory())),
        Arc::new(TestHost),
        Options {
            charset: EngineCharset::Cp932,
            ..Options::default()
        },
    )
    .unwrap();
    r.boot("main.asb").unwrap();
    r.run_lua("save", br#"engine:tag{"save",file="probe.dat"}"#)
        .unwrap();
    let err = r
        .run_lua("attempt", br#"engine:tag{"load",file="probe.dat"}"#)
        .unwrap_err();
    assert!(err.contains("rejected binding"), "{err}");
    r.tick(16).unwrap();
    // Three bytes under ASB UTF-8. A stale CP932 binding would pass only two.
    r.run_lua("check", b"assert(length==3)").unwrap();
}
