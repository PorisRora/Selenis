// SPDX-License-Identifier: GPL-3.0-or-later
//! Native v1003 story sections remain independently readable. The optional
//! runtime supplement retains timing, unpublished nodes and actor states
//! which the original BOWS command replay has no fields for.
use crate::{
    error,
    expression::name_ok,
    media, scene,
    script::{self, Caret, Reason},
    vm::{self, edit, read, Core, Game},
    Fields, Result, Tag,
};
use mlua::{Lua, Value};
use selenis_content::*;
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet};

mod pixels;
const SUPPLEMENT: u32 = u32::from_le_bytes(*b"SR01");
const HANDLERS: [(u32, &str); 7] = [
    (34, "onEnterFrame"),
    (38, "onClickWaitIn"),
    (50, "onClickWaitOut"),
    (69, "onSave"),
    (70, "onLoad"),
    (80, "onDebugSkipOut"),
    (84, "onInputEvent"),
];
const EVENTS: [&str; 10] = [
    "onautomodein",
    "onautomodeout",
    "oncommandskipin",
    "oncommandskipout",
    "oncontrolskipin",
    "oncontrolskipout",
    "onhidein",
    "onhideout",
    "onbacklogin",
    "onbacklogout",
];
pub(crate) const MAX_BOW: usize = 32 << 20;

#[derive(Serialize, Deserialize)]
struct Supplement<G = Game> {
    clock: u64,
    native_stamp: u64,
    game: G,
    shared: Vec<String>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    shared_listeners: Vec<String>,
    #[serde(serialize_with = "pixels::actor_arrays")]
    actor_states: BTreeMap<u64, Vec<u8>>,
    actor_clocks: BTreeMap<u64, u32>,
    #[serde(default, skip_serializing_if = "BTreeSet::is_empty")]
    save_aliases: BTreeSet<String>,
}

fn save_alias_target(c: &Core) -> &str {
    match c.save_path.as_ref().map(SaveDataPath::directory) {
        Some("") => ".",
        Some(dir) => dir,
        None => "save",
    }
}

fn persistent(k: &str) -> bool {
    k.starts_with("s.") || k.starts_with("g.") || k.starts_with("ini.")
}
fn story_key(k: &str) -> bool {
    !persistent(k) && !k.starts_with("t.")
}

pub(crate) fn read_globals(c: &mut Core) -> Result<()> {
    let Some(store) = &c.saves else { return Ok(()) };
    let mut variables = c.game.vars.clone();
    let mut reads = c.game.reads.clone();
    if let Some(raw) = store.read("saveg.dat").map_err(error)? {
        let (items, history) = decode_bowg_global_data(&raw).map_err(error)?;
        for (name, v) in items {
            variables.set(&name, v.into(), false)?;
        }
        reads = history;
    }
    if let Some(raw) = store.read("system.dat").map_err(error)? {
        for (name, v) in decode_bowx_system_data(&raw).map_err(error)? {
            variables.set(&name, v.into(), false)?;
        }
    }
    variables.startup(&c.options);
    c.game.vars = variables;
    c.game.reads = reads;
    Ok(())
}
fn global_files(c: &Core) -> Result<(Vec<u8>, Vec<u8>)> {
    let items: BTreeMap<_, _> = c
        .game
        .vars
        .main
        .iter()
        .filter(|(k, _)| persistent(k))
        .map(|(k, v)| (k.clone(), v.text()))
        .collect();
    let globals = encode_bowg_global_data(&items, &c.game.reads).map_err(error)?;
    let system = encode_bowx_system_data(&items).map_err(error)?;
    Ok((globals, system))
}
/// Only retained between a successful [exit] and session teardown. A Lua
/// callback may still change variables after requesting exit.
pub(crate) struct ExitSave {
    vars: crate::vars::Bank,
    reads: BTreeMap<String, BTreeSet<i32>>,
}
impl ExitSave {
    pub(crate) fn captured(game: &Game) -> Self {
        Self {
            vars: game
                .vars
                .main
                .iter()
                .filter(|(k, _)| persistent(k))
                .map(|(k, v)| (k.clone(), v.clone()))
                .collect(),
            reads: game.reads.clone(),
        }
    }
    pub(crate) fn matches(&self, game: &Game) -> bool {
        game.script.quit
            && self.reads == game.reads
            && self
                .vars
                .iter()
                .eq(game.vars.main.iter().filter(|(k, _)| persistent(k)))
    }
}

pub(crate) fn write_globals(c: &Core) -> Result<()> {
    if c.restoring {
        return Err("global save during restore".into());
    }
    let Some(store) = &c.saves else { return Ok(()) };
    let (g, s) = global_files(c)?;
    store
        .write_group(&[("saveg.dat", &g), ("system.dat", &s)])
        .map_err(error)
}
pub(crate) fn block_view(t: &Tag) -> BowBlockView<'_> {
    BowBlockView {
        line: t.line,
        name: &t.name,
        parameters: std::borrow::Cow::Borrowed(&t.fields),
    }
}

fn layer_command<'a>(tag: &'a Tag, id: &str) -> BowBlockView<'a> {
    let mut block = block_view(tag);
    if !tag.has("id") || tag.field("id") != id {
        block.parameters.to_mut().insert("id".into(), id.into());
    }
    block
}

pub(crate) fn wire_tag(t: &Tag) -> ScriptTag {
    ScriptTag {
        name: t.name.clone(),
        parameters: t.fields.clone(),
        source: t.source.clone(),
        line: t.line,
        event_handler_command: t.event,
        loader_lua_complete: t.loaded,
        string_charset: if t.cp932 {
            EngineCharset::Cp932
        } else {
            EngineCharset::Utf8
        },
    }
}
fn wire_caret(pos: &Caret) -> BowCaretSnapshot {
    BowCaretSnapshot {
        field1: pos.status,
        path: pos.file.clone(),
        block_index: pos.index as i32,
        already_read: i32::from(pos.already_read),
        macro_blocks: pos.queue.iter().map(|t| wire_tag(t)).collect(),
        macro_block_index: if pos.queue.is_empty() { -1 } else { 0 },
        ..BowCaretSnapshot::default()
    }
}
fn from_caret(raw: BowCaretSnapshot) -> Result<Caret> {
    let mut pos = Caret {
        file: raw.path,
        index: usize::try_from(raw.block_index).map_err(error)?,
        status: match raw.field1 {
            0 | 1 | 3 | 15 => raw.field1,
            4 if raw.deadline.is_some() => 4,
            _ => 0,
        },
        reason: raw
            .deadline
            .map_or(Reason::None, |n| Reason::Time(n as u64)),
        already_read: raw.already_read != 0,
        ..Caret::default()
    };
    let skip = raw.macro_block_index.max(0) as usize;
    if skip > raw.macro_blocks.len() {
        return Err("invalid BOW command cursor".into());
    }
    for raw in raw.macro_blocks.into_iter().skip(skip) {
        if !raw.name.is_empty() {
            pos.enqueue(raw.into())?;
        }
    }
    Ok(pos)
}
fn checksum(a: &BowSaveArchive) -> u64 {
    // A revision stamp, for rejecting stale supplemental data after a
    // different player has re-saved an archive while preserving unknown tags.
    let mut ordered: Vec<_> = a
        .sections
        .iter()
        .filter(|s| !matches!(s.tag, SUPPLEMENT | pixels::PIXEL_STATE))
        .collect();
    ordered.sort_unstable_by_key(|s| s.tag);
    let mut stamp = 0xcbf29ce484222325u64;
    for s in ordered {
        for b in s
            .tag
            .to_le_bytes()
            .into_iter()
            .chain(s.payload.iter().copied())
        {
            stamp = (stamp ^ u64::from(b)).wrapping_mul(1099511628211);
        }
    }
    stamp
}
fn encode_native(c: &Core) -> std::io::Result<BowSaveArchive> {
    let g = &c.game;
    let script = &g.script;
    let mut a = BowSaveArchive::default();
    for (id, value) in [
        (1, g.allow_auto),
        (2, script.allow_skip),
        (6, g.allow_rclick),
        (15, g.allow_hide),
        (17, g.allow_backlog),
        (57, g.auto_stop_by_click),
        (58, script.auto_stop_by_stop.unwrap_or(true)),
        (68, script.skip_unread),
        (71, script.tracking),
        (72, script.auto),
        (73, script.skip),
        (74, script.control_skip),
    ] {
        a.set_section(encode_bow_u8_section(id, u8::from(value))?);
    }
    a.set_section(encode_bow_i32_section(5, g.autosave)?);
    a.set_section(encode_bow_string_section(81, &g.avoid.file)?);
    a.set_section(encode_bow_i32_section(82, g.avoid.windowbutton)?);
    a.set_section(encode_bow_caret_section(3, &wire_caret(&script.active))?);
    a.set_section(encode_bow_caret_vec_section(
        4,
        &script.calls.iter().map(wire_caret).collect::<Vec<_>>(),
    )?);
    let mut vars = BowVariablesSnapshot::default();
    vars.variables = g
        .vars
        .main
        .iter()
        .filter(|(k, _)| story_key(k))
        .map(|(k, v)| (k.clone(), v.text()))
        .collect();
    for scope in &g.vars.locals {
        vars.local_scopes.push([
            scope.iter().map(|(k, v)| (k.clone(), v.text())).collect(),
            Vec::new(),
            Vec::new(),
        ]);
    }
    a.set_section(encode_bow_variables_section(30, &vars)?);
    // Missing syncse starts empty. The template's single empty string would
    // instead select the unnamed SE channel when reloading a standard slot.
    a.set_section(encode_bow_string_vec_section(
        35,
        script.auto_sync_se.as_deref().unwrap_or_default(),
    )?);
    a.set_section(encode_bow_string_vec_section(36, &script.macros)?);
    g.scene.text.export_bow(&mut a)?;
    if g.stage.values().any(|tags| tags.len() > MAX_STAGE_COMMANDS) {
        return Err(std::io::Error::new(
            std::io::ErrorKind::InvalidData,
            "stage command limit exceeded",
        ));
    }
    let mut layers: BTreeMap<&str, Vec<BowBlockView<'_>>> = g
        .stage
        .iter()
        .map(|(id, items)| {
            (
                id.as_str(),
                items
                    .iter()
                    .filter(|t| t.name != "lyevent")
                    .map(block_view)
                    .collect(),
            )
        })
        .collect();
    for (id, listener, disabled) in g.scene.listeners() {
        let commands = layers.entry(id).or_default();
        commands.push(layer_command(listener, id));
        if disabled {
            commands.push(BowBlockView {
                line: 0,
                name: "lyevent",
                parameters: std::borrow::Cow::Owned(Fields::from([
                    ("type".into(), listener.field("type").into()),
                    ("id".into(), id.into()),
                    ("mode".into(), "disable".into()),
                ])),
            });
        }
    }
    for (channel, track) in &g.media.tracks {
        if let Some(id) = g.scene.video_owner(channel) {
            layers
                .entry(id)
                .or_insert_with(|| vec![layer_command(&track.source, id)]);
        }
    }
    a.set_section(encode_bow_block_groups(
        26,
        layers.into_iter().map(|(id, v)| (id, v.into_iter())),
    )?);
    for (id, key) in HANDLERS {
        a.set_section(encode_bow_string_section(
            id,
            script.handlers.get(key).map_or("", String::as_str),
        )?);
    }
    for (i, name) in EVENTS.iter().enumerate() {
        let entry = script.events.get(*name).map(wire_tag).unwrap_or_default();
        a.set_section(encode_bow_block_section(40 + i as u32, &entry)?);
    }
    let window = script
        .events
        .get("onwindowbutton")
        .map(wire_tag)
        .unwrap_or_default();
    a.set_section(encode_bow_block_section(77, &window)?);
    for (code, map) in [
        (56, &g.bindings.decide),
        (78, &g.bindings.push),
        (83, &script.window_buttons),
    ] {
        let entries = map.iter().map(|(&k, v)| (k, wire_tag(v))).collect();
        a.set_section(encode_bow_map_i32_block_section(code, &entries)?);
    }
    a.set_section(encode_bow_key_config_section(65, &g.bindings.roles)?);
    let bgm = g
        .media
        .archived("bgm")
        .filter(|track| track.looping && !track.stopping);
    a.set_section(encode_bow_u8_section(28, u8::from(bgm.is_some()))?);
    if let Some(track) = bgm {
        a.set_section(encode_bow_block_section(29, &wire_tag(&track.source))?);
    }
    let effects = g
        .media
        .archived_channels()
        .filter_map(|(key, t)| {
            let id = key.strip_prefix("se:")?;
            if t.stopping || t.kind == crate::MediaKind::Voice {
                return None;
            }
            Some((
                id.to_owned(),
                if t.looping {
                    wire_tag(&t.source)
                } else {
                    ScriptTag::default()
                },
            ))
        })
        .collect();
    a.set_section(encode_bow_map_string_block_section(53, &effects)?);
    let default;
    let base = if let Some(old) = &c.persisted {
        old
    } else {
        default = make_default_bows_archive();
        &default
    };
    let mut archive = overlay_sections(base, a);
    // Rev3294 consumes the music block only when tag 28 is set. The nested
    // frame of an empty placeholder also shifts later deserializations.
    if bgm.is_none() {
        archive.sections.retain(|s| s.tag != 29);
    }
    Ok(archive)
}

// Preserve the original section order, extensions and untouched bytes. The
// previous stage, message history and variable banks need not be cloned only
// to be immediately discarded by set_section.
fn overlay_sections(old: &BowSaveArchive, mut updates: BowSaveArchive) -> BowSaveArchive {
    let mut pending: Vec<_> = updates.sections.drain(..).map(Some).collect();
    let mut result = BowSaveArchive {
        magic: old.magic.clone(),
        version: old.version,
        sections: Vec::with_capacity(old.sections.len() + 4),
    };
    for s in &old.sections {
        if matches!(s.tag, SUPPLEMENT | pixels::PIXEL_STATE) {
            continue;
        }
        let found = pending
            .iter_mut()
            .find(|q| q.as_ref().is_some_and(|p| p.tag == s.tag))
            .and_then(Option::take);
        result.sections.push(found.unwrap_or_else(|| s.clone()));
    }
    result.sections.extend(pending.into_iter().flatten());
    result
}

#[derive(Serialize)]
struct SaveVars<'a> {
    #[serde(serialize_with = "story_variables")]
    main: &'a crate::vars::Bank,
    locals: &'a [crate::vars::Bank],
}
fn story_variables<S: serde::Serializer>(
    bank: &&crate::vars::Bank,
    serializer: S,
) -> std::result::Result<S::Ok, S::Error> {
    serializer.collect_map(bank.iter().filter(|(k, _)| story_key(k)))
}

// Same SR01/SR02 field names and order as Game. The exhaustive destructuring
// below forces any new game fields to be considered for persistence.
#[derive(Serialize)]
struct SaveGame<'a> {
    script: script::Script,
    bindings: &'a crate::input::Bindings,
    vars: SaveVars<'a>,
    reads: BTreeMap<String, BTreeSet<i32>>,
    random: &'a vm::Random,
    scene: std::borrow::Cow<'a, scene::Scene>,
    media: media::MediaState,
    actors: BTreeMap<u64, &'a crate::Emote>,
    stage: &'a BTreeMap<String, Vec<Tag>>,
    aliases: &'a Fields,
    autosave: i32,
    allow_auto: bool,
    auto_stop_by_click: bool,
    allow_hide: bool,
    allow_rclick: bool,
    allow_backlog: bool,
    avoid: &'a crate::avoid::Config,
}
impl<'a> SaveGame<'a> {
    fn snapshot(g: &'a Game, host: &dyn crate::Host) -> Self {
        let Game {
            script,
            bindings,
            vars,
            reads: _,
            random,
            scene,
            media,
            actors,
            stage,
            aliases,
            autosave,
            allow_auto,
            auto_stop_by_click,
            allow_hide,
            allow_rclick,
            allow_backlog,
            avoid,
        } = g;
        let mut script = script.clone();
        script.archived_wait = script.active.status == 1;
        let mut media = media.saved(host);
        media
            .tracks
            .retain(|id, _| !id.starts_with("video:") || scene.video_owner(id).is_some());
        let alive = scene.actors();
        Self {
            script,
            bindings,
            vars: SaveVars {
                main: &vars.main,
                locals: &vars.locals,
            },
            reads: BTreeMap::new(),
            random,
            scene: std::borrow::Cow::Borrowed(scene),
            media,
            actors: actors
                .iter()
                .filter_map(|(&k, v)| alive.contains(&k).then_some((k, v)))
                .collect(),
            stage,
            aliases,
            autosave: *autosave,
            allow_auto: *allow_auto,
            auto_stop_by_click: *auto_stop_by_click,
            allow_hide: *allow_hide,
            allow_rclick: *allow_rclick,
            allow_backlog: *allow_backlog,
            avoid,
        }
    }
}

fn serialize(c: &Core) -> Result<Vec<u8>> {
    let mut a = encode_native(c).map_err(error)?;
    let game = SaveGame::snapshot(&c.game, &*c.host);
    let mut actor_states = BTreeMap::new();
    let mut remaining = MAX_BOW;
    for &id in game.actors.keys() {
        let data = c.host.capture_emote(id)?;
        if data.len() > 4 << 20 {
            return Err("saved E-mote state exceeds 4 MiB".into());
        }
        remaining = remaining
            .checked_sub(data.len())
            .ok_or("runtime state exceeds BOW budget")?;
        actor_states.insert(id, data);
    }
    let extra = Supplement {
        clock: c.now,
        native_stamp: checksum(&a),
        shared: game.scene.shared_nodes(),
        shared_listeners: game.scene.shared_listeners(),
        game,
        actor_states,
        actor_clocks: c.actor_clock.clone(),
        save_aliases: c
            .game
            .aliases
            .iter()
            .filter(|(_, target)| target.as_str() == save_alias_target(c))
            .map(|(name, _)| name.clone())
            .collect(),
    };
    let (tag, payload) = pixels::encode(extra)?;
    a.set_section(BowSaveSection {
        tag,
        payload,
        subframes: vec![],
    });
    encode_bow_archive(&a).map_err(error)
}

pub(crate) fn save(lua: &Lua, file: Option<&str>) -> Result<Vec<u8>> {
    edit(lua, |c| {
        if c.in_save
            || c.restoring
            || c.cover.is_some()
            || c.dialog.is_some()
            || c.game.script.fullscreen.is_some()
        {
            return Err("save is not allowed in the current modal or callback".to_owned());
        }
        c.in_save = true;
        Ok(())
    })?;
    let result = (|| {
        if let Some(name) = file {
            if matches!(
                read(lua, |c| c.save_key(name))?.as_str(),
                "saveg.dat" | "system.dat"
            ) {
                return Err("reserved story slot".into());
            }
            let fields = Fields::from([("file".into(), name.into())]);
            vm::notify(lua, "onSave", Some(&fields))?;
        }
        let bytes = read(lua, serialize)?;
        if let Some(path) = file {
            read(lua, |c| -> Result<()> {
                let store = c.saves.as_ref().ok_or("story save storage unavailable")?;
                let (global, system) = global_files(c)?;
                let slot = c.save_key(path)?;
                store
                    .write_group(&[
                        (&slot, &bytes),
                        ("saveg.dat", &global),
                        ("system.dat", &system),
                    ])
                    .map_err(error)
            })?;
        }
        Ok(bytes)
    })();
    edit(lua, |c| c.in_save = false);
    result
}

pub(crate) fn file_command(c: &Core, t: &Tag) -> Result<()> {
    if c.restoring {
        return Err("file changes disabled during load".into());
    }
    let store = c.saves.as_ref().ok_or("file store unavailable")?;
    match t.field("command") {
        "copy" => {
            let src = t.field("src");
            let bytes = if let Some(data) = store.read(&c.save_key(src)?).map_err(error)? {
                Some(data)
            } else {
                c.read(src)?
            };
            if let Some(bytes) = bytes {
                store
                    .write(&c.save_key(t.field("dst"))?, &bytes)
                    .map_err(error)?;
            }
        }
        "delete" => {
            store
                .remove(&c.save_key(t.field("target"))?)
                .map_err(error)?;
        }
        other => return Err(format!("unsupported file operation {other}")),
    }
    Ok(())
}
struct Thumbnail {
    size: (u32, u32),
    bytes: std::sync::Arc<Vec<u8>>,
}

/// This cache belongs to exactly one immutable [takess]. A new capture, reset
/// or successful restore drops it. Writes (and their errors) still occur per slot.
pub(crate) struct Screenshot {
    image: std::sync::Arc<crate::Bitmap>,
    thumb: Option<Thumbnail>,
}
impl Screenshot {
    pub(crate) fn new(image: std::sync::Arc<crate::Bitmap>) -> Self {
        Self { image, thumb: None }
    }
    fn png(&mut self, size: (u32, u32)) -> Result<std::sync::Arc<Vec<u8>>> {
        if let Some(hit) = self.thumb.as_ref().filter(|entry| entry.size == size) {
            return Ok(hit.bytes.clone());
        }
        let rgba = screenshot_image(
            &self.image.rgba,
            (self.image.width, self.image.height),
            (0., 0.),
            size,
            AlphaMode::Straight,
        )
        .map_err(error)?;
        let bytes = std::sync::Arc::new(encode_slot_png(&rgba, size.0, size.1).map_err(error)?);
        if bytes.capacity() <= 1 << 20 {
            self.thumb = Some(Thumbnail {
                size,
                bytes: bytes.clone(),
            });
        }
        Ok(bytes)
    }
}
pub(crate) fn thumbnail(c: &mut Core, t: &Tag) -> Result<()> {
    if c.restoring {
        return Err("cannot save a screenshot during restore".into());
    }
    let Some(image) = &mut c.screenshot else {
        c.host.log(1, "savess requires takess");
        return Ok(());
    };
    let w = t.num("width", c.options.width as i32);
    let h = t.num("height", c.options.height as i32);
    if !(1..=8192).contains(&w) || !(1..=8192).contains(&h) {
        return Err("invalid screenshot size".into());
    }
    let png = image.png((w as u32, h as u32))?;
    let mut key = c.save_key(t.field("file"))?;
    if !key.rsplit('/').next().unwrap_or_default().contains('.') {
        key.push_str(".png");
    }
    c.saves
        .as_ref()
        .ok_or("save storage unavailable")?
        .write(&key, &png)
        .map_err(error)
}

/// The stage is a sparse mirror of NEXT. Implicit parent layers do not have
/// their own bucket, so descendants must be erased even for a missing key.
pub(crate) fn erase_stage(g: &mut Game, id: &str) {
    g.stage.remove(id);
    if !g.stage.is_empty() {
        g.stage
            .extract_if(scene::descendants(id), |_, _| true)
            .for_each(drop);
    }
}

pub(crate) fn move_stage(g: &mut Game, id: &str, dest: &str) {
    // Scene::rename has already checked disjointness, existence and budgets.
    erase_stage(g, dest);
    let root = g.stage.remove_entry(id);
    let children = g
        .stage
        .extract_if(scene::descendants(id), |_, _| true)
        .collect::<Vec<_>>();
    for (old, mut tags) in root.into_iter().chain(children) {
        let new = format!("{dest}{}", &old[id.len()..]);
        for t in &mut tags {
            t.fields.insert("id".into(), new.clone());
        }
        g.stage.insert(new, tags);
    }
}

// Rev3294 keeps ordinary finite moves as static properties in section 26.
// The exact phase lives in the runtime supplement. A deleting or infinite
// move still needs its command when a standard reader reconstructs the stage.
fn finite_endpoint(t: &Tag) -> Option<&'static str> {
    if t.name != "lytween" || (t.flag("delete", false) && !t.flag("sync", false)) {
        return None;
    }
    let (yoyo, repeat) = t.tween_repeats();
    (repeat >= 0).then_some(if yoyo && repeat % 2 == 1 {
        "from"
    } else {
        "to"
    })
}

fn endpoint_tag(t: &Tag, value: f32) -> Tag {
    Tag {
        name: "lyprop".into(),
        fields: Fields::from([
            ("id".into(), t.field("id").into()),
            (t.field("param").into(), value.to_string()),
        ]),
        line: -1,
        ..Tag::default()
    }
}

// Older slots kept the original finite command. Consume just the final
// coordinate, never run the old completion callback during replay.
fn normalize_saved_move(t: &mut Tag) -> Result<()> {
    if let Some(key) = finite_endpoint(t) {
        if !matches!(
            t.field("param"),
            "left" | "top" | "xscale" | "yscale" | "alpha" | "rotate"
        ) {
            return Err("invalid saved tween property".into());
        }
        *t = endpoint_tag(t, t.tween_endpoint(key, 0.)?);
    }
    Ok(())
}

const MAX_STAGE_COMMANDS: usize = 4096;
pub(crate) fn record(c: &mut Core, t: &Tag) {
    match t.name.as_str() {
        "lydel" | "animedel" | "lytweendel" if t.has("id") => {}
        "lyc" | "video" | "slider" | "lyprop" | "lyedit" | "anime" => {}
        "lytween" if c.game.scene.sequence.is_none() => {}
        _ => return,
    }
    let Ok(id) = scene::canonical_view(t.field("id")) else {
        return;
    };
    if matches!(
        t.name.as_str(),
        "lyc" | "video" | "slider" | "lydel" | "animedel"
    ) {
        erase_stage(&mut c.game, &id);
    }
    if !c.game.scene.in_next(&id) {
        return;
    }
    if t.name == "lytweendel" {
        if let Some(tags) = c.game.stage.get_mut(id.as_ref()) {
            tags.retain(|v| v.name != "lytween");
        }
        return;
    }
    let endpoint = finite_endpoint(t)
        .and_then(|_| c.game.scene.tween_destination(&id, t.field("param")))
        .map(|value| endpoint_tag(t, value));
    let tags = c.game.stage.entry(id.into_owned()).or_default();
    // Keep the overflow observable at save time without growing unboundedly.
    // A replacement or a deletion discards the entire history, including it.
    if tags.len() > MAX_STAGE_COMMANDS {
        return;
    }
    if t.name == "lytween" {
        tags.retain(|v| v.name != "lytween" || v.field("param") != t.field("param"));
    }
    let t = endpoint.as_ref().unwrap_or(t);
    if t.name == "lyprop" {
        if let Some(earlier) = tags.last_mut().filter(|v| v.name == "lyprop") {
            for (name, value) in &t.fields {
                if let Some(slot) = earlier.fields.get_mut(name) {
                    if slot != value {
                        slot.clone_from(value);
                    }
                } else {
                    earlier.fields.insert(name.clone(), value.clone());
                }
            }
            return;
        }
    }
    if t.name == "anime" && t.field("mode") == "init" {
        tags.retain(|v| v.name != "anime");
    }
    tags.push(t.clone());
}

// Start instants may precede the new process's time zero. Keep their
// distance modulo 2^64. Durations/delays are much shorter than half the
// counter range. Deadlines, in contrast, expire at zero as before.
pub(crate) fn origin(start: u64, saved: u64, now: u64) -> u64 {
    now.wrapping_sub(saved.wrapping_sub(start))
}
pub(crate) fn elapsed(now: u64, start: u64) -> Option<u64> {
    let elapsed = now.wrapping_sub(start);
    (elapsed <= i64::MAX as u64).then_some(elapsed)
}

pub(crate) fn shift(value: u64, old: u64, now: u64) -> u64 {
    if value >= old {
        now.saturating_add(value - old)
    } else {
        now.saturating_sub(old - value)
    }
}

// Absolute paths in a transported slot are labels, never host file names.
// Check the syntax before examining even the basename. An unpaired image
// must not be silently borrowed from another game.
enum ReplayImage {
    Required,
    Store,
    Missing,
    Local(String),
}

fn numbered_slot(stem: &str) -> bool {
    let stem = stem.to_ascii_lowercase();
    ["save", "slot", "quick", "qsave", "auto", "autosave"]
        .iter()
        .any(|prefix| {
            stem.strip_prefix(prefix).is_some_and(|n| {
                let n = n.strip_prefix(['_', '-']).unwrap_or(n);
                (1..=10).contains(&n.len()) && n.bytes().all(|b| b.is_ascii_digit())
            })
        })
}

// A foreign absolute path never grants access. For named restores, also
// recognize the exact save directory suffix of the slot being loaded.
// Do not search arbitrary siblings, or guess a directory for memory loads.
fn replay_image(c: &Core, file: &str, slot_dir: Option<&str>) -> Result<ReplayImage> {
    if file.len() > 1024 || file.is_empty() {
        return Ok(ReplayImage::Required);
    }
    let Some(store) = c.saves.as_deref() else {
        return Ok(ReplayImage::Required);
    };
    if let Some(key) = c.paths.save_image_key(file).map_err(error)? {
        let name = key.rsplit('/').next().unwrap_or_default();
        return Ok(
            if name
                .rsplit_once('.')
                .is_some_and(|(stem, ext)| !stem.is_empty() && ext.eq_ignore_ascii_case("png"))
                || numbered_slot(name)
            {
                ReplayImage::Store
            } else {
                ReplayImage::Required
            },
        );
    }
    let relative = match file.as_bytes() {
        [b'/', ..] => &file[1..],
        [drive, b':', b'/' | b'\\', ..] if drive.is_ascii_alphabetic() => &file[3..],
        _ => return Ok(ReplayImage::Required),
    };
    let path = resource_key(relative).map_err(error)?;
    let Some((old_dir, name)) = path.rsplit_once('/') else {
        return Ok(ReplayImage::Required);
    };
    let stem = match name.rsplit_once('.') {
        Some((base, ext)) if ext.eq_ignore_ascii_case("png") => base,
        Some(_) => return Ok(ReplayImage::Required),
        None => name,
    };
    if stem.is_empty() || stem.len() > 236 || stem.contains('.') {
        return Ok(ReplayImage::Required);
    }
    let same_dir = slot_dir.filter(|dir| {
        old_dir
            .strip_suffix(*dir)
            .is_some_and(|head| head.is_empty() || head.ends_with('/'))
    });
    let key = |base: &str, ext: &str| {
        let relative = match same_dir {
            Some(folder) => format!("{folder}/{base}.{ext}"),
            None => format!("{base}.{ext}"),
        };
        save_key(&relative).map_err(error)
    };
    // The exact owner wins even when corrupt. Only try one suffix when
    // there is no matching .dat. Numbered revisions are constrained to
    // PNGs and a numbered owner in this slot's own subdirectory.
    let mut owner = stem;
    let mut header = store.read_prefix(&key(stem, "dat")?, 16).map_err(error)?;
    if header.is_none() {
        let large = stem.strip_suffix("_l").filter(|base| !base.is_empty());
        let numbered = stem
            .rsplit_once('_')
            .filter(|(base, seq)| {
                same_dir.is_some()
                    && name.len() > stem.len()
                    && base.as_bytes().last().is_some_and(u8::is_ascii_digit)
                    && seq.len() == 6
                    && seq.bytes().all(|v| v.is_ascii_digit())
            })
            .map(|(base, _)| base);
        if let Some(base) = large.or(numbered) {
            owner = base;
            header = store.read_prefix(&key(base, "dat")?, 16).map_err(error)?;
        }
    }
    let paired = match header {
        Some(header) if is_native_bow_magic(&header, "BOWS") => true,
        Some(_) => return Ok(ReplayImage::Required),
        None if same_dir.is_none() && numbered_slot(owner) => false,
        None => return Ok(ReplayImage::Required),
    };
    let root = c
        .save_path
        .as_ref()
        .map_or("save", SaveDataPath::script_path);
    let prefix = root.trim_end_matches(['/', '\\']);
    let spelling = name
        .rsplit_once('.')
        .map(|(_, ext)| ext)
        .filter(|ext| !matches!(*ext, "png" | "PNG"));
    for ext in spelling.into_iter().chain(["png", "PNG"]) {
        let png = key(stem, ext)?;
        if store.read_prefix(&png, 1).map_err(error)?.is_some() {
            let mapped = format!("{prefix}/{png}");
            if paired
                && c.paths.save_image_key(&mapped).map_err(error)?.as_deref() == Some(png.as_str())
            {
                return Ok(ReplayImage::Local(mapped));
            }
            return Ok(ReplayImage::Required);
        }
    }
    // Keep an actual mounted image (or its error). Never probe the foreign
    // location or redirect an ordinary filename by its basename.
    if let Some(image) = scene::surface(c, path)? {
        return Ok(ReplayImage::Local(image.path));
    }
    Ok(ReplayImage::Missing)
}

// Only a missing optional thumbnail from a standard Section 26 is omitted.
// The image resolver distinguishes absence from decode, I/O and budget errors.
fn restore_lyc(
    c: &mut Core,
    t: &mut Tag,
    relocated: &mut BTreeMap<String, String>,
    slot_dir: Option<&str>,
) -> Result<bool> {
    let id = scene::canonical(t.field("id"))?;
    let fallback = t.has("width") && t.has("height") && t.has("color");
    match replay_image(c, t.field("file"), slot_dir)? {
        ReplayImage::Local(path) => {
            // A later lyprop can repeat the same transported image name.
            // Preserve the local binding in the replay recipe on re-save.
            relocated.insert(t.field("file").into(), path.clone());
            t.fields.insert("file".into(), path);
        }
        ReplayImage::Store if !fallback => {
            let Some(layer) = scene::available_image(c, t)? else {
                return missing_image(c, t);
            };
            c.game.scene.insert(id, layer)?;
            return Ok(true);
        }
        ReplayImage::Missing if !fallback => return missing_image(c, t),
        ReplayImage::Missing => {
            t.fields.remove("file");
        }
        _ => {}
    }
    scene::command(c, t)?;
    Ok(true)
}

fn missing_image(c: &Core, t: &Tag) -> Result<bool> {
    if t.has("mask") && scene::find_image(c, t.field("mask"))?.is_none() {
        return Err("missing mask image".into());
    }
    Ok(false)
}

fn orphaned_thumbnail(c: &Core, missing: &BTreeSet<String>, t: &Tag) -> Result<bool> {
    if missing.is_empty() {
        return Ok(false);
    }
    let id = scene::canonical(t.field("id"))?;
    Ok(missing.contains(&id)
        || (!c.game.scene.in_next(&id)
            && id
                .match_indices('.')
                .any(|(i, _)| missing.contains(&id[..i]))))
}

fn native(
    c: &mut Core,
    a: &BowSaveArchive,
    live: &scene::Scene,
    slot_dir: Option<&str>,
) -> Result<()> {
    let mut game = Game::new(&c.options);
    game.scene.inherit_shaders(live);
    game.script.started = true;
    game.script.active = from_caret(
        decode_bow_caret_section(a.find_section(3).ok_or("missing BOW caret")?).map_err(error)?,
    )?;
    if let Some(section) = a.find_section(4) {
        let calls = decode_bow_caret_vec_section(section).map_err(error)?;
        if calls.len() > 32 {
            return Err("too many BOW callers".into());
        }
        game.script.calls = calls.into_iter().map(from_caret).collect::<Result<_>>()?;
    }
    let scopes = game.script.calls.len();
    if let Some(section) = a.find_section(30) {
        let vars = decode_bow_variables_section(section).map_err(error)?;
        for (name, value) in vars.variables {
            if story_key(&name) {
                game.vars.set(&name, value.into(), false)?;
            }
        }
        for parts in vars.local_scopes.into_iter().take(scopes) {
            let [items, _, _] = parts;
            game.vars.locals.push(Default::default());
            for (k, v) in items {
                game.vars.set(&k, v.into(), true)?;
            }
        }
    }
    game.vars.locals.resize_with(scopes, Default::default);
    if let Some(section) = a.find_section(35) {
        game.script
            .set_auto_sync(decode_bow_string_vec_section(section).map_err(error)?)?;
    }
    if let Some(section) = a.find_section(58) {
        game.script.auto_stop_by_stop = Some(decode_bow_u8_section(section).map_err(error)? != 0);
    }
    if let Some(section) = a.find_section(36) {
        game.script.macros = decode_bow_string_vec_section(section).map_err(error)?;
    }
    for (id, key) in HANDLERS {
        if let Some(section) = a.find_section(id) {
            let name = decode_bow_string_section(section).map_err(error)?;
            if !name.is_empty() {
                game.script.handlers.insert(key.into(), name);
            }
        }
    }
    for (i, key) in EVENTS.iter().enumerate() {
        if let Some(section) = a.find_section(40 + i as u32) {
            let entry = decode_bow_block_section(section).map_err(error)?;
            if !entry.name.is_empty() {
                game.script.events.insert((*key).into(), entry.into());
            }
        }
    }
    if let Some(section) = a.find_section(77) {
        let tag = decode_bow_block_section(section).map_err(error)?;
        if !tag.name.is_empty() {
            game.script
                .events
                .insert("onwindowbutton".into(), tag.into());
        }
    }
    for (field, bank) in [
        (56, &mut game.bindings.decide),
        (78, &mut game.bindings.push),
        (83, &mut game.script.window_buttons),
    ] {
        if let Some(section) = a.find_section(field) {
            *bank = decode_bow_map_i32_block_section(section)
                .map_err(error)?
                .into_iter()
                .map(|(id, t)| (id, t.into()))
                .collect();
        }
    }
    game.script.validate_windows(false)?;
    if let Some(section) = a.find_section(65) {
        game.bindings.roles = decode_bow_key_config_section(section).map_err(error)?;
    }
    for (field, v) in [
        (1, &mut game.allow_auto),
        (2, &mut game.script.allow_skip),
        (6, &mut game.allow_rclick),
        (15, &mut game.allow_hide),
        (17, &mut game.allow_backlog),
        (57, &mut game.auto_stop_by_click),
        (68, &mut game.script.skip_unread),
        (71, &mut game.script.tracking),
        (72, &mut game.script.auto),
        (73, &mut game.script.skip),
        (74, &mut game.script.control_skip),
    ] {
        if let Some(s) = a.find_section(field) {
            *v = decode_bow_u8_section(s).map_err(error)? != 0;
        }
    }
    if let Some(section) = a.find_section(5) {
        game.autosave = decode_bow_i32_section(section).map_err(error)?;
    }
    if let Some(section) = a.find_section(81) {
        game.avoid.file = decode_bow_string_section(section).map_err(error)?;
    }
    if let Some(section) = a.find_section(82) {
        game.avoid.windowbutton = decode_bow_i32_section(section).map_err(error)?;
    }
    game.aliases = c.paths.snapshot();
    c.game = game;
    scene::Messages::import_bow(c, a)?;
    if let Some(section) = a.find_section(26) {
        let mut entries = decode_bow_map_string_block_vec_section(section)
            .map_err(error)?
            .into_iter()
            .collect::<Vec<_>>();
        entries.sort_by_key(|(id, _)| id.split('.').count());
        let mut missing = BTreeSet::new();
        // Keep the original parent-first, create-then-edit order. Publish a
        // replay recipe only for work actually applied to this new scene.
        let mut groups = Vec::with_capacity(entries.len());
        let mut relocated = BTreeMap::new();
        for (id, items) in entries {
            let mut tags = Vec::with_capacity(items.len());
            for item in items {
                let mut t = Tag::from(item);
                t.fields.entry("id".into()).or_insert_with(|| id.clone());
                match t.name.as_str() {
                    "lyc" => {
                        if !restore_lyc(c, &mut t, &mut relocated, slot_dir)? {
                            c.host.log(1, "saved screenshot no longer exists");
                            let key = scene::canonical(t.field("id"))?;
                            if !c.game.scene.in_next(&key) {
                                missing.insert(key);
                            }
                            continue;
                        }
                    }
                    "slider" => scene::command(c, &t)?,
                    "video" => media::replay_saved(c, &t)?,
                    _ => {}
                }
                if !missing.is_empty() && matches!(t.name.as_str(), "lyc" | "slider" | "video") {
                    missing.remove(&scene::canonical(t.field("id"))?);
                }
                tags.push(t);
            }
            groups.push((id, tags));
        }
        for (id, items) in groups {
            let mut applied = Vec::with_capacity(items.len());
            for mut t in items {
                if matches!(
                    t.name.as_str(),
                    "lyprop" | "lyevent" | "anime" | "lytween" | "lyedit"
                ) {
                    if orphaned_thumbnail(c, &missing, &t)? {
                        continue;
                    }
                    if t.name == "lyprop" && !relocated.is_empty() {
                        if let Some(file) = t.fields.get_mut("file") {
                            if let Some(local) = relocated.get(file.as_str()) {
                                file.clone_from(local);
                            }
                        }
                    }
                    normalize_saved_move(&mut t)?;
                    scene::command(c, &t)?;
                }
                applied.push(t);
            }
            if !applied.is_empty() {
                c.game.stage.insert(id, applied);
            }
        }
    }
    c.game.scene.flip();
    if a.find_section(28)
        .map(decode_bow_u8_section)
        .transpose()
        .map_err(error)?
        .unwrap_or(0)
        != 0
    {
        let bgm = decode_bow_block_section(a.find_section(29).ok_or("missing saved music")?)
            .map_err(error)?;
        if !bgm.name.is_empty() {
            media::replay_saved(c, &bgm.into())?;
        }
    }
    if let Some(section) = a.find_section(53) {
        for (_, sound) in decode_bow_map_string_block_section(section).map_err(error)? {
            if !sound.name.is_empty() {
                media::replay_saved(c, &sound.into())?;
            }
        }
    }
    Ok(())
}

fn restore_extra(
    c: &mut Core,
    mut extra: Supplement,
    paths: BTreeSet<std::sync::Arc<str>>,
) -> Result<()> {
    if !extra.game.random.validate()
        || extra.game.actors.len() > 256
        || extra.game.media.tracks.len() > 1024
    {
        return Err("invalid runtime supplement".into());
    }
    extra.game.script.validate_windows(true)?;
    if let Some(names) = extra.game.script.auto_sync_se.take() {
        extra.game.script.set_auto_sync(names)?;
    }
    if !extra.game.script.auto {
        extra.game.script.cancel_auto_waits();
    }
    // A shared save root was historically serialized as ".". Only that
    // sentinel, or a positively identified save-root alias, can change mounts.
    // Validate old values before rebinding. No host path comes from the slot.
    let target = save_alias_target(c);
    for (name, value) in &mut extra.game.aliases {
        if value == "." || extra.save_aliases.contains(name) {
            if value != "." {
                save_key(value).map_err(error)?;
            }
            *value = target.to_owned();
        }
    }
    c.paths
        .restore_snapshot(&extra.game.aliases)
        .map_err(error)?;
    for path in paths {
        if scene::image_size(c, &path)?.is_none() {
            return Err(format!("saved image missing: {path}"));
        }
    }
    for pos in extra
        .game
        .script
        .calls
        .iter_mut()
        .chain(std::iter::once(&mut extra.game.script.active))
    {
        if let Reason::Time(n) | Reason::Auto(n) = &mut pos.reason {
            *n = shift(*n, extra.clock, c.now);
        }
    }
    // Older supplements included tracks whose Stop was already accepted.
    extra.game.media.tracks.retain(|_, track| !track.stopping);
    for (channel, track) in &mut extra.game.media.tracks {
        if channel.starts_with("video:") {
            track.start = c.now;
            track.position = 0;
            track.layer_eof = false;
            track.finish = None;
        } else {
            track.start = origin(track.start, extra.clock, c.now);
        }
    }
    let mut mapping = BTreeMap::new();
    let requests = std::mem::take(&mut extra.game.actors);
    for commands in extra.game.stage.values_mut() {
        for t in commands {
            normalize_saved_move(t)?;
        }
    }
    c.game = extra.game;
    for (old, mut request) in requests {
        if request.id != old
            || request.files.is_empty()
            || request.files.len() > 32
            || request.width > 8192
            || request.height > 8192
        {
            return Err("invalid saved model request".into());
        }
        let bytes = extra.actor_states.get(&old).ok_or("missing E-mote state")?;
        let id = c.next_id()?;
        request.id = id;
        c.host.create_emote(&request)?;
        c.game.actors.insert(id, request);
        c.host.restore_emote(id, bytes)?;
        mapping.insert(old, id);
        let clock = extra.actor_clocks.get(&old).copied().unwrap_or(0);
        c.actor_clock.insert(
            id,
            if clock == 0 {
                0
            } else {
                (c.now as u32).wrapping_sub((extra.clock as u32).wrapping_sub(clock))
            },
        );
    }
    c.game.scene.restore_sources(
        &mapping,
        scene::ThumbnailRestore {
            store: c.saves.as_deref(),
            host: &*c.host,
            thumbnails: &c.thumbnails,
            loaded: BTreeMap::new(),
        },
    )?;
    c.game.scene.reconnect_listeners(extra.shared_listeners)?;
    c.game.scene.reconnect(extra.shared, extra.clock, c.now)?;
    Ok(())
}

struct LuaCheckpoint {
    filter_charset: EngineCharset,
    outputs: vm::FloatCheckpoint,
    graph: selenis_lua_snapshot::Checkpoint,
    files: crate::services::FileCheckpoint,
    named: Vec<(&'static str, Value)>,
}

impl LuaCheckpoint {
    fn capture(lua: &Lua) -> mlua::Result<Self> {
        let files = crate::services::FileCheckpoint::capture(lua)?;
        let mut named = Vec::with_capacity(5);
        for key in [
            "selenis.filter",
            "selenis.log",
            "selenis.event",
            "selenis.commands",
            "selenis.sliders",
        ] {
            let value = lua.named_registry_value::<Value>(key)?;
            named.push((key, value));
        }
        let graph = selenis_lua_snapshot::Checkpoint::capture(lua, &named)?;
        Ok(Self {
            filter_charset: read(lua, |c| c.filter_charset),
            outputs: vm::FloatCheckpoint::capture(lua),
            graph,
            files,
            named,
        })
    }

    fn restore(self, lua: &Lua) -> mlua::Result<()> {
        // A tag filter and the charset of the chunk that installed it are one binding.
        edit(lua, |c| c.filter_charset = self.filter_charset);
        self.outputs.restore();
        let refs = vm::finish_refs(lua, false);
        self.files.restore()?;
        self.graph.restore(lua)?;
        for (key, value) in self.named {
            lua.set_named_registry_value(key, value)?;
        }
        refs
    }
}

fn validate_script(lua: &Lua) -> Result<()> {
    let positions = read(lua, |c| {
        let s = &c.game.script;
        s.calls
            .iter()
            .chain(std::iter::once(&s.active))
            .map(|p| (p.file.clone(), p.index, p.status, p.queue.len()))
            .collect::<Vec<_>>()
    });
    if positions.len() > 33 || read(lua, |c| c.game.vars.locals.len() + 1 != positions.len()) {
        return Err("saved caller and scope depths disagree".into());
    }
    for (file, index, status, length) in positions {
        if !matches!(status, 0..=6 | 15) || length > 4096 {
            return Err("invalid saved script status or queue".into());
        }
        if file.is_empty() {
            if index != 0 {
                return Err("cannot seek in an event frame".into());
            }
            continue;
        }
        let id =
            script::ensure(lua, &file)?.ok_or_else(|| format!("missing saved script {file}"))?;
        if read(lua, |c| {
            c.programs.get(&id).is_none_or(|p| index > p.blocks.len())
        }) {
            return Err("saved script index out of range".into());
        }
        if id != file {
            edit(lua, |c| {
                let s = &mut c.game.script;
                for pos in s.calls.iter_mut().chain(std::iter::once(&mut s.active)) {
                    if pos.file == file {
                        pos.file = id.clone();
                    }
                }
            });
        }
    }
    read(lua, |c| {
        let g = &c.game;
        g.scene.validate()?;
        if g.vars
            .main
            .keys()
            .chain(g.vars.locals.iter().flat_map(|m| m.keys()))
            .any(|k| !name_ok(k))
        {
            return Err("invalid saved variable".into());
        }
        if g.script
            .handlers
            .values()
            .any(|name| name.len() > 1024 || name.contains('\0'))
        {
            return Err("invalid saved event".into());
        }
        Ok(())
    })
}

fn check_restore_allowed(lua: &Lua) -> Result<()> {
    if read(lua, |c| {
        c.in_save
            || c.restoring
            || c.cover.is_some()
            || c.dialog.is_some()
            || c.game.script.fullscreen.is_some()
    }) {
        return Err("nested slot operation or active modal".into());
    }
    Ok(())
}

fn transaction(
    lua: &Lua,
    command: Option<&Tag>,
    checkpoint: LuaCheckpoint,
    prepare: impl FnOnce(&scene::Scene) -> Result<()>,
) -> Result<()> {
    let (old_fonts, old_response) = read(lua, |c| (c.font_atlas.clone(), c.http_response.clone()));
    vm::begin_refs(lua, read(lua, |c| c.serial));
    let (old, old_clock, programs, paths, input, preloads, pins, old_screen, old_archive) =
        edit(lua, |c| {
            // A script can [flip] and [load] before the host asks for a frame.
            if command.is_some() {
                c.refresh_frame();
            }
            c.restoring = true;
            let mut old = std::mem::replace(&mut c.game, Game::new(&c.options));
            c.restore_bank = c.host.media_restore();
            if c.restore_bank.is_none() {
                old.media = old.media.snapshot(&*c.host);
            }
            (
                old,
                std::mem::take(&mut c.actor_clock),
                c.programs.clone(),
                c.paths.clone(),
                std::mem::take(&mut c.input),
                std::mem::take(&mut c.preloads),
                std::mem::take(&mut c.pins),
                c.screenshot.take(),
                c.persisted.take(),
            )
        });
    edit(lua, |c| {
        c.game.vars.main.extend(
            old.vars
                .main
                .iter()
                .filter(|(k, _)| persistent(k))
                .map(|(k, v)| (k.clone(), v.clone())),
        );
        c.game.reads = old.reads.clone();
    });
    let file = command.map(|tag| tag.field("file"));
    let mut outgoing_actors = BTreeSet::new();
    let outcome = prepare(&old.scene)
        .and_then(|_| validate_script(lua))
        .and_then(|_| {
            if let Some(path) = file.filter(|_| {
                read(lua, |c| {
                    c.game
                        .script
                        .handlers
                        .get("onLoad")
                        .is_some_and(|v| !v.is_empty())
                })
            }) {
                // onLoad may issue a transition directly or enqueue one for the
                // rest of this tick. No frame of the restored menu was displayed.
                edit(lua, |c| {
                    c.game.scene.begin_load_output(&old.scene, &*c.host)
                });
                let fields = Fields::from([("file".into(), path.into())]);
                vm::notify(lua, "onLoad", Some(&fields))?;
                validate_script(lua)?;
            }
            edit(lua, |c| {
                // A saved transition or one started by onLoad already owns the
                // output. Do not nest another wait or discard its captured draws.
                if let Some(t) =
                    command.filter(|t| t.has("type") && c.game.scene.transition.is_none())
                {
                    scene::transition(c, t, Some(&old.scene))?;
                    media::retire_layers(c)?;
                }
                // A callback transition and a later same-tick transition both
                // need their outgoing actor handles until the frozen draw retires.
                for id in c.game.scene.outgoing_actors() {
                    if old.actors.contains_key(&id) {
                        outgoing_actors.insert(id);
                    } else if !c.game.actors.contains_key(&id) {
                        return Err("missing outgoing actor".into());
                    }
                }
                if c.game.actors.len() + outgoing_actors.len() > 256 {
                    return Err("load transition exceeds actor budget".into());
                }
                c.game.scene.refresh(c.now);
                let bank = c.restore_bank.take();
                let legacy = bank.is_none();
                c.game.media.activate(&*c.host, &old.media, bank)?;
                if legacy {
                    c.game.scene.resolve_video_sizes(&*c.host);
                }
                Ok(())
            })
        });
    if let Err(e) = outcome {
        edit(lua, |c| {
            for id in c.game.actors.keys() {
                c.host.drop_emote(*id);
            }
            c.restore_bank = None;
            c.game = old;
            c.actor_clock = old_clock;
            c.programs = programs;
            c.paths = paths;
            c.input = input;
            c.preloads = preloads;
            c.pins = pins;
            c.screenshot = old_screen;
            c.persisted = old_archive;
            c.restoring = false;
        });
        let service_rollback = edit(lua, |c| {
            c.http_response = old_response;
            let changed = match (&c.font_atlas, &old_fonts) {
                (None, None) => false,
                (Some(a), Some(b)) => !std::sync::Arc::ptr_eq(a, b),
                _ => true,
            };
            if changed {
                c.host.install_font_atlas(old_fonts.clone())?;
                c.font_atlas = old_fonts;
            }
            Ok::<(), String>(())
        });
        if let Err(rollback) = checkpoint.restore(lua) {
            return Err(format!("{e}, Lua rollback failed: {rollback}"));
        }
        if let Err(rollback) = service_rollback {
            return Err(format!("{e}, font cache rollback failed: {rollback}"));
        }
        return Err(e);
    }
    vm::finish_refs(lua, true).map_err(error)?;
    edit(lua, |c| {
        for (id, actor) in old.actors {
            if outgoing_actors.contains(&id) {
                // The transition owns only the frozen pose. Do not transfer
                // its script/clock ownership into the new game.
                c.game.actors.insert(id, actor);
            } else {
                c.host.drop_emote(id);
            }
        }
        c.load_actors = outgoing_actors;
        c.restoring = false;
        c.host
            .prefetch_surface(c.preloads.front().map(String::as_str));
        // Only a legacy host can supply missing video dimensions this late.
        c.game.scene.refresh(c.now);
    });
    Ok(())
}

/// A log jump is a continuation in the same VM. Decode the same checked
/// in-memory BOWS envelope as a regular load, without a named slot, user
/// hooks or retiring actor handles that the current Lua tables still own.
pub(crate) fn rebuild_debug(lua: &Lua) -> Result<()> {
    let bytes = save(lua, None)?;
    let archive = decode_bow_archive(&bytes, "BOWS").map_err(error)?;
    let extra = pixels::decode(&archive)?.ok_or("incomplete live reconstruction")?;
    drop(archive);
    edit(lua, |c| {
        let mut staged = extra.game;
        let identity = staged.actors.keys().map(|&id| (id, id)).collect();
        staged.scene.restore_sources(
            &identity,
            scene::ThumbnailRestore {
                store: c.saves.as_deref(),
                host: &*c.host,
                thumbnails: &c.thumbnails,
                loaded: BTreeMap::new(),
            },
        )?;
        staged.scene.finish_debug_images(c)?;
        staged.scene.reconnect_listeners(extra.shared_listeners)?;
        staged.scene.reconnect(extra.shared, extra.clock, c.now)?;
        staged.media.finish_debug_audio(c.now, &c.game.vars)?;
        // There are no fallible operations after changing the mixer.
        let bank = c.host.media_restore();
        let old = if bank.is_none() {
            c.game.media.snapshot(&*c.host)
        } else {
            Default::default()
        };
        staged.media.activate(&*c.host, &old, bank)?;
        c.game.media = staged.media;
        c.game.scene = staged.scene;
        if c.game.script.active.status == 4 {
            c.game.script.active.status = 0;
            c.game.script.active.reason = Reason::None;
        }
        Ok(())
    })
}

// Section 26 has already been indexed by the wire reader. Offer a bounded
// immutable batch before parsing the supplement. These are only hints: a
// different alias, a save-relative file or an unavailable image still takes
// the exact same path during ordered restore.
fn restore_image_keys(c: &Core, a: &BowSaveArchive) -> BTreeSet<std::sync::Arc<str>> {
    let mut hints = BTreeSet::new();
    let Some(stage) = a.find_section(26) else {
        return hints;
    };
    for request in bow_layer_image_hints(stage) {
        let Ok(Some(mut key)) = c.resolve(request) else {
            continue;
        };
        if !matches!(c.paths.save_image_key(&key), Ok(None)) {
            continue;
        }
        let n = key.len();
        for suffix in crate::SURFACE_SUFFIXES {
            if n + suffix.len() > 1024 {
                break;
            }
            key.truncate(n);
            key.push_str(suffix);
            if c.assets.contains(&key) {
                hints.insert(std::sync::Arc::from(key.as_str()));
                break;
            }
        }
    }
    hints
}

pub(crate) fn load(lua: &Lua, bytes: &[u8], command: Option<&Tag>) -> Result<()> {
    restore_archive(lua, bytes, command, None)
}
fn restore_archive(
    lua: &Lua,
    bytes: &[u8],
    command: Option<&Tag>,
    slot_dir: Option<&str>,
) -> Result<()> {
    let mut a = decode_bow_archive(bytes, "BOWS").map_err(error)?;
    check_restore_allowed(lua)?;
    let (host, hints) = read(lua, |c| (c.host.clone(), restore_image_keys(c, &a)));
    let mut warm = if hints.is_empty() {
        None
    } else {
        host.prefetch_restore(&hints)
    };
    // Decode before capturing Lua. A corrupt supplement never needs a
    // checkpoint and no partially decoded state is exposed to the host.
    let supplement = pixels::decode(&a)?;
    let paths = supplement
        .as_ref()
        .map(|s| s.game.scene.resources())
        .unwrap_or_default();
    // Some archives name resources only in the supplement. Never evict an
    // active async bind or schedule a second concurrent restore request.
    if warm.is_none() && !paths.is_empty() && paths != hints {
        warm = host.prefetch_restore(&paths);
    }
    let _warm = warm;
    let checkpoint = LuaCheckpoint::capture(lua).map_err(error)?;
    a.sections
        .retain(|s| !matches!(s.tag, SUPPLEMENT | pixels::PIXEL_STATE));
    // Clear touch edges and gestures on load, but keep the input policy
    // installed at boot. onLoad may still override it. A reset boots anew.
    let (touch_limit, flick, focused) = read(lua, |c| {
        (c.input.touch_limit, c.input.flick, c.input.focused)
    });
    transaction(lua, command, checkpoint, |live| {
        edit(lua, |c| -> Result<()> {
            c.input.touch_limit = touch_limit;
            c.input.flick = flick;
            c.input.focused = focused;
            let keep = std::mem::take(&mut c.game.vars.main);
            let reads = std::mem::take(&mut c.game.reads);
            if let Some(extra) = supplement {
                restore_extra(c, extra, paths)?;
                if command.is_some() {
                    c.game.media.prepare_named_load(&c.game.script);
                }
            } else {
                native(c, &a, live, slot_dir)?;
            }
            c.game.vars.main.extend(keep);
            c.game.reads = reads;
            c.game.vars.set(
                "s.status.automode",
                i32::from(c.game.script.auto).into(),
                false,
            )?;
            c.game.vars.set(
                "s.status.commandskip",
                i32::from(c.game.script.skip).into(),
                false,
            )?;
            c.game.vars.set(
                "s.status.controlskip",
                i32::from(c.game.script.control_skip).into(),
                false,
            )?;
            c.persisted = Some(a);
            Ok(())
        })
    })
}

pub(crate) fn load_file(lua: &Lua, t: &Tag) -> Result<()> {
    let file = t.field("file");
    if file.is_empty() {
        return Err("load requires file".into());
    }
    check_restore_allowed(lua)?;
    // Named disk loads checkpoint the independent global and read domains
    // before opening the slot. Memory restores and history seeks never do.
    read(lua, write_globals)?;
    let (bytes, slot) = read(lua, |c| -> Result<_> {
        if let Some(store) = &c.saves {
            let key = c.save_key(file)?;
            if let Some(bytes) = store.read(&key).map_err(error)? {
                return Ok((bytes, Some(save_key(&key).map_err(error)?)));
            }
        }
        if let Some(data) = c.read(&format!("save/{file}"))? {
            return Ok((data, None));
        }
        c.read(file)?
            .map(|data| (data, None))
            .ok_or_else(|| format!("save not found: {file}"))
    })?;
    let folder = slot
        .as_deref()
        .and_then(|key| key.rsplit_once('/'))
        .map(|(dir, _)| dir);
    restore_archive(lua, &bytes, Some(t), folder)
}

pub(crate) fn reset(lua: &Lua) -> Result<()> {
    read(lua, write_globals)?;
    check_restore_allowed(lua)?;
    let checkpoint = LuaCheckpoint::capture(lua).map_err(error)?;
    transaction(lua, None, checkpoint, |_| {
        let boot = edit(lua, |c| {
            c.programs.clear();
            c.paths = MagicPaths::default();
            if let Some(save) = &c.save_path {
                c.paths.set_save_data_path(save.clone());
            }
            c.boot.clone()
        });
        if selenis_content::is_lua_entry(&boot) {
            let src = read(lua, |c| c.read(&boot))?.ok_or("missing Lua boot")?;
            edit(lua, |c| c.game.script.started = true);
            vm::execute(lua, &boot, &src)
        } else {
            let id = script::ensure(lua, &boot)?.ok_or("missing reset program")?;
            edit(lua, |c| c.game.script.select(id, 0, false))
        }
    })
}

#[cfg(test)]
mod save_projection_tests {
    use super::*;
    #[test]
    fn projected_game_matches_the_owned_wire_image_and_keeps_live_state() {
        let mut game = Game::new(&crate::Options::default());
        game.vars.main.insert("message".into(), "値".into());
        game.vars.main.insert("g.flag".into(), 13.into());
        game.vars.main.insert("t.local".into(), 5.into());
        game.vars
            .locals
            .push(crate::vars::Bank::from([("index".into(), 7.into())]));
        game.reads.entry("first".into()).or_default().insert(99);
        game.stage.insert(
            "1".into(),
            vec![Tag {
                name: "lyc".into(),
                ..Default::default()
            }],
        );
        game.script.active.status = 1;
        game.auto_stop_by_click = false;
        let mut old = game.clone();
        old.script.archived_wait = true;
        old.vars.main.retain(|k, _| story_key(k));
        old.reads.clear();
        old.media = game.media.saved(&());
        let view = SaveGame::snapshot(&game, &());
        assert!(matches!(view.scene, std::borrow::Cow::Borrowed(_)));
        assert_eq!(
            serde_json::to_vec(&old).unwrap(),
            serde_json::to_vec(&view).unwrap()
        );
        assert!(game.reads["first"].contains(&99));
        assert!(game.vars.main.contains_key("g.flag"));
        assert!(!game.script.archived_wait);
    }

    #[test]
    fn new_capture_never_reuses_a_previous_slot_or_size() {
        use std::sync::Arc;
        let image = |p: u8| {
            Arc::new(crate::Bitmap {
                width: 4,
                height: 4,
                rgba: vec![p; 64].into(),
            })
        };
        let mut a = Screenshot::new(image(255));
        let white = a.png((2, 2)).unwrap();
        assert!(Arc::ptr_eq(&white, &a.png((2, 2)).unwrap()));
        assert_ne!(white, a.png((1, 2)).unwrap());
        assert_eq!(white, a.png((2, 2)).unwrap());
        let mut b = Screenshot::new(image(120));
        assert_ne!(white, b.png((2, 2)).unwrap());
        assert!(b.png((0, 2)).is_err());
        b.png((514, 514)).unwrap();
        assert!(b.thumb.as_ref().is_none_or(|t| t.size != (514, 514)));
    }

    #[test]
    fn extension_and_native_order_survive_replacement() {
        let mut old = make_default_bows_archive();
        let unknown = encode_bow_string_section(370, "preserved").unwrap();
        old.set_section(unknown.clone());
        let mut want = old.clone();
        old.set_section(encode_bow_u8_section(SUPPLEMENT, 1).unwrap());
        old.set_section(encode_bow_u8_section(pixels::PIXEL_STATE, 1).unwrap());
        let mut updated = BowSaveArchive::default();
        for n in [40, 12, 19, 29, 17, 371] {
            let s = encode_bow_i32_section(n, 42).unwrap();
            want.set_section(s.clone());
            updated.set_section(s);
        }
        let new = overlay_sections(&old, updated);
        assert_eq!(new, want);
        assert_eq!(new.find_section(370).unwrap(), &unknown);
        assert!(old.find_section(SUPPLEMENT).is_some());
    }
    #[test]
    fn borrowed_blocks_keep_key_order_and_binary_escapes() {
        let raw = lossless_text(&[0xff, 0, 128, 13]);
        let tag = Tag {
            name: "lyevent".into(),
            line: -2,
            fields: Fields::from([("id".into(), "x".into()), ("mode".into(), raw)]),
            ..Default::default()
        };
        let mut owned = wire_tag(&tag);
        owned.parameters.insert("id".into(), "a".into());
        let base = encode_bow_map_string_block_vec_section(
            26,
            &BTreeMap::from([("a".to_string(), vec![owned])]),
        )
        .unwrap();
        let got = encode_bow_block_groups(
            26,
            std::iter::once(("a", std::iter::once(layer_command(&tag, "a")))),
        )
        .unwrap();
        assert_eq!(got, base);
        assert_eq!(tag.field("id"), "x");
    }
}
