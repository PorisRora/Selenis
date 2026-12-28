// SPDX-License-Identifier: GPL-3.0-or-later
//! The host keeps effects, resources and presentation outside Lua state.
//! Host callbacks are synchronous. No subsystem lock is held while entering Lua.
use crate::{
    audio::MediaHost,
    image::Images,
    model::{Actors, Provider, PLAYER_VERSION},
    text::{Fonts, Raster},
};
use selenis_content::{Resources, SaveDataPath};
use selenis_runtime::{Arg, Bitmap, Dialog, Emote, Host, Media, Playback, Result, Text};
use std::{
    collections::VecDeque,
    path::PathBuf,
    sync::{
        atomic::{AtomicU64, Ordering},
        Arc, Mutex, MutexGuard,
    },
};

#[derive(Clone)]
pub enum Motion {
    Disabled,
    Deferred,
    Enabled(Arc<Provider>),
}
pub struct HostOptions {
    pub motion: Motion,
    pub font: Option<PathBuf>,
    pub image_bytes: usize,
    pub path: Option<SaveDataPath>,
    pub verbose: bool,
    pub pc_touch: bool,
}
impl Default for HostOptions {
    fn default() -> Self {
        Self {
            motion: Motion::Disabled,
            font: None,
            image_bytes: 256 << 20,
            path: None,
            verbose: false,
            pc_touch: false,
        }
    }
}

#[derive(Clone)]
pub struct Prompt {
    pub ticket: u64,
    pub dialog: Dialog,
}
#[derive(Default)]
struct Services {
    prompt: Option<Prompt>,
    title: String,
    clipboard: Option<String>,
    logs: VecDeque<(i32, String)>,
}
#[derive(Default, Clone)]
pub(crate) enum Capture {
    #[default]
    Empty,
    Software(Arc<Bitmap>),
    #[cfg(any(target_os = "android", feature = "gles"))]
    Gl(crate::gpu::ReadTarget),
}
pub struct EngineHost {
    images: Mutex<Images>,
    fonts: Mutex<Fonts>,
    atlas_epoch: AtomicU64,
    actors: Option<Mutex<Actors>>,
    version: &'static str,
    pub media: Arc<MediaHost>,
    #[cfg(target_os = "android")]
    pub(crate) movies: crate::movie_state::Movies,
    #[cfg(any(target_os = "android", feature = "gles"))]
    pub(crate) resources: Arc<Resources>,
    path: Option<SaveDataPath>,
    verbose: bool,
    pc_touch: bool,
    services: Mutex<Services>,
    last: Mutex<Capture>,
}
fn lock<T>(m: &Mutex<T>) -> Result<MutexGuard<'_, T>> {
    m.lock().map_err(|_| "host state unavailable".into())
}
impl EngineHost {
    pub fn new(resources: Arc<Resources>, options: HostOptions) -> Self {
        let (actors, version) = match options.motion {
            Motion::Enabled(lib) => (
                Some(Mutex::new(Actors::new(lib, resources.clone()))),
                PLAYER_VERSION,
            ),
            Motion::Disabled => (None, ""),
            Motion::Deferred => (None, "deferred"),
        };
        Self {
            images: Mutex::new(Images::new(resources.clone(), options.image_bytes)),
            fonts: Mutex::new(Fonts::new(resources.clone(), options.font)),
            atlas_epoch: AtomicU64::new(0),
            actors,
            version,
            media: Arc::new(MediaHost::new(resources.clone())),
            #[cfg(target_os = "android")]
            movies: Default::default(),
            #[cfg(any(target_os = "android", feature = "gles"))]
            resources,
            path: options.path,
            verbose: options.verbose,
            pc_touch: options.pc_touch,
            services: Mutex::default(),
            last: Mutex::default(),
        }
    }
    pub fn actors(&self) -> Result<MutexGuard<'_, Actors>> {
        lock(self.actors.as_ref().ok_or("E-mote provider unavailable")?)
    }
    pub fn prompt(&self) -> Result<Option<Prompt>> {
        Ok(lock(&self.services)?.prompt.clone())
    }
    pub fn retry_text(&self, ticket: u64, text: String) -> Result<()> {
        let mut s = lock(&self.services)?;
        let p = s
            .prompt
            .as_mut()
            .filter(|p| p.ticket == ticket)
            .ok_or("stale dialog")?;
        p.dialog.initial = text;
        Ok(())
    }
    pub fn title(&self) -> Result<String> {
        Ok(lock(&self.services)?.title.clone())
    }
    pub fn take_clipboard(&self) -> Result<Option<String>> {
        Ok(lock(&self.services)?.clipboard.take())
    }
    pub fn drain_log(&self) -> Result<Vec<(i32, String)>> {
        Ok(lock(&self.services)?.logs.drain(..).collect())
    }
    pub(crate) fn image(&self, key: &str, mask: bool) -> Result<Arc<Bitmap>> {
        lock(&self.images)?
            .get(key, mask)?
            .ok_or_else(|| format!("missing image {key}"))
    }
    pub(crate) fn atlas_epoch(&self) -> u64 {
        self.atlas_epoch.load(Ordering::Acquire)
    }
    pub(crate) fn text(&self, run: &Text) -> Result<Raster> {
        lock(&self.fonts)?.raster(run)
    }
    /// Advisory. Skip contention and never enter the VM with a cache lock.
    pub(crate) fn reclaim_images(
        &self,
        runtime: &selenis_runtime::Runtime,
        now: std::time::Instant,
        paused: bool,
    ) -> bool {
        if !self
            .images
            .try_lock()
            .is_ok_and(|cache| cache.needs_trim(paused))
        {
            return false;
        }
        let Some(keys) = runtime.retained_image_keys() else {
            return false;
        };
        self.images
            .try_lock()
            .is_ok_and(|mut cache| cache.reclaim(now, &keys, paused) > 0)
    }
    pub fn image_stats(&self) -> Result<(usize, u64, u64)> {
        let images = lock(&self.images)?;
        let (hits, decodes) = images.stats();
        Ok((images.retained_bytes(), hits, decodes))
    }
    pub(crate) fn finish_actor_step(&self, committed: bool) {
        if let Some(a) = &self.actors {
            if let Ok(mut a) = a.lock() {
                a.finish_step(committed)
            }
        }
    }
    pub(crate) fn discard_actor_relay(&self) {
        if let Some(a) = &self.actors {
            if let Ok(mut a) = a.lock() {
                a.discard_relay()
            }
        }
    }
    pub fn trim(&self) -> Result<()> {
        self.discard_actor_relay();
        lock(&self.images)?.clear();
        lock(&self.fonts)?.clear();
        Ok(())
    }
    pub(crate) fn publish(&self, target: Capture) -> Result<()> {
        *lock(&self.last)? = target;
        Ok(())
    }
    #[cfg(target_os = "android")]
    pub(crate) fn bind_actor_surface(&self, context: usize) -> Result<()> {
        if let Some(a) = &self.actors {
            lock(a)?.bind_surface(context)?;
        }
        Ok(())
    }
    pub fn detach_graphics(&self) -> Result<()> {
        self.publish(Capture::Empty)?;
        if let Some(a) = &self.actors {
            lock(a)?.release_gl()?
        }
        Ok(())
    }
}
impl Host for EngineHost {
    fn log(&self, level: i32, text: &str) {
        if !self.verbose && level <= 0 {
            return;
        }
        let mut end = text.len().min(2048);
        while !text.is_char_boundary(end) {
            end -= 1
        }
        let line = &text[..end];
        #[cfg(target_os = "android")]
        crate::android::log(if level > 0 { 5 } else { 4 }, line);
        #[cfg(not(target_os = "android"))]
        if self.verbose {
            eprintln!("[{level}] {line}")
        }
        if let Ok(mut s) = self.services.lock() {
            if s.logs.len() >= 128 {
                s.logs.pop_front();
            }
            s.logs.push_back((level, line.to_owned()));
        }
    }
    fn pc_touch_compat(&self) -> bool {
        self.pc_touch
    }
    fn save_path(&self) -> Option<SaveDataPath> {
        self.path.clone()
    }
    fn prefetch_surface(&self, path: Option<&str>) {
        if let Ok(mut images) = self.images.try_lock() {
            images.prefetch(path);
        }
    }
    fn prefetch_restore(
        &self,
        paths: &std::collections::BTreeSet<Arc<str>>,
    ) -> Option<selenis_runtime::RestorePrefetch<'_>> {
        let ticket = self.images.try_lock().ok()?.prepare_restore(paths)?;
        Some(selenis_runtime::RestorePrefetch::new(move || {
            if let Ok(mut images) = self.images.lock() {
                images.end_restore(&ticket);
            }
        }))
    }
    fn prefetch_pending(&self, path: &str) -> bool {
        match self.images.try_lock() {
            Ok(mut images) => images.prefetch_pending(path),
            Err(std::sync::TryLockError::WouldBlock) => true,
            // Let the ordinary access report a poisoned cache.
            Err(std::sync::TryLockError::Poisoned(_)) => false,
        }
    }
    fn image_size(&self, file: &str) -> Result<Option<(u32, u32)>> {
        Ok(self.image_pixels(file)?.map(|b| (b.width, b.height)))
    }
    fn image_pixels(&self, file: &str) -> Result<Option<Arc<Bitmap>>> {
        lock(&self.images)?.get(file, false)
    }
    fn decode_saved_png(&self, bytes: &[u8]) -> Result<Arc<Bitmap>> {
        crate::image::decode(bytes)
    }
    fn screenshot(&self) -> Result<Option<Arc<Bitmap>>> {
        let target = lock(&self.last)?.clone();
        match target {
            Capture::Empty => Ok(None),
            Capture::Software(b) => Ok(Some(b)),
            #[cfg(any(target_os = "android", feature = "gles"))]
            Capture::Gl(g) => g.read().map(Some),
        }
    }
    fn install_font_atlas(&self, atlas: Option<Arc<selenis_runtime::FontAtlas>>) -> Result<()> {
        let mut fonts = lock(&self.fonts)?;
        let changed = match (&fonts.atlas, &atlas) {
            (None, None) => false,
            (Some(a), Some(b)) => !Arc::ptr_eq(a, b),
            _ => true,
        };
        if changed {
            fonts.atlas = atlas;
            self.atlas_epoch.fetch_add(1, Ordering::Release);
        }
        Ok(())
    }
    fn font_names(&self) -> Vec<String> {
        self.fonts.lock().map(|f| f.names()).unwrap_or_default()
    }
    fn measure(&self, t: &Text) -> Option<(f32, f32)> {
        match self.text(t) {
            Ok(run) => Some(run.advance),
            Err(e) => {
                self.log(1, &e);
                None
            }
        }
    }
    fn set_output_muted(&self, muted: bool) -> Result<()> {
        self.media.set_output_muted(muted)
    }
    fn media_restore(&self) -> Option<Box<dyn selenis_runtime::MediaRestore>> {
        Some(self.media.restore_bank())
    }
    fn video_still(&self, id: &str) -> Option<Arc<Bitmap>> {
        self.media.video_still(id)
    }
    fn retire_music(&self, primary_fade: Option<u32>) -> Result<()> {
        self.media.retire_music(primary_fade)
    }
    fn media(&self, command: &Media) -> Result<()> {
        #[cfg(target_os = "android")]
        let result = self
            .movies
            .request(&self.resources, command, |c| self.media.media(c));
        #[cfg(not(target_os = "android"))]
        let result = self.media.media(command);
        result
    }
    fn playback(&self, id: &str) -> Playback {
        #[cfg(target_os = "android")]
        if id == "video" {
            if let Some(p) = self.movies.playback() {
                return p;
            }
        }
        self.media.playback(id)
    }
    fn poll_media(&self, ids: &mut dyn Iterator<Item = &str>, out: &mut Vec<Playback>) {
        #[cfg(target_os = "android")]
        let fullscreen = self.movies.playback();
        #[cfg(not(target_os = "android"))]
        let fullscreen = None;
        self.media.statuses(ids, out, fullscreen);
    }
    fn emote_version(&self) -> &str {
        self.version
    }
    fn create_emote(&self, e: &Emote) -> Result<()> {
        self.actors()?.create(e)
    }
    fn emote_call(&self, id: u64, method: &str, args: &[Arg]) -> Result<Vec<Arg>> {
        self.actors()?.call(id, method, args)
    }
    fn capture_emote(&self, id: u64) -> Result<Vec<u8>> {
        self.actors()?.capture(id)
    }
    fn restore_emote(&self, id: u64, bytes: &[u8]) -> Result<()> {
        self.actors()?.restore(id, bytes)
    }
    fn checkpoint_emote(&self, id: u64) -> Result<Vec<u8>> {
        self.actors()?.checkpoint(id)
    }
    fn rollback_emote(&self, id: u64, checkpoint: &[u8]) -> Result<()> {
        self.actors()?.rollback(id, checkpoint)
    }
    fn drop_emote(&self, id: u64) {
        if let Ok(mut actors) = self.actors() {
            actors.remove(id);
        }
    }
    fn begin_dialog(&self, ticket: u64, dialog: &Dialog) -> Result<Option<(i32, String)>> {
        let mut s = lock(&self.services)?;
        if s.prompt.is_some() {
            return Err("nested dialog".into());
        }
        s.prompt = Some(Prompt {
            ticket,
            dialog: dialog.clone(),
        });
        Ok(None)
    }
    fn cancel_dialog(&self, ticket: u64) {
        if let Ok(mut s) = self.services.lock() {
            if s.prompt.as_ref().is_some_and(|p| p.ticket == ticket) {
                s.prompt = None;
            }
        }
    }
    fn clipboard(&self, text: &str) -> Result<()> {
        if text.len() > 1 << 20 {
            return Err("clipboard too large".into());
        }
        lock(&self.services)?.clipboard = Some(text.into());
        Ok(())
    }
    fn window_title(&self, text: &str) -> Result<()> {
        if text.len() > 4096 {
            return Err("window title too long".into());
        }
        lock(&self.services)?.title = text.into();
        Ok(())
    }
}
