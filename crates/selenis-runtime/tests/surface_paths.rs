// SPDX-License-Identifier: GPL-3.0-or-later
//! Exercise the public script-to-draw path, using explicit synthetic mounts.
//! An image reference is useful only if the renderer can open its final key.
use selenis_content::{decode_bow_archive, decode_bow_u8_section, Resources, SaveStore};
use selenis_runtime::{Host, Options, Result, Runtime, Source};
use std::sync::{Arc, Mutex};

#[derive(Default)]
struct Images {
    calls: Mutex<Vec<String>>,
    logs: Mutex<Vec<String>>,
}
impl Host for Images {
    fn image_size(&self, file: &str) -> Result<Option<(u32, u32)>> {
        self.calls.lock().unwrap().push(file.to_owned());
        match file {
            "images/bg/dark.png" => Ok(Some((1920, 1080))),
            "views/lang/badge.PNG" => Ok(Some((640, 240))),
            "exact" | "exact.png" | "bad.jpg" | "tile.JPEG" | "mask.png" | "noise.jpeg"
            | "new/bright.png" => Ok(Some((64, 32))),
            "bad" => Err("decode bad: malformed image".into()),
            "too-big" => Err("decode too-big: image budget exceeded".into()),
            "too-big.png" => Ok(Some((1, 1))),
            _ => Ok(None),
        }
    }
    fn log(&self, _: i32, msg: &str) {
        self.logs.lock().unwrap().push(msg.into());
    }
}
fn fixture() -> (Runtime, Arc<Images>) {
    let assets = Resources::from_memory([
        ("main.iet", b"[stop]".to_vec()),
        ("images/bg/dark.png", vec![0]),
        ("views/lang/badge.PNG", vec![0]),
        ("mask.png", vec![0]),
    ])
    .unwrap();
    let host = Arc::new(Images::default());
    let mut game = Runtime::new(
        Arc::new(assets),
        Some(Arc::new(SaveStore::memory())),
        host.clone(),
        Options {
            width: 1920,
            height: 1080,
            ..Options::default()
        },
    )
    .unwrap();
    game.boot("main.iet").unwrap();
    (game, host)
}

#[test]
fn aliases_before_extension_lookup_and_renderers_receive_real_keys() {
    let (mut game, host) = fixture();
    game.run_lua(
        "boot",
        br#"
        engine:setMagicPath{"bg","images/bg"}
        engine:setMagicPath{"ui","views/lang"}
        assert(not engine:isFileExists(":ui/badge"))
        assert(engine:isFileExists(":ui/badge.PNG"))
        engine:tag{"rclick",allow=1}
        engine:tag{"lyc",id="1",file=":bg/dark"}
        engine:tag{"lyc",id="2",file=":ui/badge"}
        engine:tag{"lyprop",id="2",left=80,top=120}
        engine:tag("flip")
    "#,
    )
    .unwrap();
    let frame = game.frame();
    assert_eq!(frame.layers.len(), 2);
    assert_eq!(
        frame.layers[0].source,
        Source::Image("images/bg/dark.png".into())
    );
    assert_eq!(
        frame.layers[1].source,
        Source::Image("views/lang/badge.PNG".into())
    );
    assert_eq!(frame.layers[1].bounds.width, 640.);
    assert_eq!(frame.layers[1].transform.tx, 80.);
    assert!(host.logs.lock().unwrap().is_empty());
    let bytes = game.save_to_memory().unwrap();
    let bow = decode_bow_archive(&bytes, "BOWS").unwrap();
    assert_eq!(
        decode_bow_u8_section(bow.find_section(6).unwrap()).unwrap(),
        1
    );
    game.run_lua("unload", b"engine:tag{'lydel',id='2'};engine:tag('flip')")
        .unwrap();
    game.load_from_memory(&bytes).unwrap();
    assert_eq!(
        game.frame().layers[1].source,
        Source::Image("views/lang/badge.PNG".into())
    );
}

#[test]
fn candidate_order_prefers_exact_and_malformed_input_can_fall_through() {
    let (mut game, host) = fixture();
    game.run_lua(
        "order",
        br#"
        engine:tag{"lyc",id="1",file="exact"}
        engine:tag{"lyc",id="2",file="bad"}
        engine:tag{"lyc",id="3",file="tile",mask="mask"}
        engine:tag{"lyprop",id="3",shadertexture="noiseMap",noiseMap="noise"}
        engine:tag("flip")
    "#,
    )
    .unwrap();
    let frame = game.frame();
    assert_eq!(frame.layers[0].source, Source::Image("exact".into()));
    assert_eq!(frame.layers[1].source, Source::Image("bad.jpg".into()));
    assert_eq!(frame.layers[2].source, Source::Image("tile.JPEG".into()));
    assert_eq!(frame.layers[2].mask.as_deref(), Some("mask.png"));
    assert_eq!(
        frame.layers[2].shader_textures.as_ref().unwrap()[0]
            .1
            .as_ref(),
        "noise.jpeg"
    );
    assert_eq!(
        &host.calls.lock().unwrap()[..5],
        ["exact", "bad", "bad.png", "bad.PNG", "bad.jpg"]
    );
    game.run_lua(
        "budget",
        br#"
        engine:tag{"lyc",id="1",file="too-big"}
        engine:tag("flip")
    "#,
    )
    .unwrap();
    assert!(!host
        .calls
        .lock()
        .unwrap()
        .iter()
        .any(|x| x == "too-big.png"));
    assert_eq!(game.frame().layers[0].source, Source::Image("exact".into()));
}

#[test]
fn async_preload_freezes_alias_but_not_a_later_create() {
    let (mut game, host) = fixture();
    game.run_lua(
        "preload",
        br#"
        engine:setMagicPath{"a","images/bg"}
        engine:bindSurfaceAsync(":a/dark")
        assert(engine:isLoadingSurface(":a/dark"))
        engine:setMagicPath{"a","new"}
        assert(not engine:isLoadingSurface(":a/dark"))
        assert(engine:isLoadingSurface(nil))
    "#,
    )
    .unwrap();
    game.tick(16).unwrap();
    game.run_lua(
        "create",
        br#"
        assert(not engine:isLoadingSurface(nil))
        engine:tag{"lyc",id="1",file=":a/bright"}
        engine:tag{"trans",type=2,rule="mask",time=100}
    "#,
    )
    .unwrap();
    assert_eq!(
        game.frame().layers[0].source,
        Source::Image("new/bright.png".into())
    );
    assert_eq!(
        game.frame().transition.unwrap().rule.as_deref(),
        Some("mask.png")
    );
    assert!(host
        .calls
        .lock()
        .unwrap()
        .iter()
        .any(|x| x == "images/bg/dark.png"));
}

#[test]
fn cache_snapshot_covers_both_trees_bindings_and_future_film_keys() {
    let (mut game, _) = fixture();
    game.run_lua(
        "holds",
        br#"
        engine:setMagicPath{"a","images/bg"}
        engine:bindSurface(":a/dark")
        engine:bindSurfaceAsync("views/lang/badge")
        engine:tag{"lyc",id="1",file="exact",mask="mask"}
        engine:tag{"lyprop",id="1",shadertexture="noiseMap",noiseMap="noise"}
        engine:tag("flip")
        engine:tag{"lydel",id="1"}
        engine:tag{"anime",id="2",mode="init",file="tile",loop=-1}
        engine:tag{"anime",id="2",mode="add",file="new/bright",time=100}
        engine:tag{"anime",id="2",mode="end",time=200}
    "#,
    )
    .unwrap();
    let held = game.retained_image_keys().unwrap();
    for key in [
        "images/bg/dark",
        "views/lang/badge",
        "exact",
        "mask.png",
        "noise.jpeg",
        "tile.JPEG",
        "new/bright.png",
    ] {
        assert!(held.contains(key), "missing {key}");
    }
    let frame = game.frame();
    assert!(game.load_from_memory(b"not a valid archive").is_err());
    assert_eq!(held, game.retained_image_keys().unwrap());
    assert_eq!(frame.layers[0].source, game.frame().layers[0].source);
    game.run_lua(
        "publish",
        br#"
        engine:unbindSurface(":a/dark")
        engine:clearSurfaceLoadQueue()
        engine:tag{"trans",type=2,rule="mask",time=100}
    "#,
    )
    .unwrap();
    assert!(game.retained_image_keys().is_none());
    game.tick(120).unwrap();
    let held = game.retained_image_keys().unwrap();
    for key in [
        "images/bg/dark",
        "views/lang/badge",
        "exact",
        "mask.png",
        "noise.jpeg",
    ] {
        assert!(!held.contains(key), "stale {key}");
    }
    assert!(held.contains("tile.JPEG") && held.contains("new/bright.png"));
}

#[test]
fn a_busy_async_head_does_not_stop_script_frames_or_fifo_cancellation() {
    use std::sync::atomic::{AtomicBool, Ordering};
    #[derive(Default)]
    struct Delayed {
        busy: AtomicBool,
        calls: Mutex<Vec<String>>,
        heads: Mutex<Vec<Option<String>>>,
    }
    impl Host for Delayed {
        fn prefetch_surface(&self, path: Option<&str>) {
            self.heads.lock().unwrap().push(path.map(str::to_owned));
        }
        fn prefetch_pending(&self, path: &str) -> bool {
            assert_eq!(
                self.heads.lock().unwrap().last().unwrap().as_deref(),
                Some(path)
            );
            self.busy.load(Ordering::Relaxed)
        }
        fn image_size(&self, file: &str) -> Result<Option<(u32, u32)>> {
            self.calls.lock().unwrap().push(file.into());
            Ok(Some((10, 10)))
        }
    }
    let h = Arc::new(Delayed::default());
    let assets = Arc::new(Resources::from_memory([("main.iet", b"[stop]".to_vec())]).unwrap());
    let mut game = Runtime::new(
        assets,
        Some(Arc::new(SaveStore::memory())),
        h.clone(),
        Options::default(),
    )
    .unwrap();
    game.boot("main.iet").unwrap();
    game.tick(1).unwrap();
    h.busy.store(true, Ordering::Relaxed);
    game.run_lua(
        "queue",
        br#"
        engine:bindSurfaceAsync("alpha")
        engine:bindSurfaceAsync("beta")
        engine:bindSurfaceAsync("beta")
        assert(engine:isLoadingSurface("beta"))
    "#,
    )
    .unwrap();
    let f = game.frame().number;
    for _ in 0..4 {
        game.tick(16).unwrap();
    }
    assert_eq!(game.frame().number, f + 4);
    assert!(h.calls.lock().unwrap().is_empty());
    assert!(game.load_from_memory(b"incomplete").is_err());
    game.run_lua(
        "cancel",
        br#"
        assert(engine:isLoadingSurface("alpha"))
        assert(engine:isLoadingSurface(nil))
        engine:unbindSurface("alpha")
        assert(not engine:isLoadingSurface("alpha"))
        assert(engine:isLoadingSurface("beta"))
    "#,
    )
    .unwrap();
    game.tick(16).unwrap();
    assert!(h.calls.lock().unwrap().is_empty());
    h.busy.store(false, Ordering::Relaxed);
    game.tick(16).unwrap();
    game.run_lua(
        "drained",
        br#"
        assert(not engine:isLoadingSurface(nil))
        engine:bindSurfaceAsync("gamma")
        engine:clearSurfaceLoadQueue()
        assert(not engine:isLoadingSurface(nil))
    "#,
    )
    .unwrap();
    game.tick(16).unwrap();
    assert_eq!(h.calls.lock().unwrap().as_slice(), ["beta"]);
    assert_eq!(
        h.heads
            .lock()
            .unwrap()
            .iter()
            .map(|v| v.as_deref())
            .collect::<Vec<_>>(),
        [Some("alpha"), Some("beta"), None, Some("gamma"), None]
    );
}
