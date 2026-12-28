// SPDX-License-Identifier: GPL-3.0-or-later
//! A single caret and its FIFO are moved into a caller frame on transfer.
//! Program text is immutable after its loader Lua blocks have run.
use crate::{
    error,
    vm::{edit, execute, read},
    Fields, Result, Status, Tag,
};
use mlua::Lua;
use serde::{Deserialize, Serialize};
use std::{
    collections::{BTreeMap, VecDeque},
    sync::Arc,
};

#[derive(Debug)]
pub(crate) struct Program {
    pub blocks: Vec<Arc<Tag>>,
    pub labels: BTreeMap<String, usize>,
}

#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub(crate) enum Reason {
    #[default]
    None,
    Time(u64),
    Auto(u64),
    Sound(String),
    Video(String),
    Text(bool),
    Tween(String),
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub(crate) struct Caret {
    pub file: String,
    pub index: usize,
    pub status: i32,
    pub reason: Reason,
    pub queue: VecDeque<Arc<Tag>>,
    pub queue_bytes: usize,
    pub already_read: bool,
    pub last: Option<Arc<Tag>>,
}

impl Caret {
    pub fn enqueue(&mut self, tag: Tag) -> Result<()> {
        let size = tag.size();
        if self.queue.len() >= 4096 || self.queue_bytes.saturating_add(size) > 4 << 20 {
            return Err("script command queue full".into());
        }
        self.queue.push_back(Arc::new(tag));
        self.queue_bytes += size;
        Ok(())
    }
    fn pop(&mut self) -> Option<Arc<Tag>> {
        let item = self.queue.pop_front()?;
        self.queue_bytes = self.queue_bytes.saturating_sub(item.size());
        Some(item)
    }
    pub fn wait(&mut self, decision: bool, reason: Reason) {
        self.status = if decision { 1 } else { 4 };
        self.reason = reason;
    }
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub(crate) struct Script {
    pub started: bool,
    pub quit: bool,
    pub active: Caret,
    pub calls: Vec<Caret>,
    pub macros: Vec<String>,
    // Compatibility field for early SR01 readers. Runtime edges belong to
    // the active caret, never to a second process-wide wait state.
    #[serde(skip_deserializing, rename = "click_waiting")]
    pub archived_wait: bool,
    pub auto: bool,
    // Absent in early SR01. An explicit empty syncse still names the
    // unnamed SE channel; omitting syncse retains the previous setting.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub auto_sync_se: Option<Vec<String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub auto_stop_by_stop: Option<bool>,
    pub skip: bool,
    #[serde(default)]
    pub control_skip: bool,
    pub allow_skip: bool,
    pub skip_unread: bool,
    // SR01 stores the originating file for diagnostics. The signed target
    // itself is engine-wide and is compared only at a real wait boundary.
    pub debug_target: Option<(String, i32)>,
    pub tracking: bool,
    pub handlers: Fields,
    pub events: BTreeMap<String, Tag>,
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    pub window_buttons: BTreeMap<i32, Tag>,
    pub deferred: VecDeque<Tag>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub held_events: Vec<Tag>,
    pub fullscreen: Option<(i32, i32)>,
    pub hidden_status: Option<i32>,
    pub backlog_status: Option<i32>,
}

impl Script {
    const WINDOW: &'static str = "onwindowbutton";

    // The default registration and button 0 (close) are different entries.
    // Only a native window producer may dispatch them. In particular this
    // registry does not take over the Android Back key.
    fn window_key(t: &Tag) -> Option<i32> {
        t.has("button").then(|| t.num("button", 0))
    }

    pub(crate) fn set_window(&mut self, t: &Tag) -> Result<()> {
        let key = Self::window_key(t);
        if t.name == "delonwindowbutton" {
            if let Some(button) = key {
                self.window_buttons.remove(&button);
            } else {
                self.events.remove(Self::WINDOW);
            }
            return Ok(());
        }
        let mut entry = t.clone();
        if t.has("label") && !t.has("file") {
            entry.fields.insert("file".into(), self.active.file.clone());
        }
        // Validate the proposed set before replacing an existing handler.
        Self::check_windows(
            self.window_entries()
                .filter(|(k, _)| *k != key)
                .chain(std::iter::once((key, &entry))),
        )?;
        if let Some(button) = key {
            self.window_buttons.insert(button, entry);
        } else {
            self.events.insert(Self::WINDOW.into(), entry);
        }
        Ok(())
    }
    fn window_entries(&self) -> impl Iterator<Item = (Option<i32>, &Tag)> {
        self.events
            .get(Self::WINDOW)
            .map(|t| (None, t))
            .into_iter()
            .chain(self.window_buttons.iter().map(|(k, t)| (Some(*k), t)))
    }
    fn check_windows<'a>(entries: impl Iterator<Item = (Option<i32>, &'a Tag)>) -> Result<()> {
        let mut remaining = 4usize << 20;
        for (index, (key, entry)) in entries.enumerate() {
            if entry.name != "setonwindowbutton" || Self::window_key(entry) != key {
                return Err("invalid window button registration".into());
            }
            if index >= 1024 {
                return Err("window button limit exceeded".into());
            }
            remaining = remaining
                .checked_sub(entry.size())
                .ok_or("window button payload limit exceeded")?;
        }
        Ok(())
    }
    pub(crate) fn validate_windows(&mut self, legacy: bool) -> Result<()> {
        // Early SR01 and SR02 retained only the last event, even if keyed.
        if legacy {
            if let Some(button) = self.events.get(Self::WINDOW).and_then(Self::window_key) {
                if self.window_buttons.contains_key(&button) {
                    return Err("ambiguous window button registration".into());
                }
                if let Some(t) = self.events.remove(Self::WINDOW) {
                    self.window_buttons.insert(button, t);
                }
            }
        }
        Self::check_windows(self.window_entries())
    }

    pub fn status(&self) -> Status {
        if self.quit {
            return Status::Quit;
        }
        if !self.started {
            return Status::Idle;
        }
        match self.active.status {
            0 => Status::Running,
            3 => Status::Stopped,
            15 => Status::Finished,
            _ => Status::Waiting,
        }
    }
    /// Admit a whole stage at once. A growing transition must not keep
    /// cloning unbounded listener payloads from successive pointer samples.
    pub fn hold(&mut self, events: Vec<Tag>) -> Result<()> {
        if events.is_empty() {
            return Ok(());
        }
        if self.held_events.len().saturating_add(events.len()) > 1024
            || self
                .held_events
                .iter()
                .chain(&events)
                .map(Tag::size)
                .sum::<usize>()
                > 4 << 20
        {
            return Err("transition listener budget exceeded".into());
        }
        self.held_events.extend(events);
        Ok(())
    }

    pub fn post_listener(&mut self, t: Tag, transition: bool) -> Result<()> {
        if transition {
            return self.hold(vec![t]);
        }
        if self.deferred.len() >= 4096 {
            return Err("deferred event queue full".into());
        }
        self.deferred.push_back(t);
        Ok(())
    }

    pub fn select(&mut self, file: String, index: usize, call: bool) -> Result<()> {
        if call && self.calls.len() >= 32 {
            return Err("call depth exceeds 32".into());
        }
        let prior = std::mem::replace(
            &mut self.active,
            Caret {
                file,
                index,
                ..Caret::default()
            },
        );
        if call {
            self.calls.push(prior);
        }
        self.started = true;
        self.quit = false;
        Ok(())
    }
    pub fn set_status(&mut self, n: i32) -> Result<()> {
        if !matches!(n, 0 | 1 | 3 | 4 | 15) {
            return Err(format!("unsupported script status {n}"));
        }
        self.active.status = n;
        Ok(())
    }
    pub fn returning(&mut self) -> bool {
        if let Some(caller) = self.calls.pop() {
            self.active = caller;
            return true;
        }
        self.active.status = 15;
        self.active.reason = Reason::None;
        self.active.queue.clear();
        self.active.queue_bytes = 0;
        false
    }
    pub fn debug_index(&self) -> i32 {
        self.debug_target.as_ref().map_or(0, |(_, index)| *index)
    }
    pub fn set_auto_sync(&mut self, names: Vec<String>) -> Result<()> {
        if names.len() > 1024 || names.iter().any(|name| name.len() > 1024) {
            return Err("automode syncse exceeds audio channel limits".into());
        }
        self.auto_sync_se = Some(names);
        Ok(())
    }
    pub fn cancel_auto_waits(&mut self) {
        for caret in self
            .calls
            .iter_mut()
            .chain(std::iter::once(&mut self.active))
        {
            if matches!(caret.reason, Reason::Auto(_)) {
                caret.reason = Reason::None;
            }
        }
    }
    pub fn skipping(&self) -> bool {
        self.debug_target.is_some()
            || (self.allow_skip
                && (self.control_skip
                    || (self.skip && (self.skip_unread || self.active.already_read))))
    }
}

/// Loader callbacks can synchronously enter the engine. Never retain a mutable
/// app-data borrow or map entry across a call into Lua.
pub(crate) fn ensure(lua: &Lua, requested: &str) -> Result<Option<String>> {
    let id = if requested.is_empty() {
        read(lua, |c| c.game.script.active.file.clone())
    } else {
        requested.to_string()
    };
    if id.is_empty() {
        return Ok(None);
    }
    if id.len() > 1024 || id.contains('\0') {
        return Err("invalid script name".into());
    }
    let candidates = selenis_content::script_candidates(id);
    for file in &candidates {
        if read(lua, |c| c.programs.contains_key(file)) {
            return Ok(Some(file.clone()));
        }
    }
    if read(lua, |c| c.loading) {
        return Err("nested uncached script loading".into());
    }
    let mut document = None;
    for file in candidates {
        let loaded = read(lua, |c| -> Result<_> {
            let Some(key) = c.resolve(&file)? else {
                return Ok(None);
            };
            let Some(bytes) = c.assets.read(&key).map_err(error)? else {
                return Ok(None);
            };
            let doc = selenis_content::decode_script_with_ini(
                &bytes,
                &key,
                c.options.charset,
                c.tag_ini.as_ref(),
            )
            .map_err(|e| format!("{key}: {e}"))?;
            Ok(Some((key, doc)))
        })?;
        if let Some((key, doc)) = loaded {
            document = Some((file, key, doc));
            break;
        }
    }
    let Some((file, key, doc)) = document else {
        return Ok(None);
    };
    if doc.labels.values().any(|idx| *idx > doc.blocks.len()) {
        return Err("invalid script label target".into());
    }
    let mut blocks = Vec::with_capacity(doc.blocks.len());
    let mut chunks = Vec::new();
    for raw in doc.blocks {
        let mut tag = Tag::from(raw);
        if tag.name == "lua" && !tag.loaded {
            let code = std::mem::take(tag.fields.entry("script".into()).or_default());
            chunks.push((tag.line, code, tag.cp932));
            tag.loaded = true;
        }
        blocks.push(Arc::new(tag));
    }
    edit(lua, |c| c.loading = true);
    for (line, code, cp932) in chunks {
        let charset = if cp932 {
            selenis_content::EngineCharset::Cp932
        } else {
            selenis_content::EngineCharset::Utf8
        };
        let status = selenis_content::engine_from_utf8(charset, &code)
            .map_err(error)
            .and_then(|src| crate::vm::with_charset(lua, charset, || execute(lua, &key, &src)));
        if let Err(e) = status {
            read(lua, |c| {
                c.host.log(1, &format!("{file}({line}): [Lua] {e}"))
            });
        }
    }
    edit(lua, |c| {
        c.loading = false;
        c.programs.insert(
            file.clone(),
            Arc::new(Program {
                blocks,
                labels: doc.labels,
            }),
        );
    });
    Ok(Some(file))
}

pub(crate) fn transfer(
    lua: &Lua,
    file: &str,
    label: &str,
    call: bool,
    args: Option<&Fields>,
) -> Result<bool> {
    if read(lua, |c| c.loading || c.game.scene.transition.is_some()) {
        return Err("transfer during program load or transition".into());
    }
    let Some(file) = ensure(lua, file)? else {
        return Ok(false);
    };
    let target = if label.is_empty() {
        Some(0)
    } else {
        read(lua, |c| c.programs.get(&file)?.labels.get(label).copied())
    };
    let Some(index) = target else {
        return Ok(false);
    };
    let locals = if let Some(fields) = args {
        if fields.keys().any(|k| !crate::expression::name_ok(k)) {
            return Err("invalid macro argument".into());
        }
        fields
            .iter()
            .map(|(k, v)| (k.clone(), v.clone().into()))
            .collect()
    } else {
        BTreeMap::new()
    };
    edit(lua, |c| {
        c.game.script.select(file, index, call)?;
        if call {
            c.game.vars.locals.push(locals);
        }
        Ok(true)
    })
}

pub(crate) fn try_macro(lua: &Lua, tag: &Tag) -> Result<bool> {
    let files = read(lua, |c| c.game.script.macros.clone());
    for file in files.iter().rev() {
        if transfer(lua, file, &tag.name, true, Some(&tag.fields))? {
            return Ok(true);
        }
    }
    Ok(false)
}

pub(crate) fn conditional(lua: &Lua, tag: &Tag) -> Result<()> {
    if tag.name != "\x0bgoto" && tag.num("estimate", 0) != 0 {
        return Ok(());
    }
    let index = usize::try_from(tag.num("\x0bindex", 0)).map_err(error)?;
    edit(lua, |c| {
        let pos = &mut c.game.script.active;
        if c.loading
            || c.programs
                .get(&pos.file)
                .is_none_or(|doc| index > doc.blocks.len())
        {
            return Err("conditional target out of range".into());
        }
        pos.index = index;
        Ok(())
    })
}

fn next(lua: &Lua) -> Result<Option<Arc<Tag>>> {
    edit(lua, |c| {
        let game = &mut c.game;
        loop {
            let caret = &mut game.script.active;
            if caret.status != 0 || game.script.quit {
                return Ok(None);
            }
            if let Some(tag) = caret.pop() {
                return Ok(Some(tag));
            }
            if !game.script.started {
                return Ok(None);
            }
            if !caret.file.is_empty() {
                let program = c
                    .programs
                    .get(&caret.file)
                    .ok_or_else(|| format!("missing program {}", caret.file))?;
                if let Some(tag) = program.blocks.get(caret.index) {
                    caret.already_read = game
                        .reads
                        .get(&caret.file)
                        .is_some_and(|r| r.contains(&(caret.index as i32)));
                    if game.script.tracking && tag.name != "alreadyread" {
                        let was_read = caret.already_read;
                        if game.vars.int("s.status.alreadyread", 0) != i32::from(was_read) {
                            game.vars.set(
                                "s.status.alreadyread",
                                i32::from(was_read).into(),
                                false,
                            )?;
                        }
                        if !was_read && !game.script.skip_unread && game.script.skip {
                            game.script.skip = false;
                            game.vars.set("s.status.commandskip", 0.into(), false)?;
                            if let Some(tag) = game.script.events.get("oncommandskipout") {
                                game.script.deferred.push_back(tag.clone());
                            }
                        }
                        game.reads
                            .entry(caret.file.clone())
                            .or_default()
                            .insert(caret.index as i32);
                    }
                    caret.index += 1;
                    caret.last = Some(tag.clone());
                    return Ok(Some(tag.clone()));
                }
            }
            if game.script.returning() {
                game.vars.locals.pop();
            } else {
                return Ok(None);
            }
        }
    })
}

/// Called on entry to Execute and immediately after a command establishes a
/// wait. Running past the requested code index or reaching EOF is not a stop.
/// A clickable wait before the target is released by the normal input phase.
pub(crate) fn consume_debug_wait(lua: &Lua) -> Result<bool> {
    let reached = edit(lua, |c| {
        let script = &mut c.game.script;
        let target = script.debug_index();
        let caret = &mut script.active;
        if target == 0
            || !script.started
            || script.quit
            || c.game.scene.transition.is_some()
            || !matches!(caret.status, 1 | 3 | 4)
        {
            return false;
        }
        if caret.status == 3 || target < 0 || caret.index >= target as usize {
            script.debug_target = None;
            return true;
        }
        if caret.status == 4 {
            caret.status = 0;
            caret.reason = Reason::None;
        }
        false
    });
    if reached {
        crate::persist::rebuild_debug(lua)?;
        crate::vm::notify(lua, "onDebugSkipOut", None)?;
    }
    Ok(reached)
}

/// Return the remaining command budget. A command that installed a new
/// blocking state stops execution for this frame, unlike a handler returning
/// to an existing wait at the end of its FIFO.
pub(crate) fn pump(lua: &Lua, budget: usize) -> Result<usize> {
    let mut count = 0;
    while count < budget {
        let Some(tag) = next(lua)? else { break };
        crate::commands::dispatch(lua, tag.clone())
            .map_err(|e| format!("{}({}): [{}] {e}", tag.source, tag.line, tag.name))?;
        count += 1;
        if read(lua, |c| {
            c.game.script.active.status != 0 || c.game.script.quit
        }) && (consume_debug_wait(lua)?
            || read(lua, |c| {
                c.game.script.active.status != 0 || c.game.script.quit
            }))
        {
            return Ok(0);
        }
    }
    Ok(budget - count)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn call_suspends_fifo_and_wait_together() {
        let mut s = Script::default();
        s.select("main".into(), 3, false).unwrap();
        s.active.wait(true, Reason::Sound("v".into()));
        s.active
            .enqueue(Tag {
                name: "after".into(),
                ..Tag::default()
            })
            .unwrap();
        s.select("menu".into(), 0, true).unwrap();
        assert!(s.active.queue.is_empty());
        assert_eq!(s.status(), Status::Running);
        assert!(s.returning());
        assert_eq!(s.active.index, 3);
        assert_eq!(s.active.reason, Reason::Sound("v".into()));
        assert_eq!(s.active.pop().unwrap().name, "after");
        assert_eq!(s.active.queue_bytes, 0);
    }
    #[test]
    fn rejected_listener_batch_leaves_earlier_events_intact() {
        let mut s = Script::default();
        s.hold(vec![Tag {
            name: "first".into(),
            ..Tag::default()
        }])
        .unwrap();
        assert!(s.hold(vec![Tag::default(); 1024]).is_err());
        assert!(s
            .hold(vec![Tag {
                name: "a".repeat(4 << 20),
                ..Tag::default()
            }])
            .is_err());
        assert_eq!(s.held_events.len(), 1);
        assert_eq!(s.held_events[0].name, "first");
    }
    #[test]
    fn direct_status_is_silent() {
        let mut s = Script::default();
        s.active.wait(true, Reason::Time(42));
        s.set_status(4).unwrap();
        assert_eq!(s.active.reason, Reason::Time(42));
        assert!(s.set_status(2).is_err());
        assert_eq!(s.active.status, 4);
    }
}
