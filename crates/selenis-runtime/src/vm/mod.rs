// SPDX-License-Identifier: GPL-3.0-or-later
mod atlas;
pub use atlas::{FontAtlas, FontCacheStats, RestoredGlyph};
mod bindings;
mod emote;
mod http;
pub use emote::EmoteFloat;
pub(crate) use emote::{begin_refs, finish_refs, FloatCheckpoint};
pub use http::LuaPostReply;

use crate::{
    error,
    input::Controller,
    media::MediaState,
    scene::Scene,
    script::{self, Program, Script},
    vars::Variables,
    *,
};
use mlua::{
    AnyUserData, ChunkMode, Function, HookTriggers, Lua, LuaOptions, StdLib, Table, Value, VmState,
};
use selenis_content::{
    engine_from_utf8, engine_to_utf8, lossless_bytes, lossless_text, IniDocument, MagicPaths,
    Resources, SaveStore,
};
use std::{
    collections::{BTreeMap, BTreeSet, VecDeque},
    sync::{
        atomic::{AtomicUsize, Ordering},
        Arc,
    },
};

#[derive(Clone, Serialize, Deserialize)]
pub(crate) struct Random {
    words: Vec<u32>,
    cursor: usize,
}
impl Random {
    fn new(seed: u32) -> Self {
        let mut words = Vec::with_capacity(624);
        words.push(seed);
        for i in 1..624 {
            let v = words[i - 1];
            words.push(
                (v ^ (v >> 30))
                    .wrapping_mul(1812433253)
                    .wrapping_add(i as u32),
            );
        }
        Self { words, cursor: 624 }
    }
    pub fn validate(&self) -> bool {
        self.words.len() == 624 && self.cursor <= 624
    }
    fn next(&mut self) -> u32 {
        if self.cursor >= 624 {
            for i in 0..624 {
                let v = (self.words[i] & 0x80000000) | (self.words[(i + 1) % 624] & 0x7fffffff);
                self.words[i] =
                    self.words[(i + 397) % 624] ^ (v >> 1) ^ ((v & 1).wrapping_neg() & 0x9908b0df);
            }
            self.cursor = 0;
        }
        let mut x = self.words[self.cursor];
        self.cursor += 1;
        x ^= x >> 11;
        x ^= (x << 7) & 0x9d2c5680;
        x ^= (x << 15) & 0xefc60000;
        (x ^ (x >> 18)) & 65535
    }
}

#[derive(Clone, Serialize, Deserialize)]
pub(crate) struct Game<S = Scene> {
    pub script: Script,
    pub bindings: crate::input::Bindings,
    pub vars: Variables,
    pub reads: BTreeMap<String, BTreeSet<i32>>,
    pub random: Random,
    pub scene: S,
    pub media: MediaState,
    pub actors: BTreeMap<u64, Emote>,
    pub stage: BTreeMap<String, Vec<Tag>>,
    pub aliases: Fields,
    pub autosave: i32,
    pub allow_auto: bool,
    #[serde(default = "default_auto_stop_by_click")]
    pub auto_stop_by_click: bool,
    pub allow_hide: bool,
    #[serde(default)]
    pub allow_rclick: bool,
    pub allow_backlog: bool,
    #[serde(default)]
    pub avoid: crate::avoid::Config,
}
// SR01 games saved before the click policy was recorded used click-to-stop.
fn default_auto_stop_by_click() -> bool {
    true
}
impl<S> Game<S> {
    pub(crate) fn try_map_scene(
        self,
        restore: impl FnOnce(S) -> crate::Result<Scene>,
    ) -> crate::Result<Game> {
        Ok(Game {
            script: self.script,
            bindings: self.bindings,
            vars: self.vars,
            reads: self.reads,
            random: self.random,
            scene: restore(self.scene)?,
            media: self.media,
            actors: self.actors,
            stage: self.stage,
            aliases: self.aliases,
            autosave: self.autosave,
            allow_auto: self.allow_auto,
            auto_stop_by_click: self.auto_stop_by_click,
            allow_hide: self.allow_hide,
            allow_rclick: self.allow_rclick,
            allow_backlog: self.allow_backlog,
            avoid: self.avoid,
        })
    }
}

impl Game {
    pub fn new(options: &Options) -> Self {
        let mut vars = Variables::default();
        vars.startup(options);
        Self {
            bindings: Default::default(),
            script: Script {
                macros: vec!["macro.iet".to_owned()],
                allow_skip: true,
                skip_unread: true,
                tracking: true,
                ..Script::default()
            },
            vars,
            reads: BTreeMap::new(),
            random: Random::new(options.seed as u32),
            scene: Scene::default(),
            media: MediaState::default(),
            actors: BTreeMap::new(),
            stage: BTreeMap::new(),
            aliases: Fields::new(),
            autosave: 0,
            allow_auto: true,
            auto_stop_by_click: default_auto_stop_by_click(),
            allow_hide: true,
            allow_rclick: false,
            allow_backlog: true,
            avoid: Default::default(),
        }
    }
}

pub(crate) struct PendingDialog {
    pub ticket: u64,
    pub old_status: i32,
    pub result: String,
    pub field: String,
    pub limit: usize,
}
pub(crate) struct Core {
    pub options: Options,
    pub host: Arc<dyn Host>,
    pub assets: Arc<Resources>,
    pub saves: Option<Arc<SaveStore>>,
    pub tag_ini: Option<IniDocument>,
    pub programs: BTreeMap<String, Arc<Program>>,
    pub paths: MagicPaths,
    pub save_path: Option<selenis_content::SaveDataPath>,
    pub charset: selenis_content::EngineCharset,
    pub filter_charset: selenis_content::EngineCharset,
    pub game: Game,
    pub boot: String,
    pub now: u64,
    pub number: u64,
    pub loading: bool,
    pub restoring: bool,
    pub restore_bank: Option<Box<dyn crate::MediaRestore>>,
    pub in_save: bool,
    pub exit_save: Option<crate::persist::ExitSave>,
    pub depth: u8,
    pub event_depth: u8,
    pub handler_origin: crate::HandlerOrigin,
    pub log_depth: u8,
    pub includes: Vec<String>,
    pub input: Controller,
    pub cover: Option<Arc<[Arc<Draw>]>>,
    pub dialog: Option<PendingDialog>,
    pub serial: u64,
    pub actor_clock: BTreeMap<u64, u32>,
    pub load_actors: BTreeSet<u64>,
    pub screenshot: Option<crate::persist::Screenshot>,
    pub thumbnails: crate::scene::Thumbnails,
    pub http_response: Arc<[u8]>,
    pub font_atlas: Option<Arc<FontAtlas>>,
    pub preloads: VecDeque<String>,
    pub pins: BTreeSet<String>,
    pub persisted: Option<selenis_content::BowSaveArchive>,
}

impl Core {
    fn finish_load_output(&mut self, succeeded: bool, prior: Option<&Arc<[Arc<Draw>]>>) {
        if let Some(until) = self.game.scene.load_wait() {
            let script = &self.game.script;
            // Only an existing, rolled-back screen may survive a failed operation.
            let keep = succeeded
                || prior
                    .zip(self.game.scene.deferred_output())
                    .is_some_and(|(a, b)| Arc::ptr_eq(a, b));
            if keep
                && !script.quit
                && script.active.status == 4
                && script.active.reason == script::Reason::Time(until)
                && script.fullscreen.is_none()
                && script.debug_target.is_none()
                && self.dialog.is_none()
                && self.cover.is_none()
            {
                return;
            }
        }
        self.game.scene.end_load_output();
        // A transition can have taken ownership of the frozen poses.
        for id in std::mem::take(&mut self.load_actors) {
            if !self.game.scene.live_actors().contains(&id)
                && self.game.actors.remove(&id).is_some()
            {
                self.host.drop_emote(id);
            }
        }
    }

    pub fn save_key(&self, path: &str) -> Result<String> {
        // SaveStore already owns the configured directory prefix. Translate
        // script aliases once and never pass a prefixed key to that owner.
        let key = self.resolve(path)?.ok_or("unresolved save path")?;
        if let Some(save) = &self.save_path {
            let dir = save.directory();
            if !dir.is_empty() {
                if let Some(tail) = key.strip_prefix(dir).and_then(|s| s.strip_prefix('/')) {
                    return Ok(tail.to_owned());
                }
            }
        }
        Ok(crate::services::save_path(&key).to_owned())
    }
    pub fn resolve(&self, path: &str) -> Result<Option<String>> {
        if path.is_empty() {
            return Ok(None);
        }
        self.paths.resolve(path).map_err(error)
    }
    pub fn read(&self, path: &str) -> Result<Option<Vec<u8>>> {
        let Some(file) = self.resolve(path)? else {
            return Ok(None);
        };
        if let Some(store) = &self.saves {
            if self
                .save_path
                .as_ref()
                .is_some_and(|save| save.map_script_file(path).ok().flatten().is_some())
                || file.starts_with("save/")
                || path.starts_with(':')
            {
                if let Some(bytes) = store.read(&self.save_key(path)?).map_err(error)? {
                    return Ok(Some(bytes));
                }
            }
        }
        self.assets.read(&file).map_err(error)
    }
    pub fn next_id(&mut self) -> Result<u64> {
        self.serial = self.serial.checked_add(1).ok_or("host ticket exhausted")?;
        Ok(self.serial)
    }
    /// Text may change outside the layer banks. Keep the published draws
    /// while seeking, without pausing scripts, input, or an existing transition.
    pub(crate) fn refresh_frame(&mut self) {
        if self.game.script.debug_target.is_none() || self.game.scene.transition.is_some() {
            self.game.scene.refresh(self.now);
        }
    }
    pub fn frame(&self) -> Frame {
        let s = &self.game.scene;
        Frame {
            width: self.options.width,
            height: self.options.height,
            number: self.number,
            time_ms: self.now,
            revision: s.revision,
            layers: self.cover.clone().unwrap_or_else(|| s.display_frame()),
            transition: s.transition_frame(self.now),
        }
    }
}

/// Restrict the lifetime of app-data guards to one operation. Calls into Lua
/// occur only after the closure has returned. Core never owns a Lua handle.
pub(crate) fn read<T>(lua: &Lua, op: impl FnOnce(&Core) -> T) -> T {
    let c = lua.app_data_ref::<Core>().expect("installed runtime state");
    op(&c)
}
pub(crate) fn edit<T>(lua: &Lua, op: impl FnOnce(&mut Core) -> T) -> T {
    let mut c = lua.app_data_mut::<Core>().expect("installed runtime state");
    op(&mut c)
}

pub(crate) fn decode(lua: &Lua, value: &mlua::String) -> String {
    decode_value(read(lua, |c| c.charset), value)
}
fn decode_value(charset: selenis_content::EngineCharset, value: &mlua::String) -> String {
    let bytes = value.as_bytes();
    if bytes.contains(&0) {
        return lossless_text(bytes.as_ref());
    }
    engine_to_utf8(charset, bytes.as_ref()).unwrap_or_else(|_| lossless_text(bytes.as_ref()))
}
pub(crate) fn encode(lua: &Lua, text: &str) -> mlua::Result<mlua::String> {
    let charset = read(lua, |c| c.charset);
    let bytes = if text.starts_with("\u{f0000}\u{f0001}") || text.contains('\0') {
        lossless_bytes(text)
    } else {
        engine_from_utf8(charset, text).map_err(mlua::Error::external)?
    };
    lua.create_string(bytes)
}
pub(crate) fn params(lua: &Lua, fields: &Fields) -> mlua::Result<Table> {
    let table = lua.create_table_with_capacity(0, fields.len())?;
    for (k, v) in fields {
        table.raw_set(encode(lua, k)?, encode(lua, v)?)?;
    }
    Ok(table)
}
pub(crate) fn engine(lua: &Lua) -> mlua::Result<AnyUserData> {
    lua.named_registry_value("selenis.engine")
}
pub(crate) fn execute(lua: &Lua, name: &str, src: &[u8]) -> Result<()> {
    if src.len() > selenis_content::MAX_SCRIPT_BYTES {
        return Err("Lua source exceeds budget".into());
    }
    let src = src.strip_prefix(&[0xef, 0xbb, 0xbf]).unwrap_or(src);
    if src.first() == Some(&0x1b) {
        return Err("Lua bytecode is not accepted".into());
    }
    lua.load(src)
        .set_name(format!("@{name}"))
        .set_mode(ChunkMode::Text)
        .exec()
        .map_err(error)
}
pub(crate) fn named(lua: &Lua, name: &str) -> mlua::Result<Function> {
    if name.is_empty() || name.len() > 1024 {
        return Err(mlua::Error::runtime("invalid Lua callback path"));
    }
    let mut current = Value::Table(lua.globals());
    for segment in name.split('.') {
        let Value::Table(table) = current else {
            return Err(mlua::Error::runtime(format!("missing Lua callback {name}")));
        };
        current = table.get::<Value>(encode(lua, segment)?)?;
    }
    let Value::Function(f) = current else {
        return Err(mlua::Error::runtime(format!("unknown Lua callback {name}")));
    };
    Ok(f)
}
pub(crate) fn call(lua: &Lua, name: &str, fields: Option<&Fields>) -> Result<()> {
    let callback = named(lua, name).map_err(error)?;
    let userdata = engine(lua).map_err(error)?;
    if let Some(fields) = fields {
        let p = params(lua, fields).map_err(error)?;
        callback.call::<()>((userdata, p)).map_err(error)
    } else {
        callback.call::<()>(userdata).map_err(error)
    }
}
pub(crate) fn notify(lua: &Lua, event: &str, fields: Option<&Fields>) -> Result<()> {
    let handler = read(lua, |c| c.game.script.handlers.get(event).cloned());
    if let Some(name) = handler.filter(|h| !h.is_empty()) {
        if let Err(reason) = call(lua, &name, fields) {
            let message = format!("{event} ({name}): {reason}");
            // Save/load callbacks participate in the transaction. An ordinary
            // frame callback is disabled after logging, exactly once.
            if matches!(event, "onSave" | "onLoad") {
                return Err(message);
            }
            log(lua, 1, &message);
            edit(lua, |c| c.game.script.handlers.remove(event));
        }
    }
    Ok(())
}
pub(crate) fn log(lua: &Lua, level: i32, message: &str) {
    let depth = read(lua, |c| c.log_depth);
    if depth >= 16 {
        return;
    }
    let filter = lua
        .named_registry_value::<Option<Function>>("selenis.log")
        .ok()
        .flatten();
    if let Some(f) = filter {
        edit(lua, |c| c.log_depth += 1);
        let filtered =
            (|| -> mlua::Result<i32> { f.call((engine(lua)?, encode(lua, message)?)) })();
        edit(lua, |c| c.log_depth -= 1);
        if filtered.is_ok_and(|v| v != 0) {
            return;
        }
    }
    read(lua, |c| c.host.log(level, message));
}

pub(crate) fn with_charset<T>(
    lua: &Lua,
    charset: selenis_content::EngineCharset,
    f: impl FnOnce() -> T,
) -> T {
    let prior = edit(lua, |c| std::mem::replace(&mut c.charset, charset));
    let result = f();
    edit(lua, |c| c.charset = prior);
    result
}

pub struct Runtime {
    lua: Lua,
    hooks: Arc<AtomicUsize>,
}

impl Runtime {
    pub fn new(
        resources: Arc<Resources>,
        saves: Option<Arc<SaveStore>>,
        host: Arc<dyn Host>,
        options: Options,
    ) -> Result<Self> {
        if options.width == 0
            || options.height == 0
            || options.width > 16384
            || options.height > 16384
            || options.max_steps == 0
        {
            return Err("invalid runtime dimensions or step budget".into());
        }
        let tag_ini = resources
            .read("tag.ini")
            .map_err(error)?
            .map(|bytes| IniDocument::parse(&bytes, options.charset))
            .transpose()
            .map_err(error)?;
        let lua = Lua::new_with(
            StdLib::TABLE | StdLib::STRING | StdLib::MATH,
            LuaOptions::default(),
        )
        .map_err(error)?;
        lua.set_memory_limit(256 << 20).map_err(error)?;
        let hooks = Arc::new(AtomicUsize::new(0));
        let budget = hooks.clone();
        lua.set_hook(
            HookTriggers::new().every_nth_instruction(16384),
            move |_, _| {
                if budget.fetch_add(1, Ordering::Relaxed) >= 8192 {
                    return Err(mlua::Error::runtime("Lua instruction budget exceeded"));
                }
                Ok(VmState::Continue)
            },
        )
        .map_err(error)?;
        let game = Game::new(&options);
        let save_path = host.save_path();
        let mut paths = MagicPaths::default();
        if let Some(selected) = &save_path {
            paths.set_save_data_path(selected.clone());
        }
        let charset = options.charset;
        lua.set_app_data(Core {
            options,
            host,
            assets: resources,
            saves,
            tag_ini,
            programs: BTreeMap::new(),
            paths,
            save_path,
            charset,
            filter_charset: charset,
            game,
            boot: String::new(),
            now: 0,
            number: 0,
            loading: false,
            restoring: false,
            restore_bank: None,
            in_save: false,
            exit_save: None,
            depth: 0,
            event_depth: 0,
            handler_origin: crate::HandlerOrigin::Script,
            log_depth: 0,
            includes: Vec::new(),
            input: Controller::default(),
            cover: None,
            dialog: None,
            serial: 0,
            actor_clock: BTreeMap::new(),
            load_actors: BTreeSet::new(),
            screenshot: None,
            thumbnails: Default::default(),
            http_response: Arc::default(),
            font_atlas: None,
            preloads: VecDeque::new(),
            pins: BTreeSet::new(),
            persisted: None,
        });
        bindings::install(&lua).map_err(error)?;
        crate::services::install(&lua).map_err(error)?;
        edit(&lua, crate::persist::read_globals)?;
        edit(&lua, crate::vars::configure)?;
        Ok(Self { lua, hooks })
    }
    fn begin(&self) {
        self.hooks.store(0, Ordering::Relaxed);
    }
    pub fn boot(&mut self, path: &str) -> Result<()> {
        self.begin();
        edit(&self.lua, |c| {
            c.game.vars.set("ini.Boot", path.into(), false)
        })?;
        if selenis_content::is_lua_entry(path) {
            let bytes = read(&self.lua, |c| c.read(path))?
                .ok_or_else(|| format!("missing boot source {path}"))?;
            edit(&self.lua, |c| {
                c.boot = path.into();
                c.game.script.started = true;
            });
            self.run_lua(path, &bytes)?;
            return Ok(());
        }
        let id = script::ensure(&self.lua, path)?
            .ok_or_else(|| format!("boot script not found: {path}"))?;
        edit(&self.lua, |c| {
            c.boot = id.clone();
            c.game.script.calls.clear();
            c.game.vars.locals.clear();
            c.game.script.select(id, 0, false)?;
            c.refresh_frame();
            Ok(())
        })
    }
    pub fn run_lua(&mut self, path: &str, bytes: &[u8]) -> Result<()> {
        self.begin();
        let prior = read(&self.lua, |c| c.game.scene.deferred_output().cloned());
        let result = execute(&self.lua, path, bytes);
        edit(&self.lua, |c| {
            c.finish_load_output(result.is_ok(), prior.as_ref());
            c.update_glyph();
            c.refresh_frame();
        });
        result
    }
    pub fn input(&mut self, event: Input) -> Result<()> {
        self.input_after(event, 0)
    }

    /// Stamp on ingress, without advancing the game. The next script tick
    /// clamps to its own clock, including after a stall or lost Surface.
    pub fn input_after(&mut self, event: Input, delta_ms: u32) -> Result<()> {
        edit(&self.lua, |c| {
            c.input
                .push(event, c.now.saturating_add(u64::from(delta_ms.min(1000))))
        })
    }
    pub fn finish_dialog(&mut self, ticket: u64, button: i32, text: &str) -> Result<()> {
        edit(&self.lua, |c| {
            crate::commands::finish_dialog(c, ticket, button, text)
        })
    }
    /// Report a retired media channel before the next script poll. A failed
    /// read releases waits but is not natural completion of the track.
    pub fn abort_media(&mut self, channel: &str) {
        edit(&self.lua, |c| {
            let tracks = &mut c.game.media.tracks;
            if let Some(track) = tracks.get_mut(channel) {
                if track.kind == crate::MediaKind::Video {
                    // The next poll performs the normal fullscreen input reset
                    // or keeps a still attached to the named layer.
                    track.finish = None;
                } else {
                    tracks.remove(channel);
                }
            }
        });
    }

    pub fn tick(&mut self, delta_ms: u32) -> Result<()> {
        self.begin();
        let lua = &self.lua;
        let (playback, prior) = edit(lua, |c| {
            c.now = c.now.saturating_add(u64::from(delta_ms));
            c.number = c.number.wrapping_add(1);
            (
                (c.game.script.auto, c.game.script.skip),
                c.game.scene.deferred_output().cloned(),
            )
        });
        let result = (|| {
            if read(lua, |c| c.cover.is_none()) {
                crate::commands::stage(lua)?;
            }
            if crate::input::begin(lua)? {
                return Ok(());
            }
            crate::media::poll(lua)?;
            crate::commands::replay(lua)?;
            if !read(lua, |c| c.game.script.quit) {
                notify(lua, "onEnterFrame", None)?;
                let mut budget = read(lua, |c| c.options.max_steps);
                let handler = read(lua, |c| {
                    let s = &c.game.script;
                    s.active.status == 0
                        && s.active.file.is_empty()
                        && !s.calls.is_empty()
                        && c.dialog.is_none()
                        && s.fullscreen.is_none()
                        && c.game.scene.transition.is_none()
                });
                if handler {
                    budget = script::pump(lua, budget)?;
                }
                if budget != 0
                    && !script::consume_debug_wait(lua)?
                    && !crate::commands::stop_playback_mode(lua, playback)?
                {
                    let menu_yield = read(lua, crate::input::button_wait);
                    let dispatch = if crate::input::raw_keys(lua)? {
                        // A bound touch handler owns this release. Execute its FIFO
                        // before the next input phase synthesizes a rollout, without
                        // also using the same edge to release the underlying wait.
                        read(lua, |c| {
                            let s = &c.game.script;
                            c.input.owns_tap()
                                && s.active.status == 0
                                && s.active.file.is_empty()
                                && !s.calls.is_empty()
                        })
                    } else {
                        crate::commands::advance(lua)?
                    };
                    if dispatch {
                        let left = script::pump(lua, budget)?;
                        if menu_yield && left != 0 && crate::input::confirm_button(lua)? {
                            script::pump(lua, left)?;
                        }
                    }
                }
            }
            edit(lua, |c| {
                c.update_glyph();
                c.refresh_frame();
            });
            emote::display(lua)?;
            Ok(())
        })();
        edit(lua, |c| {
            // Never reuse a pre-load frame for an unrelated later transition.
            c.finish_load_output(result.is_ok(), prior.as_ref());
            crate::input::finish(c, result.is_ok());
        });
        result
    }
    pub fn frame(&self) -> Frame {
        read(&self.lua, Core::frame)
    }
    /// Snapshot for infrequent host image reclamation. A missing snapshot
    /// forbids a sweep. Script bindings can be extensionless requests.
    pub fn retained_image_keys(&self) -> Option<BTreeSet<Arc<str>>> {
        read(&self.lua, |c| {
            let scene = &c.game.scene;
            if c.loading
                || c.restoring
                || c.in_save
                || c.cover.is_some()
                || c.dialog.is_some()
                || c.game.script.debug_target.is_some()
                || scene.transition.is_some()
                || scene.load_wait().is_some()
                || scene.sequence.is_some()
                || c.pins.len() + c.preloads.len() > 4096
            {
                return None;
            }
            let mut keys = scene.image_holds()?;
            keys.extend(
                c.pins
                    .iter()
                    .chain(&c.preloads)
                    .map(|s| Arc::from(s.as_str())),
            );
            Some(keys)
        })
    }
    pub fn status(&self) -> Status {
        read(&self.lua, |c| c.game.script.status())
    }
    /// Reports the current execution barrier without entering the script or advancing it.
    pub fn execution_state(&self) -> ExecutionState {
        use script::Reason;
        read(&self.lua, |c| {
            let s = &c.game.script;
            let active = &s.active;
            let (wait, deadline_ms) = match &active.reason {
                Reason::None => ("none", None),
                Reason::Time(at) => ("timer", Some(*at)),
                Reason::Auto(at) => ("auto", Some(*at)),
                Reason::Sound(_) => ("audio", None),
                Reason::Video(_) => ("video", None),
                Reason::Text(true) => ("clear", None),
                Reason::Text(false) => ("text", None),
                Reason::Tween(_) => ("tween", None),
            };
            ExecutionState {
                status_code: active.status,
                wait,
                deadline_ms,
                call_depth: s.calls.len(),
                queued: active.queue.len(),
                next_command: active.queue.front().map(|t| t.name.clone()),
                deferred: s.deferred.len() + s.held_events.len(),
                text_animating: c.game.scene.text.waiting(false),
                text_clearing: c.game.scene.text.waiting(true),
                transition: c.game.scene.transition.is_some(),
                tracks: c.game.media.tracks.len(),
                decision_keys: c
                    .game
                    .bindings
                    .roles
                    .get(&0)
                    .into_iter()
                    .flatten()
                    .copied()
                    .collect(),
            }
        })
    }
    pub fn position(&self) -> (String, usize) {
        read(&self.lua, |c| {
            (
                c.game.script.active.file.clone(),
                c.game.script.active.index,
            )
        })
    }
    pub fn variable(&self, name: &str) -> Option<String> {
        read(&self.lua, |c| c.game.vars.peek(name).map(|v| v.text()))
    }
    pub fn save_to_memory(&mut self) -> Result<Vec<u8>> {
        self.begin();
        crate::persist::save(&self.lua, None)
    }
    pub fn load_from_memory(&mut self, bytes: &[u8]) -> Result<()> {
        self.begin();
        crate::persist::load(&self.lua, bytes, None)
    }
    pub fn flush(&mut self) -> Result<()> {
        edit(&self.lua, |c| {
            if c.exit_save.as_ref().is_some_and(|e| e.matches(&c.game)) {
                return Ok(());
            }
            crate::persist::write_globals(c)?;
            c.exit_save = c
                .game
                .script
                .quit
                .then(|| crate::persist::ExitSave::captured(&c.game));
            Ok(())
        })
    }
}

impl Drop for Runtime {
    fn drop(&mut self) {
        if let Some(c) = self.lua.remove_app_data::<Core>() {
            if c.cover.is_some() {
                if let Err(message) = c.host.set_output_muted(false) {
                    c.host.log(1, &message);
                }
            }
            if let Some(dialog) = c.dialog {
                c.host.cancel_dialog(dialog.ticket);
            }
            for id in c.game.actors.keys() {
                c.host.drop_emote(*id);
            }
            for id in c.game.media.tracks.keys() {
                let _ = c.host.media(&Media::Stop {
                    id: id.clone(),
                    fade_ms: 0,
                });
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn mt_matches_reference_range() {
        let mut rng = Random::new(5489);
        for expected in [3499211612u32, 581869302, 3890346734, 3586334585] {
            assert_eq!(rng.next(), expected & 65535);
        }
    }
}
