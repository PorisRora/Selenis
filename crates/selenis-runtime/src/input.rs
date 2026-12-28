// SPDX-License-Identifier: GPL-3.0-or-later
//! Input ingress queues the original sample time. Only the game tick consumes
//! the queue, delivers events and clears the current frame's edge bits.
use crate::{
    commands,
    vm::{edit, notify, read, Core},
    Input, Result, Tag, Text,
};
use mlua::Lua;
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::sync::Arc;

mod button;
mod drag;
pub(crate) use button::{button_wait, confirm_button, finish};

const PUSH: u8 = 2;
const DOWN: u8 = 4;
const DOWN_EDGE: u8 = 8;
const UP_EDGE: u8 = 16;
const DECIDE: u8 = 32;

#[derive(Clone, Serialize, Deserialize)]
pub(crate) struct Bindings {
    pub roles: BTreeMap<i32, BTreeSet<i32>>,
    pub decide: BTreeMap<i32, Tag>,
    pub push: BTreeMap<i32, Tag>,
}
impl Default for Bindings {
    fn default() -> Self {
        let all = &[8, 27, 138, 139, 140, 143, 151, 152, 153, 154][..];
        let roles: [&[i32]; 15] = [
            &[138],
            &[27, 139],
            &[8, 27, 139],
            &[8, 154],
            all,
            &[151],
            &[8, 27, 139],
            &[151],
            &[153],
            &[143],
            all,
            &[8, 27, 139, 140, 143, 151, 152, 153, 154],
            &[152],
            all,
            &[140],
        ];
        Self {
            roles: roles
                .iter()
                .enumerate()
                .map(|(i, r)| (i as i32, r.iter().copied().collect()))
                .collect(),
            decide: BTreeMap::new(),
            push: BTreeMap::new(),
        }
    }
}
impl Bindings {
    pub fn apply(&mut self, t: &Tag) -> Result<()> {
        let code = t.num("key", 0);
        match t.name.as_str() {
            "keyconfig" => {
                if !t.has("role") {
                    return Ok(());
                }
                let role = t.num("role", 0);
                if !t.has("keys") {
                    self.roles.remove(&role);
                    return Ok(());
                }
                if self.roles.len() >= 256 && !self.roles.contains_key(&role) {
                    return Err("key role count exceeded".into());
                }
                let keys: BTreeSet<_> = t
                    .field("keys")
                    .split(',')
                    .map(crate::expression::atoi)
                    .collect();
                if keys.len() > 320 {
                    return Err("key binding count exceeded".into());
                }
                self.roles.insert(role, keys);
            }
            "setonpush" => {
                let map = if t.flag("keyrepeat", false) {
                    &mut self.push
                } else {
                    &mut self.decide
                };
                if !map.contains_key(&code) && map.len() >= 320 {
                    return Err("too many key events".into());
                }
                map.insert(code, t.clone());
            }
            "delonpush" => {
                self.decide.remove(&code);
                self.push.remove(&code);
            }
            _ => return Err("unexpected key command".into()),
        }
        Ok(())
    }
}

struct ReleaseTarget {
    listener: Tag,
    bank: std::sync::Weak<BTreeMap<String, Tag>>,
}
pub(crate) struct Controller {
    pending: VecDeque<(Input, u64)>,
    keys: [u8; 320],
    overrides: [u8; 320],
    pub touches: BTreeMap<i32, (f32, f32)>,
    origin: BTreeMap<i32, ((f32, f32), u64)>,
    // Previous primary samples only. End packets do not update position.
    history: VecDeque<(f32, f32)>,
    pub mouse: (f32, f32),
    pub touch_limit: i32,
    pub hold: bool,
    pub flick: i32,
    held: bool,
    // Preserve physical key state during a load debounce without letting
    // that gesture activate a page published before its last finger lifts.
    load_contact: bool,
    peak: usize,
    primary: Option<i32>,
    drag: Option<String>,
    drag_button: Option<drag::DragButton>,
    slider: Option<String>,
    changes: Vec<(String, String, i32)>,
    hover: Vec<String>,
    press: Vec<String>,
    // A path can be reused by a different page while the contact is down.
    press_owners: Vec<Option<button::Listeners>>,
    press_link: Option<Arc<Text>>,
    pub consumed: bool,
    pub focused: bool,
    release_clear: bool,
    moved: bool,
    tap_targets: BTreeMap<String, ReleaseTarget>,
    pub tap_wait: Option<u64>,
    button: Option<button::Button>,
    button_rollout: Option<(String, button::Listeners)>,
    drag_rollout: Option<(String, button::Listeners)>,
    menu_yield: Option<(u64, u64)>,
}
impl Default for Controller {
    fn default() -> Self {
        Self {
            pending: VecDeque::new(),
            keys: [0; 320],
            overrides: [0; 320],
            touches: BTreeMap::new(),
            origin: BTreeMap::new(),
            history: VecDeque::new(),
            mouse: (0., 0.),
            touch_limit: -1,
            hold: false,
            flick: 40,
            held: false,
            load_contact: false,
            peak: 0,
            primary: None,
            drag: None,
            drag_button: None,
            slider: None,
            changes: Vec::new(),
            hover: Vec::new(),
            press: Vec::new(),
            press_owners: Vec::new(),
            press_link: None,
            consumed: false,
            focused: true,
            release_clear: false,
            moved: false,
            tap_targets: BTreeMap::new(),
            tap_wait: None,
            button: None,
            button_rollout: None,
            drag_rollout: None,
            menu_yield: None,
        }
    }
}
impl Controller {
    pub fn push(&mut self, event: Input, now: u64) -> Result<()> {
        if let Input::Down { x, y, .. } | Input::Move { x, y, .. } | Input::Up { x, y, .. } = event
        {
            if !x.is_finite() || !y.is_finite() || x.abs() > 1e6 || y.abs() > 1e6 {
                return Err("invalid pointer".into());
            }
        }
        if matches!(
            event,
            Input::CancelTouches | Input::Cancel | Input::Focus(false)
        ) && !self.pending.is_empty()
        {
            // Remove only the unfinished contact sequence. Already completed
            // taps, hardware keys and focus notifications keep their order.
            let mut live = self.touches.keys().copied().collect::<BTreeSet<_>>();
            let mut complete = 0;
            for (i, (sample, _)) in self.pending.iter().enumerate() {
                match sample {
                    Input::Down { id, .. } => {
                        live.insert(*id);
                    }
                    Input::Up { id, .. } => {
                        live.remove(id);
                    }
                    Input::CancelTouches | Input::Cancel | Input::Focus(false) => live.clear(),
                    _ => {}
                }
                if live.is_empty() {
                    complete = i + 1;
                }
            }
            let mut index = 0;
            self.pending.retain(|(sample, _)| {
                index += 1;
                index <= complete
                    || !matches!(
                        sample,
                        Input::Down { .. } | Input::Move { .. } | Input::Up { .. }
                    )
            });
        }
        if self.pending.len() >= 4096 {
            return Err("input queue full".into());
        }
        self.pending.push_back((event, now));
        Ok(())
    }
    pub fn end(&mut self) {
        self.keys.iter_mut().for_each(|k| *k &= DOWN);
        // An override masks hardware input for one script frame only. In
        // particular, a synthetic decision must not consume the next wait.
        self.overrides.fill(0);
        self.consumed = false;
    }
    pub fn cancel(&mut self) {
        self.keys.fill(0);
        self.overrides.fill(0);
        self.clear_contacts();
    }
    pub(crate) fn movie_boundary(&mut self) {
        // Preserve held hardware keys, but neither the starting nor the
        // dismissing contact can dispatch a second action behind the movie.
        self.end();
        self.hold = false;
        self.cancel_touches();
        self.consumed = true;
    }
    fn cancel_touches(&mut self) {
        self.keys[138..=140].fill(0);
        self.keys[143] = 0;
        self.clear_contacts();
    }
    fn clear_contacts(&mut self) {
        self.mouse = (-1., -1.);
        self.moved = false;
        self.touches.clear();
        self.load_contact = false;
        self.origin.clear();
        self.history.clear();
        self.hover.clear();
        self.press.clear();
        self.press_owners.clear();
        self.press_link = None;
        self.primary = None;
        self.tap_targets.clear();
        self.tap_wait = None;
        self.button_rollout = None;
        self.drag_rollout = None;
        self.menu_yield = None;
        self.cancel_button();
        self.release_clear = false;
        self.held = false;
        self.peak = 0;
        self.drag = None;
        self.drag_button = None;
        self.slider = None;
        self.changes.clear();
    }
    pub fn override_key(&mut self, code: i32, bits: i32) {
        if bits != -1 && matches!(code, -1 | 1 | 138) {
            self.cancel_button();
        }
        let value = if bits == -1 {
            0
        } else {
            (bits as u8 & 0x3e) | 1
        };
        if code == -1 {
            self.overrides.fill(value);
        } else if let Some(k) = self.overrides.get_mut(code as usize) {
            *k = value;
        }
    }
    fn press_key(&mut self, code: i32, touch: bool) {
        if let Some(state) = self.keys.get_mut(code as usize) {
            if *state & DOWN == 0 {
                *state |= DOWN_EDGE;
                if !touch {
                    *state |= DECIDE;
                }
            }
            *state |= DOWN | PUSH;
        }
    }
    fn release_key(&mut self, code: i32, touch: bool) {
        if let Some(state) = self.keys.get_mut(code as usize) {
            if *state & DOWN != 0 {
                *state |= UP_EDGE;
            }
            *state &= !DOWN;
            if touch {
                *state |= DECIDE;
            }
        }
    }
    fn pulse(&mut self, code: i32) {
        self.press_key(code, false);
        self.release_key(code, false);
    }
    pub fn query(&self, key: i32, name: &str) -> bool {
        let mask = match name {
            "isPush" => PUSH,
            "isDown" => DOWN,
            "isDownEdge" => DOWN_EDGE,
            "isUpEdge" => UP_EDGE,
            "isDecide" => DECIDE,
            _ => 0,
        };
        let Some(&overlay) = self.overrides.get(key as usize) else {
            return false;
        };
        let state = if overlay & 1 == 1 {
            overlay
        } else {
            self.keys[key as usize]
        };
        state & mask != 0 || (key == 1 && self.query(138, name))
    }
    pub fn role(&self, bindings: &Bindings, role: i32) -> bool {
        bindings
            .roles
            .get(&role)
            .is_some_and(|keys| keys.iter().any(|&k| self.query(k, "isDecide")))
    }
    pub fn owns_tap(&self) -> bool {
        self.release_clear && self.consumed && self.query(138, "isDecide")
    }
    pub fn tap_handler(&self, t: &Tag) -> bool {
        !self.tap_targets.is_empty()
            && (matches!(t.field("key"), "1" | "138")
                || self.tap_targets.contains_key(t.field("id")))
    }
    fn poll_hold(&mut self, now: u64) {
        if !self.hold || self.held || self.peak != 1 || self.touches.len() != 1 {
            return;
        }
        let Some(&((ox, oy), start)) = self.origin.values().next() else {
            return;
        };
        if now.saturating_sub(start) >= 1001
            && self
                .history
                .iter()
                .all(|&(x, y)| (x - ox).abs() <= 10. && (y - oy).abs() <= 10.)
        {
            self.held = true;
            self.release_key(138, false);
            self.pulse(143);
        }
    }
}

fn layer_event(c: &Core, id: &str, kind: &str, out: &mut Vec<Tag>) -> bool {
    let Some(t) = c.game.scene.event(id, kind) else {
        return false;
    };
    let stop = !t.flag("penetration", false);
    // EventFilter receives the registration name. The edge lives in p.type.
    out.push(t);
    stop
}
fn hover(c: &mut Core, x: f32, y: f32, out: &mut Vec<Tag>) {
    let now = c.game.scene.hits(&*c.host, x, y);
    let old = std::mem::replace(&mut c.input.hover, now);
    for id in &old {
        if !c.input.hover.contains(id) {
            layer_event(c, id, "rollout", out);
        }
    }
    for id in &c.input.hover {
        if !old.contains(id) && layer_event(c, id, "rollover", out) {
            break;
        }
    }
}

// A stationary contact may receive no Move following a flip. Validate the
// current hit area and the original listener bank without synthesizing a
// rollover, touching NEXT, or reassigning the contact to a new button.
fn press_still_valid(c: &Core, x: f32, y: f32) -> bool {
    let mut hits = None;
    let scene = &c.game.scene;
    for (id, owner) in c.input.press.iter().zip(&c.input.press_owners) {
        if !c.input.hover.contains(id) {
            continue;
        }
        if !owner.as_ref().is_some_and(|bank| {
            scene
                .listener_bank(id)
                .is_some_and(|live| bank.ptr_eq(&live))
        }) {
            return false;
        }
        if let Some(click) = scene.listener(id, "click") {
            let current = hits.get_or_insert_with(|| scene.hits(&*c.host, x, y));
            let Some(position) = current.iter().position(|target| target == id) else {
                return false;
            };
            // An overlay introduced mid-press must not pass the release to a
            // covered button. Decorative and penetrating layers do not block.
            if current[..position].iter().any(|above| {
                scene
                    .listener(above, "click")
                    .is_some_and(|t| !t.flag("penetration", false))
            }) {
                return false;
            }
            if !click.flag("penetration", false) {
                break;
            }
        }
    }
    true
}

/// Whether this release may also deliver a decision to the script.
fn release_click(
    c: &mut Core,
    out: &mut Vec<Tag>,
    captured: bool,
    elapsed: u64,
    origin: (f32, f32),
    at_origin: bool,
) -> bool {
    let (x, y) = c.input.mouse;
    let link = c.game.scene.link(x, y);
    let same_link = match (&c.input.press_link, link) {
        (None, None) => true,
        (Some(start), Some(end)) => !captured && Arc::ptr_eq(start, &end.anchor),
        _ => false,
    };
    if !same_link || (!captured && !press_still_valid(c, x, y)) {
        // Do not pass a stale release to a new listener, raw key handler or
        // the dialogue below. A physical up is still reported.
        c.input.cancel_button();
        c.input.consumed = true;
        return false;
    }
    if c.host.pc_touch_compat()
        && at_origin
        && !c.input.moved
        && !captured
        && (x, y) == origin
        && elapsed <= 500
    {
        for id in &c.input.hover {
            if let (Some(listener), Some(bank)) = (
                c.game.scene.event(id, "rollout"),
                c.game.scene.listener_bank(id),
            ) {
                c.input
                    .tap_targets
                    .insert(id.clone(), ReleaseTarget { listener, bank });
            }
        }
    }
    if captured || elapsed > 500 {
        c.input.cancel_button();
    }
    if let Some(link) = link {
        c.input.cancel_button();
        out.push(link.event.clone());
        c.input.consumed = true;
    }
    for id in &c.input.press {
        if c.input.hover.contains(id) && layer_event(c, id, "click", out) {
            c.input.consumed = true;
            break;
        }
    }
    true
}

fn consume(c: &mut Core, sample: Input, time: u64, out: &mut Vec<Tag>) {
    if !matches!(sample, Input::Move { id, .. } | Input::Up { id, .. } if c.input.primary == Some(id))
    {
        c.input.cancel_button();
    }
    match sample {
        Input::CancelTouches => c.input.cancel_touches(),
        Input::Cancel => c.input.cancel(),
        Input::Focus(active) => {
            c.input.focused = active;
            if !active {
                c.input.cancel();
            }
            let name = if active { "onactive" } else { "oninactive" };
            if let Some(t) = c.game.script.events.get(name) {
                out.push(t.clone());
            }
        }
        _ if !c.input.focused || c.dialog.is_some() => (),
        Input::Advance => c.input.pulse(138),
        Input::Back => c.input.pulse(27),
        Input::Wheel(n) => {
            if n != 0 {
                c.input.pulse(if n > 0 { 151 } else { 153 });
            }
        }
        Input::Key { code, down } => {
            if down {
                c.input.press_key(code, false);
            } else {
                c.input.release_key(code, false);
            }
        }
        Input::Down { id, x, y } => {
            if c.input.touches.contains_key(&id)
                || c.input.touches.len() >= 32
                || (c.input.touch_limit >= 0
                    && c.input.touches.len() >= c.input.touch_limit as usize)
            {
                return;
            }
            if c.input.touches.is_empty() {
                c.input.tap_targets.clear();
                c.input.button_rollout = None;
                c.input.drag_rollout = None;
                c.input.tap_wait = None;
                c.input.held = false;
                c.input.moved = false;
                c.input.history.clear();
                c.input.peak = 0;
                c.input.primary = Some(id);
                c.input.load_contact = c.game.scene.load_wait().is_some();
                c.input.release_clear = false;
                c.input.mouse = (x, y);
                if c.cover.is_none() && !c.input.load_contact && c.game.script.fullscreen.is_none()
                {
                    hover(c, x, y, out);
                    c.input.slider = c.game.scene.slider_at(x, y);
                    c.input.press_link = c.game.scene.link(x, y).map(|link| link.anchor.clone());
                }
                if c.input.slider.is_some() {
                    c.input.consumed = true;
                }
                c.input.press.clone_from(&c.input.hover);
                c.input.press_owners.clear();
                c.input.press_owners.extend(
                    c.input
                        .press
                        .iter()
                        .map(|id| c.game.scene.listener_bank(id)),
                );
                c.input.drag = c
                    .input
                    .press
                    .iter()
                    .find(|id| c.game.scene.draggable(id))
                    .cloned();
                if let Some(id) = &c.input.drag {
                    c.input.drag_button = drag::DragButton::press(c, id);
                    layer_event(c, id, "dragin", out);
                } else {
                    c.input.button = button::Button::press(c);
                }
            }
            c.input.touches.insert(id, (x, y));
            c.input.origin.insert(id, ((x, y), time));
            let n = c.input.touches.len();
            let previous = c.input.peak;
            c.input.peak = previous.max(n);
            if n > 1 {
                c.input.moved = true;
                c.input.drag = None;
                c.input.drag_button = None;
                c.input.slider = None;
            }
            // Only the first three gesture states map to touch buttons.
            // Cancel a superseded key, including its queued edge, without
            // manufacturing a release or dispatching an unrelated key.
            if n > previous && !c.input.held {
                if (1..=3).contains(&previous) {
                    c.input.keys[137 + previous] = 0;
                }
                if n <= 3 {
                    c.input.press_key(137 + n as i32, true);
                }
            }
        }
        Input::Move { id, x, y } => {
            if let Some(v) = c.input.touches.get_mut(&id) {
                if c.input.peak == 1 && c.input.primary == Some(id) {
                    if c.input.history.len() == 99 {
                        c.input.history.pop_front();
                    }
                    c.input.history.push_back(*v);
                }
                *v = (x, y);
            }
            if c.cover.is_none()
                && c.game.scene.load_wait().is_none()
                && c.game.script.fullscreen.is_none()
                && !c.input.load_contact
                && c.input.peak <= 1
                && (c.input.primary.is_none() || c.input.primary == Some(id))
            {
                let (ox, oy) = c.input.mouse;
                c.input.moved |= (x, y) != (ox, oy);
                c.input.mouse = (x, y);
                if let Some(id) = &c.input.slider {
                    if let Some((key, value)) = c.game.scene.update_slider(id, x, y) {
                        c.input.changes.push((id.clone(), key, value));
                    }
                }
                if let Some(id) = &c.input.drag {
                    c.game.scene.drag(id, x - ox, y - oy);
                    drag::motion(c, out, (x, y) != (ox, oy));
                }
                hover(c, x, y, out);
                if c.input.hover != c.input.press {
                    drag::moved_off(c);
                    c.input.cancel_button();
                }
            }
        }
        Input::Up {
            id,
            x: end_x,
            y: end_y,
        } => {
            // Only the PC tap qualification uses the release coordinates. A
            // release packet is not an additional move or flick sample.
            let Some((x, y)) = c.input.touches.remove(&id) else {
                return;
            };
            let Some(((ox, oy), began)) = c.input.origin.remove(&id) else {
                return;
            };
            let (fx, fy) = c.input.history.front().copied().unwrap_or((ox, oy));
            let (dx, dy) = (x - fx, y - fy);
            let crossed_load = c.input.load_contact && c.game.scene.load_wait().is_none();
            let mut allow_decision = !crossed_load;
            let flick = !crossed_load
                && c.input.peak == 1
                && !c.input.held
                && c.input.flick >= 0
                && fx >= 0.
                && fy >= 0.
                && time.saturating_sub(began) <= 500
                && dx.abs().max(dy.abs()) > c.input.flick as f32;
            if flick {
                c.input.pulse(if dx.abs() > dy.abs() {
                    if dx > 0. {
                        152
                    } else {
                        154
                    }
                } else if dy > 0. {
                    153
                } else {
                    151
                });
            }
            if c.input.primary == Some(id) {
                c.input.mouse = (x, y);
                c.input.primary = None;
                let captured = c.input.drag.is_some() || c.input.slider.is_some();
                if c.input.slider.take().is_some() {
                    c.input.consumed = true;
                }
                if let Some(id) = c.input.drag.take() {
                    layer_event(c, &id, "dragout", out);
                    drag::release(c, id);
                }
                if c.cover.is_none()
                    && c.game.scene.load_wait().is_none()
                    && !c.input.load_contact
                    && c.game.script.fullscreen.is_none()
                    && c.input.peak == 1
                    && !flick
                    && !c.input.held
                {
                    allow_decision = release_click(
                        c,
                        out,
                        captured,
                        time.saturating_sub(began),
                        (ox, oy),
                        (end_x, end_y) == (ox, oy),
                    );
                }
                c.input.press.clear();
                c.input.press_owners.clear();
                c.input.press_link = None;
            }
            if c.input.touches.is_empty() {
                let key = 137 + c.input.peak as i32;
                if (1..=3).contains(&c.input.peak) {
                    c.input
                        .release_key(key, !c.input.held && !flick && allow_decision);
                }
                c.input.peak = 0;
                c.input.held = false;
                c.input.load_contact = false;
                c.input.release_clear = true;
            }
        }
    }
}

pub(crate) fn begin(lua: &Lua) -> Result<bool> {
    let events = edit(lua, |c| {
        let mut events = Vec::new();
        drag::validate(c);
        // A PC tap handler may request input=1,time=0. Keep its release
        // point through exactly that wait, only while the same hit targets
        // and rollout listeners are still live. Ordinary releases clear now.
        let hold = c.input.release_clear
            && c.input.tap_wait.take().is_some_and(|at| {
                let s = &c.game.script;
                c.input.pending.is_empty()
                    && at < c.now
                    && s.active.status == 1
                    && s.active.reason == crate::script::Reason::Time(at)
                    && !s.auto
                    && c.game.scene.transition.is_none()
                    && c.dialog.is_none()
                    && !c.input.tap_targets.is_empty()
                    && c.input.tap_targets.iter().all(|(id, target)| {
                        c.game
                            .scene
                            .listener_bank(id)
                            .is_some_and(|bank| bank.ptr_eq(&target.bank))
                            && c.game.scene.event(id, "rollout").as_ref() == Some(&target.listener)
                    })
                    && c.game
                        .scene
                        .hits(&*c.host, c.input.mouse.0, c.input.mouse.1)
                        == c.input.hover
            });
        if c.input.release_clear && !hold && !button_wait(c) {
            c.input.cancel_button();
            c.input.release_clear = false;
            c.input.mouse = (-1., -1.);
            let cancelled = c.input.pending.front().is_some_and(|(sample, _)| {
                matches!(
                    sample,
                    Input::CancelTouches | Input::Cancel | Input::Focus(false)
                )
            });
            let origins = [c.input.button_rollout.take(), c.input.drag_rollout.take()];
            for id in std::mem::take(&mut c.input.hover) {
                if cancelled
                    || origins.iter().flatten().any(|(owner, bank)| {
                        owner == &id
                            && c.game
                                .scene
                                .listener_bank(&id)
                                .is_none_or(|cur| !cur.ptr_eq(bank))
                    })
                    || c.input.tap_targets.get(&id).is_some_and(|t| {
                        c.game
                            .scene
                            .listener_bank(&id)
                            .is_none_or(|b| !b.ptr_eq(&t.bank))
                    })
                {
                    continue;
                }
                layer_event(c, &id, "rollout", &mut events);
            }
            c.input.tap_targets.clear();
        }
        // One queued hardware state per key per script phase (including
        // the Android Back pulse). Unrelated keys and gestures stay live.
        let count = c.input.pending.len();
        let mut seen = [0u64; 4];
        for _step in 0..count {
            let Some((sample, time)) = c.input.pending.pop_front() else {
                break;
            };
            match sample {
                Input::Key { code, .. } => {
                    let Ok(code) = u8::try_from(code) else {
                        continue;
                    };
                    let word = &mut seen[usize::from(code / 64)];
                    let bit = 1u64 << (code % 64);
                    if *word & bit != 0 {
                        c.input.pending.push_back((sample, time));
                        continue;
                    }
                    *word |= bit;
                }
                Input::Cancel | Input::Focus(false) => {
                    // Only the already-deferred tail is older than this cancel.
                    // Items not yet consumed must still be delivered.
                    let remaining = count.saturating_sub(_step + 1);
                    c.input.pending.truncate(remaining);
                    seen.fill(0);
                }
                _ => {}
            }
            if drag::defer_up(c, sample, time) {
                break;
            }
            let at = time.min(c.now);
            consume(c, sample, at, &mut events);
        }
        if c.dialog.is_none() && c.game.script.fullscreen.is_none() && c.input.focused {
            if !c.input.load_contact || c.game.scene.load_wait().is_some() {
                c.input.poll_hold(c.now);
            }
            drag::held(c, &mut events);
        }
        events
    });
    if edit(lua, crate::avoid::intercept)? {
        return Ok(true);
    }
    if read(lua, |c| c.dialog.is_some()) {
        return Ok(false);
    }
    if read(lua, |c| c.game.script.fullscreen.is_some()) {
        // Only focus events are collected in a fullscreen movie. Defer the
        // script listeners while leaving the real skip edges for media::poll.
        edit(lua, |c| -> Result<()> {
            for event in events {
                c.game.script.post_listener(event, false)?;
            }
            Ok(())
        })?;
        return Ok(false);
    }
    for (id, key, value) in edit(lua, |c| std::mem::take(&mut c.input.changes)) {
        edit(lua, |c| c.game.vars.set(&key, value.into(), false))?;
        let handlers = lua
            .named_registry_value::<mlua::Table>("selenis.sliders")
            .map_err(crate::error)?;
        if let Some(callback) = handlers
            .raw_get::<Option<mlua::Function>>(id)
            .map_err(crate::error)?
        {
            callback.call::<()>(value).map_err(crate::error)?;
        }
    }
    if read(lua, |c| c.game.scene.transition.is_some()) {
        edit(lua, |c| c.game.script.hold(events))?;
        return Ok(false);
    }
    if read(lua, |c| {
        c.input
            .keys
            .iter()
            .any(|k| k & (PUSH | DOWN_EDGE | UP_EDGE | DECIDE) != 0)
    }) {
        notify(lua, "onInputEvent", Some(&Default::default()))?;
    }
    for event in events {
        // Propagation between layers was decided at hit testing, independently
        // of the short-circuit convention used by the raw key banks.
        commands::event(lua, event)?;
    }
    Ok(false)
}

/// A layer handler may change the key bindings or establish a new wait.
/// Sample the banks only when execution has returned to an eligible caret.
pub(crate) fn raw_keys(lua: &Lua) -> Result<bool> {
    let events = edit(lua, |c| {
        let mut events = Vec::new();
        let s = &c.game.script;
        if c.dialog.is_some()
            || !c.input.focused
            || c.game.scene.transition.is_some()
            || s.fullscreen.is_some()
            || !matches!(s.active.status, 1 | 3)
            || (s.active.status == 3 && s.debug_target.is_some())
        {
            return events;
        }
        if c.input.release_clear {
            c.input.cancel_button();
        }
        for (bank, query) in [
            (&c.game.bindings.decide, "isDecide"),
            (&c.game.bindings.push, "isPush"),
        ] {
            // No callback can affect a key before the first actual match.
            // Snapshot the remaining order, not the results of later queries.
            for &key in bank.keys() {
                if !events.is_empty() || c.input.query(key, query) {
                    events.push((key, query));
                }
            }
        }
        events
    });
    for (key, query) in events {
        let event = read(lua, |c| {
            if !c.input.query(key, query) {
                return None;
            }
            let bank = if query == "isDecide" {
                &c.game.bindings.decide
            } else {
                &c.game.bindings.push
            };
            bank.get(&key).cloned()
        });
        if let Some(event) = event {
            if !commands::event(lua, event)? {
                return Ok(true);
            }
        }
    }
    Ok(false)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn input_edges_and_overrides() {
        let mut c = Controller::default();
        c.press_key(138, true);
        assert!(c.query(1, "isDownEdge") && !c.query(138, "isDecide"));
        c.end();
        assert!(c.query(138, "isDown") && !c.query(138, "isPush"));
        c.release_key(138, true);
        assert!(c.query(1, "isDecide"));
        c.override_key(138, 0);
        assert!(!c.query(1, "isDecide"));
        c.override_key(-1, -1);
        assert!(c.query(1, "isDecide"));
        c.cancel();
        assert!(!c.query(1, "isDecide"));
        assert!(c
            .push(
                Input::Down {
                    id: 0,
                    x: f32::NAN,
                    y: 0.
                },
                0
            )
            .is_err());
    }
}
