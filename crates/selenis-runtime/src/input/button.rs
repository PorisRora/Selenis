// SPDX-License-Identifier: GPL-3.0-or-later
//! A split button first selects a target via a layer click, then runs its
//! action via the primary decide binding. A tween callback can yield for one
//! tick between those two phases. Only that second half may survive the tick.
use super::{commands, edit, Core, Lua, Result, Tag};
use crate::script::{Caret, Reason};
use std::{collections::BTreeMap, sync::Weak};

pub(super) type Listeners = Weak<BTreeMap<String, Tag>>;

pub(super) struct Button {
    id: String,
    listeners: Listeners,
    depth: usize,
    file: String,
    index: usize,
    key: i32,
    handled: bool,
}

pub(super) fn available(c: &Core) -> bool {
    let s = &c.game.script;
    c.input.focused
        && c.input.overrides[1] == 0
        && c.input.overrides[138] == 0
        && c.cover.is_none()
        && c.dialog.is_none()
        && !c.loading
        && !c.restoring
        && !s.quit
        && !s.auto
        && !s.skipping()
        && s.debug_target.is_none()
        && s.fullscreen.is_none()
        && c.game.scene.transition.is_none()
}

fn suspended(c: &Core) -> Option<&Caret> {
    let (_, at) = c.input.menu_yield?;
    let s = &c.game.script;
    (s.active.status == 4 && s.active.file.is_empty() && s.active.reason == Reason::Time(at))
        .then(|| s.calls.last())
        .flatten()
}

impl Button {
    pub(super) fn press(c: &Core) -> Option<Self> {
        if !available(c) || c.input.consumed || c.input.drag.is_some() || c.input.slider.is_some() {
            return None;
        }
        let s = &c.game.script;
        let (owner, depth) = if s.active.status == 3 {
            (&s.active, s.calls.len())
        } else {
            (suspended(c)?, s.calls.len() - 1)
        };
        if owner.status != 3 {
            return None;
        }
        let scene = &c.game.scene;
        let (id, listener) = c
            .input
            .press
            .iter()
            .find_map(|id| scene.listener(id, "click").map(|listener| (id, listener)))?;
        if listener.flag("penetration", false)
            || listener.field("handler") != "calllua"
            || listener.field("key").is_empty()
            || listener.field("click").is_empty()
            || listener.field("function").is_empty()
            || listener.field("function") == listener.field("click")
            || listener.has("file")
            || listener.has("label")
        {
            return None;
        }
        let keys = &c.game.bindings.decide;
        let key = if keys.contains_key(&1) { 1 } else { 138 };
        let action = keys.get(&key)?;
        if action.field("handler") != "calllua"
            || action.field("function").is_empty()
            || action.has("file")
            || action.has("label")
        {
            return None;
        }
        Some(Self {
            id: id.clone(),
            listeners: scene.listener_bank(id)?,
            depth,
            file: owner.file.clone(),
            index: owner.index,
            key,
            handled: false,
        })
    }

    fn owner(&self, caret: &Caret, depth: usize) -> bool {
        caret.status == 3
            && depth == self.depth
            && caret.index == self.index
            && caret.file == self.file
    }

    fn live(&self, c: &Core) -> bool {
        let scene = &c.game.scene;
        let (x, y) = c.input.mouse;
        available(c)
            && self.handled
            && c.input.pending.is_empty()
            && c.input.touches.is_empty()
            && c.input.release_clear
            && scene
                .listener_bank(&self.id)
                .is_some_and(|b| self.listeners.ptr_eq(&b))
            && scene.listener(&self.id, "click").is_some()
            && !scene.draggable(&self.id)
            && scene.slider_at(x, y).is_none()
            && scene.link(x, y).is_none()
            && c.input.hover.contains(&self.id)
            && scene.hits(&*c.host, x, y) == c.input.hover
    }
}

impl super::Controller {
    pub(crate) fn cancel_button(&mut self) {
        self.button = None;
    }

    pub(crate) fn before_command(&mut self, name: &str) {
        if (self.button.is_some() || self.drag_button.is_some())
            && matches!(
                name,
                "stop"
                    | "jump"
                    | "call"
                    | "return"
                    | "reset"
                    | "load"
                    | "trans"
                    | "extrans"
                    | "setonpush"
                    | "delonpush"
                    | "keyconfig"
            )
        {
            self.cancel_button();
            if self.drag_button.is_some() {
                self.cancel_touches();
            }
        }
    }

    // The confirmation itself can publish an entirely new menu before the
    // next input phase. Its rollout must still belong to the original button.
    fn protect_rollout(&mut self) {
        if self.menu_yield.is_some() {
            if let Some(b) = self.button.as_ref().filter(|b| b.handled) {
                self.button_rollout = Some((b.id.clone(), b.listeners.clone()));
            }
        }
    }

    pub(crate) fn wait_started(&mut self, pause: Option<(u64, u64)>) {
        if pause.is_none() || self.menu_yield.is_some() {
            self.cancel_button();
        }
        self.menu_yield = pause;
        self.protect_rollout();
    }

    pub(crate) fn click_handled(&mut self, tag: &Tag, ok: bool) {
        let selected = ok && self.owns_tap();
        if let Some(b) = &mut self.button {
            if selected && !b.handled && tag.field("id") == b.id {
                b.handled = true;
                self.protect_rollout();
            } else {
                self.cancel_button();
            }
        }
    }
}

// Valid only on the immediate successor tick and only while the original
// anonymous callback is still blocking the very same stop.
pub(crate) fn button_wait(c: &Core) -> bool {
    let Some(button) = &c.input.button else {
        return false;
    };
    c.input
        .menu_yield
        .is_some_and(|(frame, at)| frame.wrapping_add(1) == c.number && at < c.now)
        && suspended(c).is_some_and(|owner| button.owner(owner, c.game.script.calls.len() - 1))
        && button.live(c)
}

pub(crate) fn confirm_button(lua: &Lua) -> Result<bool> {
    let action = edit(lua, |c| {
        let button = c.input.button.take()?;
        let s = &c.game.script;
        if !button.owner(&s.active, s.calls.len()) {
            return None;
        }
        c.game.scene.refresh(c.now);
        if !button.live(c) {
            return None;
        }
        c.game.bindings.decide.get(&button.key).cloned()
    });
    // Keep the normal event filter and FIFO. Never re-inject a pointer, poll
    // the entire key bank again or advance a dialogue behind the menu.
    match action {
        Some(event) => Ok(!commands::event(lua, event)?),
        None => Ok(false),
    }
}

pub(crate) fn finish(c: &mut Core, success: bool) {
    let fresh = success
        && c.input
            .menu_yield
            .is_some_and(|(frame, _)| frame == c.number);
    if !fresh {
        c.input.menu_yield = None;
    }
    if !success
        || (c.input.button.is_some()
            && c.input.touches.is_empty()
            && !(fresh && c.input.owns_tap() && c.input.button.as_ref().is_some_and(|b| b.live(c))))
    {
        c.input.cancel_button();
    }
    if !success && c.input.drag_button.is_some() {
        c.input.cancel_touches();
    }
    c.input.end();
}
