// SPDX-License-Identifier: GPL-3.0-or-later
//! A draggable overlay may use the button below it as its selection.
//! Rollover, a held drag sample and release are separate script phases.
//! Android need not report a motion packet between down and up.
use super::{button, layer_event, Core, Input, Tag};

pub(super) struct DragButton {
    overlay: button::Listeners,
    target: String,
    listeners: button::Listeners,
    file: String,
    index: usize,
    depth: usize,
    started: u64,
    sampled: Option<u64>,
    deferred: bool,
    left: bool,
}

impl DragButton {
    pub(super) fn press(c: &Core, overlay: &str) -> Option<Self> {
        let s = &c.game.script;
        let scene = &c.game.scene;
        let (x, y) = c.input.mouse;
        if !button::available(c)
            || s.active.status != 3
            || c.input.consumed
            || c.input.slider.is_some()
            || scene.link(x, y).is_some()
        {
            return None;
        }
        let first = |kind| {
            c.input
                .press
                .iter()
                .find(|id| scene.listener(id, kind).is_some())
        };
        let target = first("rollover")?;
        // Script sliders can have drag callbacks too, including jumps to a
        // new file on dragout. Keep their ordinary pointer packet timing.
        if first("click")? != target
            || !c
                .input
                .press
                .iter()
                .take_while(|id| *id != target)
                .any(|id| id == overlay)
        {
            return None;
        }
        for (id, kind) in [
            (overlay, "drag"),
            (overlay, "dragout"),
            (target.as_str(), "rollover"),
            (target.as_str(), "click"),
        ] {
            let event = scene.listener(id, kind)?;
            if event.field("handler") != "calllua"
                || event.field("function").is_empty()
                || event.flag("penetration", false)
                || event.has("file")
                || event.has("label")
            {
                return None;
            }
        }
        Some(Self {
            overlay: scene.listener_bank(overlay)?,
            target: target.clone(),
            listeners: scene.listener_bank(target)?,
            file: s.active.file.clone(),
            index: s.active.index,
            depth: s.calls.len(),
            started: c.number,
            sampled: None,
            deferred: false,
            left: false,
        })
    }

    fn live(&self, c: &Core) -> bool {
        let Some(id) = c.input.drag.as_deref() else {
            return false;
        };
        let scene = &c.game.scene;
        let s = &c.game.script;
        let (x, y) = c.input.mouse;
        button::available(c)
            && s.active.status == 3
            && s.active.file == self.file
            && s.active.index == self.index
            && s.calls.len() == self.depth
            && scene.draggable(id)
            && scene
                .listener_bank(id)
                .is_some_and(|b| b.ptr_eq(&self.overlay))
            && scene.listener(id, "drag").is_some()
            && scene.listener(id, "dragout").is_some()
            && scene
                .listener_bank(&self.target)
                .is_some_and(|b| b.ptr_eq(&self.listeners))
            && scene.listener(&self.target, "rollover").is_some()
            && scene.listener(&self.target, "click").is_some()
            && (self.left
                || (scene.slider_at(x, y).is_none()
                    && scene.link(x, y).is_none()
                    && scene.hits(&*c.host, x, y) == c.input.hover))
            && (!self.deferred
                || matches!(c.input.pending.front(), Some((Input::Up { id, .. }, at))
                    if c.input.pending.len() == 1 && Some(*id) == c.input.primary
                        && c.now.saturating_sub(*at) <= 500))
    }
}

pub(super) fn validate(c: &mut Core) {
    if c.input.drag_button.as_ref().is_some_and(|d| !d.live(c)) {
        // Leave the real Up in order. It no longer owns a contact and cannot
        // release a new target, even if a subsequent Down reuses its id.
        c.input.cancel_touches();
    }
}

pub(super) fn moved_off(c: &mut Core) {
    if let Some(d) = &mut c.input.drag_button {
        d.left = true;
    }
}

pub(super) fn release(c: &mut Core, overlay: String) {
    if let Some(d) = c.input.drag_button.take() {
        c.input.drag_rollout = Some((overlay, d.overlay));
        c.input.button_rollout = Some((d.target, d.listeners));
    }
}

// Only a compact, single-contact tap waits for its first held sample. Keep
// the original sample and timestamp at the front, for at most two ticks.
pub(super) fn defer_up(c: &mut Core, sample: Input, time: u64) -> bool {
    let Input::Up { id, .. } = sample else {
        return false;
    };
    let Some(d) = &mut c.input.drag_button else {
        return false;
    };
    let Some(&((ox, oy), began)) = c.input.origin.get(&id) else {
        return false;
    };
    let (x, y) = c.input.mouse;
    if d.left
        || c.number.wrapping_sub(d.started) >= 2
        || c.input.primary != Some(id)
        || c.input.held
        || !c.input.pending.is_empty()
        || time.saturating_sub(began) > 500
        || (x - ox).abs().max((y - oy).abs()) > 10.
    {
        return false;
    }
    d.deferred = true;
    c.input.pending.push_front((sample, time));
    true
}

// Keep real motion ahead of rollover changes. A stationary contact reaches
// the same drag listener once per held frame, never on the initial Down.
pub(super) fn motion(c: &mut Core, out: &mut Vec<Tag>, changed: bool) {
    let Some(id) = &c.input.drag else {
        return;
    };
    if let Some(d) = &mut c.input.drag_button {
        if d.sampled == Some(c.number) || (d.started == c.number && !changed) {
            return;
        }
        d.sampled = Some(c.number);
    }
    layer_event(c, id, "drag", out);
}

pub(super) fn held(c: &mut Core, out: &mut Vec<Tag>) {
    if c.input.drag_button.as_ref().is_some_and(|d| !d.left)
        && !c.input.held
        && c.input.query(138, "isDown")
    {
        motion(c, out, false);
    }
}
