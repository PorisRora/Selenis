// SPDX-License-Identifier: GPL-3.0-or-later
use selenis_content::{decode_bow_archive, encode_bow_archive, Resources, SaveStore};
use selenis_runtime::{Host, Input, Options, Result, Runtime, Source, Status};
use std::sync::{Arc, Mutex};

#[derive(Default)]
struct Output {
    flags: Mutex<Vec<bool>>,
    reject: bool,
}
impl Host for Output {
    fn image_size(&self, name: &str) -> Result<Option<(u32, u32)>> {
        Ok((name == "privacy.png").then_some((640, 360)))
    }
    fn set_output_muted(&self, muted: bool) -> Result<()> {
        if self.reject && muted {
            return Err("no output switch".into());
        }
        self.flags.lock().unwrap().push(muted);
        Ok(())
    }
}
fn setup(reject: bool) -> (Runtime, Arc<Output>) {
    let host = Arc::new(Output {
        reject,
        ..Output::default()
    });
    let script=b"[keyconfig role=15 keys=118][keyconfig role=16 keys=1][avoid file=privacy windowbutton=0][wait time=60][var name=past data=1][stop]";
    let game = Resources::from_memory([("main.iet", script.to_vec())]).unwrap();
    let mut r = Runtime::new(
        Arc::new(game),
        Some(Arc::new(SaveStore::memory())),
        host.clone(),
        Options::default(),
    )
    .unwrap();
    r.boot("main").unwrap();
    r.tick(10).unwrap();
    (r, host)
}
fn open(r: &mut Runtime) -> Result<()> {
    r.input(Input::Key {
        code: 118,
        down: true,
    })?;
    r.tick(5)
}
#[test]
fn cover_owns_the_release_and_preserves_the_deadline() {
    let (mut r, host) = setup(false);
    assert!(host.flags.lock().unwrap().is_empty());
    open(&mut r).unwrap();
    assert_eq!(r.variable("s.status.avoid").as_deref(), Some("1"));
    assert_eq!(
        r.frame().layers.last().unwrap().source,
        Source::Image("privacy.png".into())
    );
    assert!(r.save_to_memory().is_err());
    r.tick(100).unwrap();
    assert_eq!(r.execution_state().deadline_ms, Some(70));
    assert_eq!(r.status(), Status::Waiting);
    r.input(Input::Down {
        id: 0,
        x: 5.,
        y: 8.,
    })
    .unwrap();
    r.input(Input::Up {
        id: 0,
        x: 5.,
        y: 8.,
    })
    .unwrap();
    r.tick(10).unwrap();
    assert!(r.frame().layers.is_empty());
    assert!(r.variable("past").is_none());
    assert_eq!(*host.flags.lock().unwrap(), [true, false]);
    r.tick(1).unwrap();
    assert_eq!(r.status(), Status::Stopped);
}
#[test]
fn config_survives_native_archive_and_teardown_releases_mute() {
    let (mut r, host) = setup(false);
    let mut archive = decode_bow_archive(&r.save_to_memory().unwrap(), "BOWS").unwrap();
    archive
        .sections
        .retain(|s| s.tag != u32::from_le_bytes(*b"SR01"));
    r.run_lua("reset", b"engine:tag{'avoid'}").unwrap();
    r.load_from_memory(&encode_bow_archive(&archive).unwrap())
        .unwrap();
    open(&mut r).unwrap();
    assert_eq!(r.frame().layers.len(), 1);
    drop(r);
    assert_eq!(*host.flags.lock().unwrap(), [true, false]);
}
#[test]
fn setup_failure_does_not_leave_a_silent_or_obscured_session() {
    let (mut r, host) = setup(true);
    let before = r.variable("s.status.avoid");
    assert!(open(&mut r).is_err());
    assert_eq!(r.variable("s.status.avoid"), before);
    assert!(r.frame().layers.is_empty());
    assert!(host.flags.lock().unwrap().is_empty());
    r.tick(70).unwrap();
    assert_eq!(r.status(), Status::Stopped);
}
