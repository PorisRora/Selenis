// SPDX-License-Identifier: GPL-3.0-or-later
//! Android system boundary. Handles are scoped to one render thread and
//! allocated monotonically. No Java long ever becomes a Rust object pointer.
mod import;
mod launch;
pub(crate) mod movie;
mod window;

use crate::{
    android_input::TouchSequence,
    audio::device::Device,
    runtime::{Host, Input, Result, Status},
    session::{Response, Session},
};
use jni::{
    objects::{JByteArray, JClass, JIntArray, JObject, JObjectArray, JValue},
    sys::{jboolean, jbyteArray, jfloat, jint, jlong},
    JNIEnv,
};
use std::{
    cell::RefCell,
    collections::HashMap,
    ffi::{c_char, CString},
    panic::{catch_unwind, AssertUnwindSafe},
    ptr::null_mut,
    sync::atomic::{AtomicI64, Ordering},
    time::Instant,
};
pub(crate) use window::owns_graphics_context;
use window::Window;

#[link(name = "log")]
unsafe extern "C" {
    fn __android_log_write(priority: i32, tag: *const c_char, text: *const c_char) -> i32;
}
pub(crate) fn log(priority: i32, line: &str) {
    if let Ok(text) = CString::new(line) {
        // SAFETY: constant tag, data retained until Android copies it.
        unsafe {
            __android_log_write(priority, c"Selenis".as_ptr(), text.as_ptr());
        }
    }
}
fn err(e: impl std::fmt::Display) -> String {
    e.to_string()
}
fn guard<'a, T>(
    env: &mut JNIEnv<'a>,
    failure: T,
    f: impl FnOnce(&mut JNIEnv<'a>) -> Result<T>,
) -> T {
    let msg = match catch_unwind(AssertUnwindSafe(|| f(env))) {
        Ok(Ok(v)) => return v,
        Ok(Err(e)) => e,
        Err(_) => "unexpected native failure".into(),
    };
    log(6, &msg);
    if matches!(env.exception_check(), Ok(false)) {
        let _ = env.throw_new("java/lang/IllegalStateException", msg);
    }
    failure
}

static NEXT: AtomicI64 = AtomicI64::new(1);
thread_local! {static PLAYERS:RefCell<HashMap<i64,Player>>=RefCell::default();}
struct Player {
    session: Session,
    window: Option<Window>,
    audio: Device,
    touches: TouchSequence,
    epoch: Instant,
    prompt: Option<u64>,
    movie: (i64, bool),
    needs_redraw: bool,
    exiting: bool,
    rendered: u64,
}
impl Player {
    fn new(session: Session) -> Self {
        let audio = Device::new(session.host.media.clone());
        Self {
            session,
            audio,
            touches: TouchSequence::default(),
            window: None,
            epoch: Instant::now(),
            prompt: None,
            movie: (0, false),
            needs_redraw: false,
            exiting: false,
            rendered: 0,
        }
    }
    fn sync_movie(
        &mut self,
        env: &mut JNIEnv<'_>,
        view: &JObject<'_>,
        closing: bool,
    ) -> Result<()> {
        self.session.host.movies.sync(
            env,
            view,
            &mut self.movie,
            self.session.entered() && self.window.is_some(),
            closing,
        )
    }
    fn close_surface(&mut self) {
        if let Some(mut window) = self.window.take() {
            window.close(&self.session.host);
        }
    }
    fn surface(&mut self, env: &mut JNIEnv<'_>, obj: &JObject<'_>) -> Result<()> {
        self.close_surface();
        self.session.reset_clock();
        self.touches.reset();
        self.session.input(Input::Cancel)?;
        if !obj.is_null() {
            self.window = Some(Window::new(
                env,
                obj,
                [self.session.width, self.session.height],
                self.session.side_cut,
            )?);
            self.needs_redraw |= self.rendered != 0;
        }
        Ok(())
    }
    fn frame(&mut self, env: &mut JNIEnv<'_>, view: &JObject<'_>) -> Result<bool> {
        if self.exiting || !self.session.entered() {
            return Ok(false);
        }
        let Some(window) = self.window.as_mut() else {
            return Ok(false);
        };
        if !window.prepare(self.session.side_cut, &self.session.host)? {
            self.session.reset_clock();
            self.needs_redraw |= self.rendered != 0;
            return Ok(false);
        }
        self.audio.ensure();
        let frame = if self.needs_redraw {
            self.session.reset_clock();
            self.session.runtime.frame()
        } else {
            self.session
                .tick_at(self.epoch.elapsed().as_millis() as u64)?
        };
        if self.session.runtime.status() == Status::Quit {
            self.session.runtime.flush()?;
            self.exiting = true;
            self.audio.stop();
            env.call_method(view, "onNativeExitRequested", "()V", &[])
                .map_err(err)?;
            return Ok(false);
        }
        let shown = window.present(&self.session.host, &frame)?;
        if shown && !self.needs_redraw {
            self.session.after_present();
        }
        self.needs_redraw = !shown;
        self.rendered += u64::from(shown);
        self.sync_movie(env, view, false)?;
        if let Some(p) = self.session.host.prompt()? {
            if self.prompt != Some(p.ticket) {
                self.touches.reset();
                let d = &p.dialog;
                let title = env.byte_array_from_slice(d.title.as_bytes()).map_err(err)?;
                let msg = env
                    .byte_array_from_slice(if d.edit {
                        d.initial.as_bytes()
                    } else {
                        d.message.as_bytes()
                    })
                    .map_err(err)?;
                env.call_method(
                    view,
                    "presentDialog",
                    "(J[B[BZZI)V",
                    &[
                        JValue::Long(p.ticket as i64),
                        JValue::Object(&title),
                        JValue::Object(&msg),
                        JValue::Bool((d.buttons.len() >= 2) as u8),
                        JValue::Bool(d.edit as u8),
                        JValue::Int(d.max_chars as i32),
                    ],
                )
                .map_err(err)?;
                self.prompt = Some(p.ticket);
            }
        } else {
            self.prompt = None
        }
        Ok(shown)
    }
    fn touch(&mut self, action: i32, id: i32, x: f32, y: f32) -> Result<()> {
        let Some(win) = &self.window else {
            return Ok(());
        };
        if self.prompt.is_some() {
            return Ok(());
        }
        let Some(input) =
            self.touches
                .translate(action, id, win.view().and_then(|v| v.map(x, y)))?
        else {
            return Ok(());
        };
        self.session
            .input_at(input, self.epoch.elapsed().as_millis() as u64)
    }
    fn debug(&self) -> Result<String> {
        let (version, renderer) = self
            .window
            .as_ref()
            .map(|w| w.identity())
            .unwrap_or_default();
        let (file, block) = self.session.runtime.position();
        let frame = self.session.runtime.frame();
        let state = match self.session.host.emote_version() {
            "" => "disabled",
            "deferred" => "deferred",
            _ => "loaded",
        };
        let emote = if state == "loaded" { "on" } else { "off" };
        let audio = if self.audio.active() { "on" } else { "off" };
        let (cached, hits, decodes) = self.session.host.image_stats()?;
        Ok(format!("Selenis Rust {}   GLES {version}\n{renderer}\nSerica {state}   E-mote {emote}   AAudio {audio}\n{}×{}   PFS {}   frame {}\n{file}  #{block}   {:?}\nImages {} MiB   hits {hits}   decode {decodes}",
            env!("CARGO_PKG_VERSION"),frame.width,frame.height,self.session.packs,frame.number,self.session.runtime.status(),cached>>20))
    }
}
impl Drop for Player {
    fn drop(&mut self) {
        self.audio.stop();
        self.close_surface();
        if let Err(e) = self.session.shutdown() {
            log(5, &format!("shutdown: {e}"))
        }
    }
}
fn access<T>(id: jlong, f: impl FnOnce(&mut Player) -> Result<T>) -> Result<T> {
    PLAYERS.with(|cell| {
        let mut players = cell
            .try_borrow_mut()
            .map_err(|_| "native session is busy")?;
        let player = players
            .get_mut(&id)
            .ok_or("invalid or retired session on this thread")?;
        f(player)
    })
}

#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_nativeSetSericaPath(
    mut env: JNIEnv<'_>,
    class: JClass<'_>,
    path: JByteArray<'_>,
) -> jboolean {
    // This setter has a boolean rejection contract, including callback errors.
    match catch_unwind(AssertUnwindSafe(|| {
        launch::set_path(&mut env, &class, &path)
    })) {
        Ok(Ok(true)) => 1,
        _ => {
            if env.exception_check().unwrap_or(false) {
                let _ = env.exception_clear();
            }
            0
        }
    }
}
#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_nativeInspect(
    mut env: JNIEnv<'_>,
    _: JClass<'_>,
    root: JByteArray<'_>,
    names: JObjectArray<'_>,
    fds: JIntArray<'_>,
) -> jbyteArray {
    guard(&mut env, null_mut(), |env| {
        let result = launch::mount(env, &root, &names, &fds).and_then(|g| g.inspect().map_err(err));
        let report = match result {
            Ok(report) => report,
            Err(e) => {
                if env.exception_check().map_err(err)? {
                    return Ok(null_mut());
                }
                selenis_content::GameInspection {
                    detail: e.chars().filter(|c| !c.is_control()).take(256).collect(),
                    ..Default::default()
                }
            }
        };
        Ok(env
            .byte_array_from_slice(report.json().as_bytes())
            .map_err(err)?
            .into_raw())
    })
}
#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_nativeCreate(
    mut env: JNIEnv<'_>,
    view: JObject<'_>,
    root: JByteArray<'_>,
    store: JByteArray<'_>,
    allow: jboolean,
    names: JObjectArray<'_>,
    fds: JIntArray<'_>,
) -> jlong {
    guard(&mut env, 0, |env| {
        let game = launch::mount(env, &root, &names, &fds)?;
        let session = launch::create(env, &view, game, &store, allow != 0)?;
        let id = NEXT
            .try_update(Ordering::Relaxed, Ordering::Relaxed, |n| n.checked_add(1))
            .map_err(|_| "no more player ids")?;
        PLAYERS.with(|cell| {
            cell.try_borrow_mut()
                .map(|mut players| players.insert(id, Player::new(session)))
                .map_err(err)
        })?;
        Ok(id)
    })
}
#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_nativeSurface(
    mut env: JNIEnv<'_>,
    _: JObject<'_>,
    id: jlong,
    surface: JObject<'_>,
) {
    guard(&mut env, (), |env| access(id, |p| p.surface(env, &surface)))
}
#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_nativeForeground(
    mut env: JNIEnv<'_>,
    view: JObject<'_>,
    id: jlong,
    active: jboolean,
) {
    guard(&mut env, (), |env| {
        access(id, |p| {
            if active == 0 {
                p.touches.reset();
                p.audio.stop()
            }
            p.session.foreground(active != 0)?;
            p.sync_movie(env, &view, false)
        })
    })
}
#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_nativeFrame(
    mut env: JNIEnv<'_>,
    view: JObject<'_>,
    id: jlong,
) -> jboolean {
    guard(&mut env, 0, |env| {
        access(id, |p| p.frame(env, &view).map(u8::from))
    })
}
#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_nativeDebugInfo(
    mut env: JNIEnv<'_>,
    _: JObject<'_>,
    id: jlong,
) -> jbyteArray {
    guard(&mut env, null_mut(), |env| {
        let info = access(id, |p| p.debug())?;
        Ok(env
            .byte_array_from_slice(info.as_bytes())
            .map_err(err)?
            .into_raw())
    })
}
#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_nativeTouch(
    mut env: JNIEnv<'_>,
    _: JObject<'_>,
    id: jlong,
    action: jint,
    finger: jint,
    x: jfloat,
    y: jfloat,
) {
    guard(&mut env, (), |_| {
        access(id, |p| p.touch(action, finger, x, y))
    })
}
#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_nativeKey(
    mut env: JNIEnv<'_>,
    _: JObject<'_>,
    id: jlong,
    code: jint,
    down: jboolean,
) {
    guard(&mut env, (), |_| {
        access(id, |p| {
            p.session.input(Input::Key {
                code,
                down: down != 0,
            })
        })
    })
}
#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_nativeDialog(
    mut env: JNIEnv<'_>,
    _: JObject<'_>,
    id: jlong,
    ticket: jlong,
    ok: jboolean,
    text: JByteArray<'_>,
) {
    guard(&mut env, (), |env| {
        access(id, |p| {
            if ticket <= 0 || p.prompt != Some(ticket as u64) {
                return Ok(());
            }
            let value = if ok != 0 {
                launch::string(env, &text, 65536)?
            } else {
                String::new()
            };
            match p.session.respond(ticket as u64, ok != 0, &value)? {
                Response::Completed | Response::Retry => p.prompt = None,
                Response::Stale => {}
            }
            Ok(())
        })
    })
}
#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_SelenisPlayerActivity_nativeDestroy(
    mut env: JNIEnv<'_>,
    view: JObject<'_>,
    id: jlong,
) {
    guard(&mut env, (), |env| {
        let retired = PLAYERS.with(|registry| {
            registry
                .try_borrow_mut()
                .map(|mut p| p.remove(&id))
                .map_err(err)
        })?;
        if let Some(mut retired) = retired {
            retired.sync_movie(env, &view, true)?
        }
        Ok(())
    })
}
