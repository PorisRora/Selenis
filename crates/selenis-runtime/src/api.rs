// SPDX-License-Identifier: GPL-3.0-or-later
//! The game thread owns the VM. Host calls are synchronous, on that thread, and
//! must not re-enter Runtime. Frames own every render input and can cross threads.
use selenis_content::EngineCharset;
use serde::{Deserialize, Serialize};
use std::sync::Arc;

pub type Result<T> = std::result::Result<T, String>;

#[derive(Clone, Debug)]
pub struct Options {
    pub width: u32,
    pub height: u32,
    pub charset: EngineCharset,
    pub section: String,
    pub platform: String,
    pub language: String,
    pub seed: u64,
    pub max_steps: usize,
    /// A physical mouse can move on script request. A touch contact cannot.
    pub allow_script_pointer_warp: bool,
}

impl Default for Options {
    fn default() -> Self {
        Self {
            width: 1280,
            height: 720,
            charset: EngineCharset::Utf8,
            section: String::new(),
            platform: if cfg!(target_os = "android") {
                "android"
            } else {
                "windows"
            }
            .into(),
            language: "ja".into(),
            seed: 5489,
            max_steps: 8192,
            allow_script_pointer_warp: true,
        }
    }
}

#[derive(Debug, Clone, Copy, Eq, PartialEq)]
pub enum Status {
    Idle,
    Running,
    Waiting,
    Stopped,
    Finished,
    Quit,
}

/// Read-only script diagnostics. No game variables, callback objects or paths
/// are copied. Times are absolute game time in milliseconds, not wall time.
#[derive(Debug, Serialize)]
pub struct ExecutionState {
    pub status_code: i32,
    pub wait: &'static str,
    pub deadline_ms: Option<u64>,
    pub call_depth: usize,
    pub queued: usize,
    pub next_command: Option<String>,
    pub deferred: usize,
    pub text_animating: bool,
    pub text_clearing: bool,
    pub transition: bool,
    pub tracks: usize,
    pub decision_keys: Vec<i32>,
}

/// Pointer/touch coordinates are in stage pixels. Keys use script virtual key codes.
#[derive(Debug, Clone, Copy)]
pub enum Input {
    Down {
        id: i32,
        x: f32,
        y: f32,
    },
    Move {
        id: i32,
        x: f32,
        y: f32,
    },
    Up {
        id: i32,
        x: f32,
        y: f32,
    },
    Key {
        code: i32,
        down: bool,
    },
    Wheel(i32),
    /// A pointer stream was aborted, including motion into a letterbox bar.
    /// Physical keys and queued key transitions retain their owners.
    CancelTouches,
    /// Discard all contact and key state, e.g. before replacing a Surface.
    Cancel,
    Focus(bool),
    Advance,
    Back,
}

#[derive(Debug, Clone)]
pub struct Frame {
    pub width: u32,
    pub height: u32,
    pub number: u64,
    pub time_ms: u64,
    pub revision: u64,
    /// Back to front. Unchanged elements are shared across frames.
    pub layers: Arc<[Arc<Draw>]>,
    pub transition: Option<Transition>,
}

#[derive(Debug, Clone)]
pub struct Transition {
    pub previous: Arc<[Arc<Draw>]>,
    pub progress: f32,
    pub rule: Option<Arc<str>>,
    pub vague: i32,
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Serialize, Deserialize)]
pub struct Rect {
    pub x: f32,
    pub y: f32,
    pub width: f32,
    pub height: f32,
}

#[derive(Debug, Clone, Copy, PartialEq, Serialize, Deserialize)]
pub struct Affine {
    pub a: f32,
    pub b: f32,
    pub c: f32,
    pub d: f32,
    pub tx: f32,
    pub ty: f32,
}
impl Default for Affine {
    fn default() -> Self {
        Self {
            a: 1.,
            b: 0.,
            c: 0.,
            d: 1.,
            tx: 0.,
            ty: 0.,
        }
    }
}
impl Affine {
    pub fn point(self, x: f32, y: f32) -> (f32, f32) {
        (
            self.a * x + self.c * y + self.tx,
            self.b * x + self.d * y + self.ty,
        )
    }
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Serialize, Deserialize)]
pub enum Blend {
    #[default]
    Normal,
    Add,
    Multiply,
    Screen,
    ColorKey(u32),
}

/// Constants and sampler lists retain script order, including repeated entries.
pub type ShaderParameters = Arc<[(String, Vec<f32>)]>;
pub type ShaderTextures = Arc<[(String, Arc<str>)]>;

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct Draw {
    pub id: Arc<str>,
    pub source: Source,
    /// x' = a*x + c*y + tx; y' = b*x + d*y + ty, top left origin.
    pub transform: Affine,
    pub bounds: Rect,
    pub crop: Option<Rect>,
    pub clip: Option<Rect>,
    pub opacity: f32,
    pub tint: u32, // RGB 0xRRGGBB
    pub blend: Blend,
    pub grayscale: bool,
    pub negative: bool,
    pub mask: Option<Arc<str>>,
    pub mask_step: i32,
    pub mask_vague: i32,
    /// Resource key resolved through the current layer-shader registry.
    #[serde(default)]
    pub shader: Option<Arc<str>>,
    #[serde(default)]
    pub shader_id: Option<Arc<str>>,
    #[serde(default)]
    pub shader_parameters: Option<ShaderParameters>,
    #[serde(default)]
    pub shader_textures: Option<ShaderTextures>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub enum Source {
    Solid(u32), // 0xRRGGBB
    Image(Arc<str>),
    Text(Arc<Text>),
    Emote(u64),
    Video(Arc<str>),
    Pixels(Arc<Bitmap>),
    /// Live frames retain the decoded snapshot. Only a scoped relative key is
    /// serialized, so displaying many slots cannot inflate the story archive.
    SavedImage(Arc<str>, #[serde(skip, default = "empty_slot")] Arc<Bitmap>),
    /// Composite the following count of draws on a transparent stage, then
    /// apply this command's opacity and effects once. The count includes
    /// nested group markers. Children keep their world-space hit geometry.
    Group(usize),
}

fn empty_slot() -> Arc<Bitmap> {
    Arc::new(Bitmap {
        width: 1,
        height: 1,
        rgba: Arc::from([0u8; 4]),
    })
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct Bitmap {
    pub width: u32,
    pub height: u32,
    pub rgba: Arc<[u8]>,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct Text {
    pub text: String,
    pub font: String,
    pub size: f32,
    pub color: u32, // RGB 0xRRGGBB
    pub bold: bool,
    pub italic: bool,
    pub vertical: bool,
    pub outline: f32,
    pub outline_color: u32,
    pub shadow: Option<(f32, f32, u32)>,
    pub pitch: f32,
    pub line_height: f32,
}

impl Default for Text {
    fn default() -> Self {
        Self {
            text: String::new(),
            font: String::new(),
            size: 24.,
            color: 0xffffff,
            bold: false,
            italic: false,
            vertical: false,
            outline: 0.,
            outline_color: 0,
            shadow: None,
            pitch: 0.,
            line_height: 0.,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub enum Media {
    Play {
        id: String,
        file: String,
        kind: MediaKind,
        looping: bool,
        volume: f32,
        pan: f32,
        fade_ms: u32,
        crossfade: bool,
        start_ms: u64,
    },
    Stop {
        id: String,
        fade_ms: u32,
    },
    Volume {
        id: String,
        volume: f32,
        fade_ms: u32,
    },
    Pan {
        id: String,
        pan: f32,
        fade_ms: u32,
    },
    Pause {
        id: String,
        paused: bool,
    },
    Seek {
        id: String,
        ms: u64,
    },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum MediaKind {
    Music,
    Sound,
    Voice,
    Video,
}

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct Playback {
    pub playing: bool,
    pub paused: bool,
    pub position_ms: u64,
    pub duration_ms: u64,
    pub width: u32,
    pub height: u32,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct Emote {
    pub id: u64,
    pub files: Vec<String>,
    pub width: u32,
    pub height: u32,
    pub progress: bool,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub enum Arg {
    Nil,
    Bool(bool),
    Number(f64),
    String(String),
    Actor(u64),
}

#[derive(Clone, Debug)]
pub struct Dialog {
    pub title: String,
    pub message: String,
    pub buttons: Vec<String>,
    pub initial: String,
    pub edit: bool,
    /// Unicode scalar limit. Zero leaves the field unrestricted within the IO budget.
    pub max_chars: usize,
}

/// A host can stage an entire load before publishing any audio or video.
/// Dropping an unpublished bank discards all of its prepared resources.
pub trait MediaRestore: Send {
    fn stage(&mut self, command: &Media) -> Result<Playback>;
    fn playback(&self, id: &str) -> Playback;
    fn still(&self, id: &str) -> Option<Arc<Bitmap>>;
    /// Hosts opting in accept at most one nonzero Volume and Pan ramp after
    /// each Play, in that order. Otherwise Play carries the final gain and pan.
    fn supports_mix_ramps(&self) -> bool {
        false
    }
    /// One Play per channel, optional supported ramps, then an optional
    /// nonzero Stop. All envelopes take effect before the first audible sample.
    fn publish(self: Box<Self>, commands: &[Media]) -> Result<()>;
}

/// Search order shared by logical binding and read-only early decoding.
pub use selenis_content::SURFACE_SUFFIXES;

/// A short-lived hint owned by one restore operation. Dropping the handle
/// retires only that hint, including when taking the rollback snapshot fails.
#[must_use]
pub struct RestorePrefetch<'a>(Box<dyn FnMut() + 'a>);
impl<'a> RestorePrefetch<'a> {
    pub fn new(cancel: impl FnMut() + 'a) -> Self {
        Self(Box::new(cancel))
    }
}
impl Drop for RestorePrefetch<'_> {
    fn drop(&mut self) {
        (self.0)();
    }
}

/// An error from a mutating call must leave the previous host resource intact.
/// Actor ids are monotonically issued by one Runtime and never alias a replacement.
pub trait Host: Send + Sync {
    /// Advisory only. No host may publish a surface or change Lua state here.
    fn prefetch_surface(&self, _path: Option<&str>) {}
    /// Tentative concrete resource keys from the native stage index. Never
    /// touch loose files here. Only a checked, matching request may publish.
    fn prefetch_restore(
        &self,
        _paths: &std::collections::BTreeSet<Arc<str>>,
    ) -> Option<RestorePrefetch<'_>> {
        None
    }
    /// Poll the outstanding bind without waiting. Until ready, keep the same
    /// resolved path in the VM queue and run the remaining frame stages.
    fn prefetch_pending(&self, _path: &str) -> bool {
        false
    }
    fn pc_touch_compat(&self) -> bool {
        false
    }
    /// Script-facing path and the selected mount prefix come from one owner.
    fn save_path(&self) -> Option<selenis_content::SaveDataPath> {
        None
    }
    fn log(&self, _level: i32, _text: &str) {}
    fn image_size(&self, _file: &str) -> Result<Option<(u32, u32)>> {
        Ok(None)
    }
    fn image_pixels(&self, _file: &str) -> Result<Option<Arc<Bitmap>>> {
        Ok(None)
    }
    /// Decode an already scoped PNG without entering the package cache.
    fn decode_saved_png(&self, _bytes: &[u8]) -> Result<Arc<Bitmap>> {
        Err("saved PNG decoding unavailable".into())
    }
    fn screenshot(&self) -> Result<Option<Arc<Bitmap>>> {
        Ok(None)
    }
    /// Replace the complete validated atlas set. Rollback passes the previous
    /// snapshot; an error must leave the installed set untouched.
    fn install_font_atlas(&self, _atlas: Option<Arc<crate::FontAtlas>>) -> Result<()> {
        Err("restored font atlases unavailable".into())
    }
    fn font_names(&self) -> Vec<String> {
        Vec::new()
    }
    fn measure(&self, _run: &Text) -> Option<(f32, f32)> {
        None
    }
    /// Mute only final output. A playing track still consumes its samples.
    fn set_output_muted(&self, _muted: bool) -> Result<()> {
        Ok(())
    }
    fn media_restore(&self) -> Option<Box<dyn MediaRestore>> {
        None
    }
    /// Read-only. A transfer of the last frame must not start the video clock.
    fn video_still(&self, _id: &str) -> Option<Arc<Bitmap>> {
        None
    }
    /// Retire a superseded crossfade tail. Some(ms) also retires the
    /// current main channel. The default host only has a primary handle.
    fn retire_music(&self, primary_fade: Option<u32>) -> Result<()> {
        if let Some(fade_ms) = primary_fade {
            self.media(&Media::Stop {
                id: "bgm".into(),
                fade_ms,
            })?;
        }
        Ok(())
    }
    fn media(&self, _command: &Media) -> Result<()> {
        Err("media backend unavailable".into())
    }
    fn playback(&self, _id: &str) -> Playback {
        Playback::default()
    }
    /// Snapshot a script poll in key order. Individual script queries
    /// outside this pass always observe the current playhead.
    fn poll_media(&self, ids: &mut dyn Iterator<Item = &str>, out: &mut Vec<Playback>) {
        out.extend(ids.map(|id| self.playback(id)));
    }
    fn emote_version(&self) -> &str {
        ""
    }
    fn create_emote(&self, _request: &Emote) -> Result<()> {
        Err("E-mote backend unavailable".into())
    }
    fn emote_call(&self, _id: u64, _method: &str, _args: &[Arg]) -> Result<Vec<Arg>> {
        Err("E-mote backend unavailable".into())
    }
    fn capture_emote(&self, _id: u64) -> Result<Vec<u8>> {
        Err("E-mote capture unavailable".into())
    }
    fn restore_emote(&self, _id: u64, _bytes: &[u8]) -> Result<()> {
        Err("E-mote restore unavailable".into())
    }
    /// A short-lived transaction may include provider-private replay state.
    /// These bytes are never used to build or load a disk archive.
    fn checkpoint_emote(&self, id: u64) -> Result<Vec<u8>> {
        self.capture_emote(id)
    }
    fn rollback_emote(&self, id: u64, checkpoint: &[u8]) -> Result<()> {
        self.restore_emote(id, checkpoint)
    }
    fn drop_emote(&self, _id: u64) {}
    /// Return the chosen button (zero-based) and optional editor contents.
    /// Return None only after the platform has accepted the ticket. The
    /// game thread resumes the matching modal through Runtime::finish_dialog.
    fn begin_dialog(&self, _ticket: u64, dialog: &Dialog) -> Result<Option<(i32, String)>> {
        self.dialog(dialog).map(Some)
    }
    fn cancel_dialog(&self, _ticket: u64) {}
    fn dialog(&self, _dialog: &Dialog) -> Result<(i32, String)> {
        Err("dialog backend unavailable".into())
    }
    fn clipboard(&self, _text: &str) -> Result<()> {
        Err("clipboard backend unavailable".into())
    }
    fn window_title(&self, _text: &str) -> Result<()> {
        Ok(())
    }
}
impl Host for () {}
