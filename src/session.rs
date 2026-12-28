// SPDX-License-Identifier: GPL-3.0-or-later
//! A single owner drives scripts, input, media and scene publication. Neither
//! redraw nor surface restoration advances the animation or script clocks.
use crate::{
    host::{EngineHost, HostOptions},
    paint::Software,
};
use selenis_content::{EngineCharset, PackagedGame, SaveStore};
use selenis_runtime::{Bitmap, Dialog, Frame, Host, Input, Options, Result, Runtime, Status};
use std::{
    cell::Cell,
    rc::Rc,
    sync::Arc,
    time::{Duration, Instant},
};

pub struct Session {
    pub runtime: Runtime,
    pub host: Arc<EngineHost>,
    pub width: u32,
    pub height: u32,
    pub side_cut: bool,
    pub packs: usize,
    charset: EngineCharset,
    foreground: bool,
    clock: Option<u64>,
    image_check: Cell<Option<Instant>>,
    _thread: std::marker::PhantomData<Rc<()>>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Response {
    Completed,
    Retry,
    Stale,
}

impl Session {
    /// Mounts must be read-only. Persistence is scoped to the supplied Store.
    pub fn start(
        game: PackagedGame,
        store: Option<Arc<SaveStore>>,
        options: HostOptions,
        platform: &str,
    ) -> Result<Self> {
        let d = &game.display;
        if !d.side_picture.is_empty() || d.power_saving != 0 || d.no_save {
            return Err("unsupported host setting in system.ini".into());
        }
        let (width, height) = (d.width as u32, d.height as u32);
        let charset = d.script_charset;
        let opts = Options {
            width,
            height,
            charset,
            section: game.section,
            platform: platform.into(),
            allow_script_pointer_warp: !platform.eq_ignore_ascii_case("android"),
            ..Default::default()
        };
        let host = Arc::new(EngineHost::new(game.resources.clone(), options));
        let mut runtime = Runtime::new(game.resources, store, host.clone(), opts)?;
        runtime.boot(&game.boot)?;
        Ok(Self {
            runtime,
            host,
            width,
            height,
            charset,
            side_cut: d.side_cut,
            packs: game.packs.len(),
            foreground: true,
            clock: None,
            image_check: Cell::new(None),
            _thread: Default::default(),
        })
    }
    pub fn input(&mut self, input: Input) -> Result<()> {
        self.runtime.input(input)
    }
    #[cfg(target_os = "android")]
    pub(crate) fn input_at(&mut self, input: Input, now: u64) -> Result<()> {
        let gap = now.saturating_sub(self.clock.unwrap_or(now)).min(1000);
        self.runtime.input_after(input, gap as u32)
    }
    pub fn foreground(&mut self, enabled: bool) -> Result<()> {
        if enabled != self.foreground {
            if !enabled {
                self.host.discard_actor_relay();
                self.input(Input::Cancel)?;
            }
            self.input(Input::Focus(enabled))?;
            self.host.media.pause_all(!enabled);
            self.foreground = enabled;
            self.reset_clock();
            if !enabled {
                self.host
                    .reclaim_images(&self.runtime, Instant::now(), true);
            }
            self.image_check.set(None);
        }
        Ok(())
    }
    pub fn reset_clock(&mut self) {
        self.clock = None
    }
    pub fn entered(&self) -> bool {
        self.foreground
    }
    pub fn respond(&mut self, ticket: u64, ok: bool, text: &str) -> Result<Response> {
        let Some(p) = self.host.prompt()?.filter(|p| p.ticket == ticket) else {
            return Ok(Response::Stale);
        };
        if ok
            && p.dialog.edit
            && (text.len() > Dialog::MAX_INPUT_BYTES || self.charset.encode(text).is_err())
        {
            self.host.retry_text(ticket, text.into())?;
            return Ok(Response::Retry);
        }
        self.runtime
            .finish_dialog(ticket, if ok { 0 } else { -1 }, if ok { text } else { "" })?;
        self.host.cancel_dialog(ticket);
        Ok(Response::Completed)
    }
    /// A clock sample is in absolute monotonic milliseconds. Clamp only the
    /// simulation step, never the externally observed clock.
    pub fn tick_at(&mut self, now: u64) -> Result<Frame> {
        if !self.foreground {
            return Ok(self.runtime.frame());
        }
        let dt = now
            .checked_sub(self.clock.unwrap_or(now))
            .ok_or("nonmonotonic clock")?;
        self.clock = Some(now);
        self.step(dt.min(1000) as u32)
    }
    pub fn step(&mut self, dt: u32) -> Result<Frame> {
        if self.foreground && self.runtime.status() != Status::Quit {
            let delta = dt.min(1000);
            let result = self.host.media.tick_report(delta).and_then(|failures| {
                for failure in failures {
                    if let Some(channel) = failure.channel.as_deref() {
                        self.runtime.abort_media(channel);
                    }
                    self.host.log(
                        1,
                        &format!("Stopped unreadable media stream: {}", failure.error),
                    );
                }
                self.runtime.tick(delta)
            });
            self.host
                .finish_actor_step(result.is_ok() && self.runtime.status() != Status::Quit);
            result?;
        }
        Ok(self.runtime.frame())
    }
    /// Run only after successful presentation. This clock is unrelated to
    /// game time and cannot advance animation, Lua, audio or a pending load.
    pub fn after_present(&self) {
        let now = Instant::now();
        if !self.foreground || self.image_check.get().is_some_and(|next| next > now) {
            return;
        }
        let released = self.host.reclaim_images(&self.runtime, now, false);
        let delay = if released {
            Duration::from_millis(125)
        } else {
            Duration::from_secs(2)
        };
        self.image_check.set(now.checked_add(delay));
    }
    pub fn render_cpu(&self, sw: &mut Software) -> Result<Arc<Bitmap>> {
        let bitmap = sw.draw(&self.host, &self.runtime.frame())?;
        self.after_present();
        Ok(bitmap)
    }
    pub fn shutdown(&mut self) -> Result<()> {
        self.foreground(false)?;
        self.host.media.shutdown();
        self.host.detach_graphics()?;
        self.runtime.flush()
    }
}

/// The same fitted rectangle projects the image and maps input. Bars remain
/// outside the logical stage. A touch outside is never clamped onto a button.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Viewport {
    pub left: i32,
    pub top: i32,
    pub width: i32,
    pub height: i32,
    stage: [u32; 2],
    pub screen: [i32; 2],
}
impl Viewport {
    pub fn new(stage: [u32; 2], screen: [i32; 2], side_cut: bool) -> Result<Self> {
        let [w, h] = stage;
        let [sx, sy] = screen;
        if w == 0
            || h == 0
            || w > 8192
            || h > 8192
            || sx <= 0
            || sy <= 0
            || sx > 32768
            || sy > 32768
        {
            return Err("invalid viewport".into());
        }
        let a = sx as f64 / w as f64;
        let b = sy as f64 / h as f64;
        let ratio = if side_cut { a.max(b) } else { a.min(b) };
        let width = (w as f64 * ratio).round().max(1.) as i32;
        let height = (h as f64 * ratio).round().max(1.) as i32;
        Ok(Self {
            left: (sx - width) / 2,
            top: (sy - height) / 2,
            width,
            height,
            stage,
            screen,
        })
    }
    pub fn map(&self, x: f32, y: f32) -> Option<[f32; 2]> {
        let u = (x - self.left as f32) / self.width as f32;
        let v = (y - self.top as f32) / self.height as f32;
        if (0.0..1.0).contains(&u) && (0.0..1.0).contains(&v) {
            Some([u * self.stage[0] as f32, v * self.stage[1] as f32])
        } else {
            None
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use selenis_content::Resources;
    fn boot_test_session(boot: &str, file: &str, script: &str) -> Session {
        let ini = format!("[WINDOWS]\nBOOT={boot}\nWIDTH=320\nHEIGHT=180\nCHARSET=SHIFT_JIS\n");
        let files =
            Resources::from_memory([("system.ini", ini.as_bytes()), (file, script.as_bytes())])
                .unwrap();
        let game = PackagedGame::from_resources(Arc::new(files), "ANDROID").unwrap();
        assert!(game.inspect().unwrap().can_launch);
        let mut session = Session::start(
            game,
            Some(Arc::new(SaveStore::memory())),
            HostOptions::default(),
            "android",
        )
        .unwrap();
        session.step(16).unwrap();
        session
    }

    #[test]
    fn boot_and_reset_agree_on_mixed_case_lua_and_implicit_iet() {
        for ext in ["Lua", "LUA", "lua"] {
            let path = format!("system/start.{ext}");
            let mut s = boot_test_session(
                &path,
                &path,
                r#"n=(n or 0)+1; engine:tag{"var",name="count",data=n}"#,
            );
            assert_eq!(s.runtime.variable("count").as_deref(), Some("1"));
            s.runtime
                .run_lua("check", br#"engine:tag{"reset"}"#)
                .unwrap();
            s.step(16).unwrap();
            assert_eq!(s.runtime.variable("count").as_deref(), Some("2"));
        }
        let mut s = boot_test_session("main", "main.iet", "[var name=ready data=1][stop]");
        assert_eq!(s.runtime.variable("ini.Boot").as_deref(), Some("main"));
        s.runtime
            .run_lua("check", br#"engine:tag{"reset"}"#)
            .unwrap();
        s.step(16).unwrap();
        assert_eq!(s.runtime.variable("ready").as_deref(), Some("1"));
    }

    #[test]
    fn dialog_byte_and_encoding_errors_retain_draft_ticket_and_original_value() {
        let mut s = boot_test_session(
            "main.iet",
            "main.iet",
            "[var name=answer data=old][dialog textfield=answer textfieldsize=6000 varname=ok][stop]",
        );
        let id = s.host.prompt().unwrap().unwrap().ticket;
        let oversized = "あ".repeat(5462);
        for draft in [oversized.as_str(), "春🌙"] {
            assert_eq!(s.respond(id, true, draft).unwrap(), Response::Retry);
            let p = s.host.prompt().unwrap().unwrap();
            assert_eq!(p.ticket, id);
            assert_eq!(p.dialog.initial, draft);
            assert_eq!(s.runtime.variable("answer").as_deref(), Some("old"));
        }
        let exact = "あ".repeat(5461) + "1";
        assert_eq!(exact.len(), Dialog::MAX_INPUT_BYTES);
        assert_eq!(s.respond(id, true, &exact).unwrap(), Response::Completed);
        assert_eq!(s.runtime.variable("answer"), Some(exact));
        assert_eq!(s.respond(id, true, "old").unwrap(), Response::Stale);

        s.runtime
            .run_lua(
                "ask",
                br#"engine:tag{"dialog",textfield="answer",varname="ok"}"#,
            )
            .unwrap();
        let new = s.host.prompt().unwrap().unwrap().ticket;
        let previous = s.runtime.variable("answer");
        assert_eq!(
            s.respond(new, false, &oversized).unwrap(),
            Response::Completed
        );
        assert_eq!(s.runtime.variable("answer"), previous);
        assert!(s.host.prompt().unwrap().is_none());
    }

    #[test]
    fn input_inverts_the_same_crop() {
        let v = Viewport::new([1920, 1080], [2400, 1080], false).unwrap();
        assert_eq!(v.left, 240);
        assert_eq!(v.map(240., 0.), Some([0., 0.]));
        assert!(v.map(239.9, 0.).is_none());
        assert!(v.map(f32::NAN, 1.).is_none());
        let u = Viewport::new([1920, 1080], [2400, 1080], true).unwrap();
        assert_eq!(u.top, -135);
        assert_eq!(u.map(1200., 540.), Some([960., 540.]));
    }
    #[test]
    fn pause_preserves_time_and_redraw_is_read_only() {
        let files = Resources::from_memory([
            (
                "system.ini",
                b"[ANDROID]\nBOOT=boot.lua\nWIDTH=320\nHEIGHT=180\nCHARSET=2\n".as_slice(),
            ),
            ("boot.lua", b"ready=true".as_slice()),
        ])
        .unwrap();
        let game = PackagedGame::from_resources(Arc::new(files), "ANDROID").unwrap();
        let mut s = Session::start(
            game,
            Some(Arc::new(SaveStore::memory())),
            HostOptions::default(),
            "android",
        )
        .unwrap();
        s.tick_at(50).unwrap();
        assert_eq!(s.tick_at(1550).unwrap().time_ms, 1000);
        assert!(s.tick_at(1400).is_err());
        s.foreground(false).unwrap();
        assert_eq!(s.tick_at(4000).unwrap().time_ms, 1000);
        s.foreground(true).unwrap();
        let prior = s.tick_at(8000).unwrap();
        let mut painter = Software::default();
        s.render_cpu(&mut painter).unwrap();
        assert_eq!(s.runtime.frame().number, prior.number);
        assert_eq!(s.tick_at(8016).unwrap().time_ms, 1016);
    }
}
