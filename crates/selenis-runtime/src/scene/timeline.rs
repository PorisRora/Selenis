// SPDX-License-Identifier: GPL-3.0-or-later
use super::{canonical, image, Layer, Scene};
use crate::{vm::Core, Result, Source, Tag};
use serde::{Deserialize, Serialize};
use std::{collections::BTreeMap, sync::Arc};

fn bounce(x: f32) -> f32 {
    let (shift, y) = if x < 1. / 2.75 {
        (0., 0.)
    } else if x < 2. / 2.75 {
        (1.5 / 2.75, 0.75)
    } else if x < 2.5 / 2.75 {
        (2.25 / 2.75, 0.9375)
    } else {
        (2.625 / 2.75, 0.984375)
    };
    7.5625 * (x - shift) * (x - shift) + y
}
fn ease_in(curve: &str, x: f32, both: bool) -> f32 {
    use std::f32::consts::{FRAC_PI_2, TAU};
    match curve {
        "quad" => x * x,
        "cubic" => x * x * x,
        "quart" => x.powi(4),
        "quint" => x.powi(5),
        "sine" => 1. - (x * FRAC_PI_2).cos(),
        "expo" => (10. * x - 10.).exp2(),
        "circ" => 1. - (1. - x * x).max(0.).sqrt(),
        "back" => {
            let overshoot = if both { 1.70158 * 1.525 } else { 1.70158 };
            x * x * ((overshoot + 1.) * x - overshoot)
        }
        "elastic" => {
            let period = if both { 0.45 } else { 0.3 };
            -(10. * (x - 1.)).exp2() * ((x - 1. - period / 4.) * TAU / period).sin()
        }
        "bounce" => 1. - bounce(1. - x),
        _ => x,
    }
}
pub(super) fn ease(name: &str, x: f32) -> f32 {
    if x <= 0. || x >= 1. {
        return x.clamp(0., 1.);
    }
    let Some((dir, curve)) = name.split_once('_') else {
        return x;
    };
    match dir {
        "easein" => ease_in(curve, x, false),
        "easeout" => 1. - ease_in(curve, 1. - x, false),
        "easeinout" if x < 0.5 => 0.5 * ease_in(curve, x * 2., true),
        "easeinout" => 1. - 0.5 * ease_in(curve, 2. - 2. * x, true),
        _ => x,
    }
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub(super) struct Tween {
    from: f32,
    to: f32,
    start: u64,
    duration: u32,
    repeat: i32,
    delay: u32,
    yoyo: bool,
    ease: String,
    completion: Option<Tag>,
}
impl Tag {
    pub(crate) fn tween_repeats(&self) -> (bool, i32) {
        let yoyo = self.has("yoyo") && !self.has("loop") && !self.has("repeat");
        let repeat = if yoyo {
            self.num("yoyo", 0)
        } else {
            self.num("loop", self.num("repeat", 0))
        };
        (yoyo, repeat)
    }

    // CommandLytween consumes a numeric prefix. A supplied non-number starts at
    // zero, whereas a missing "from" inherits the current layer value.
    pub(crate) fn tween_endpoint(&self, key: &str, default: f32) -> Result<f32> {
        let Some(raw) = self.fields.get(key) else {
            return Ok(default);
        };
        let invalid = || format!("{}: invalid {key}", self.name);
        if raw.len() > 16 * 1024 {
            return Err(invalid());
        }
        let s = raw.trim_start_matches(|c: char| c == ' ' || ('\t'..='\r').contains(&c));
        let mut rest = s.strip_prefix(['-', '+']).unwrap_or(s);
        if rest
            .as_bytes()
            .get(..3)
            .is_some_and(|v| v.eq_ignore_ascii_case(b"inf") || v.eq_ignore_ascii_case(b"nan"))
            || rest.starts_with("0x")
            || rest.starts_with("0X")
        {
            return Err(invalid());
        }
        let digits = |c: char| c.is_ascii_digit();
        let mut end = rest.trim_start_matches(digits);
        let mut any = rest.len() != end.len();
        if let Some(fraction) = end.strip_prefix('.') {
            end = fraction.trim_start_matches(digits);
            any |= fraction.len() != end.len();
        }
        if !any {
            return Ok(0.);
        }
        if let Some(exp) = end.strip_prefix(['e', 'E']) {
            rest = exp.strip_prefix(['-', '+']).unwrap_or(exp);
            let after = rest.trim_start_matches(digits);
            if after.len() != rest.len() {
                end = after;
            }
        }
        let value = s[..s.len() - end.len()]
            .parse::<f64>()
            .map_err(|_| invalid())?;
        if !value.is_finite() || value.abs() > 1_000_000. {
            return Err(format!("{}: {key} outside bounds", self.name));
        }
        Ok(value as f32)
    }
}

impl Tween {
    fn create(t: &Tag, now: u64, default: f32) -> Result<Self> {
        let (yoyo, repeat) = t.tween_repeats();
        if repeat < -1 {
            return Err("invalid tween repetition count".into());
        }
        let from = t.tween_endpoint("from", default)?;
        let duration = if t.has("time") {
            t.ms("time")
        } else {
            t.ms("msec")
        };
        if repeat == -1 && duration == 0 && t.ms("loopdelay") == 0 {
            return Err("infinite tween needs a duration".into());
        }
        Ok(Self {
            from,
            to: t.tween_endpoint("to", 0.)?,
            start: now.saturating_add(t.ms("delay") as u64),
            duration,
            repeat,
            delay: t.ms("loopdelay"),
            yoyo,
            ease: t.field("ease").to_owned(),
            completion: (t.flag("sync", false)
                || t.has("handler")
                || t.has("file")
                || t.has("label")
                || t.flag("delete", false)
                || t.has("function"))
            .then(|| t.clone()),
        })
    }
    fn synchronous(&self) -> bool {
        self.completion
            .as_ref()
            .is_some_and(|tag| tag.flag("sync", false))
    }
    fn end(&self) -> f32 {
        if self.yoyo && self.repeat > 0 && self.repeat % 2 == 1 {
            self.from
        } else {
            self.to
        }
    }
    fn sample(&self, now: u64) -> (f32, bool) {
        let Some(elapsed) = crate::persist::elapsed(now, self.start) else {
            return (self.from, false);
        };
        let period = u64::from(self.duration) + u64::from(self.delay);
        if period == 0
            || (self.repeat >= 0
                && elapsed
                    >= (self.repeat as u64)
                        .saturating_mul(period)
                        .saturating_add(self.duration as u64))
        {
            return (self.end(), true);
        }
        let reversed = self.yoyo && (elapsed / period) % 2 == 1;
        let t = if self.duration == 0 {
            1.
        } else {
            ((elapsed % period) as f32 / self.duration as f32).min(1.)
        };
        let f = ease(&self.ease, t);
        let progress = if reversed { 1. - f } else { f };
        (self.from + (self.to - self.from) * progress, false)
    }
}

#[derive(Clone, Debug, Serialize, Deserialize)]
struct Key {
    source: Option<Source>,
    width: f32,
    height: f32,
    alpha: f32,
    fields: Tag,
}
#[derive(Clone, Debug, Default, Serialize, Deserialize)]
pub(super) struct Film {
    keys: Arc<BTreeMap<u32, Key>>,
    start: u64,
    duration: u32,
    repeat: i32,
    last: u32,
    finished: bool,
}
impl Film {
    pub(super) fn sources(&self) -> impl Iterator<Item = &Source> {
        self.keys.values().filter_map(|k| k.source.as_ref())
    }
    pub(super) fn image_keys(&self) -> impl Iterator<Item = &Arc<str>> {
        self.keys.values().filter_map(|key| match &key.source {
            Some(Source::Image(file)) => Some(file),
            _ => None,
        })
    }
    pub(super) fn restore_sources(
        &mut self,
        remap: &mut impl FnMut(&mut Source) -> Result<()>,
    ) -> Result<()> {
        for key in Arc::make_mut(&mut self.keys).values_mut() {
            if let Some(source) = &mut key.source {
                remap(source)?;
            }
        }
        Ok(())
    }
    fn selection(&self, now: u64) -> Option<(u32, bool)> {
        if self.finished || self.duration == 0 {
            return None;
        }
        let elapsed = crate::persist::elapsed(now, self.start)?;
        let duration = u64::from(self.duration);
        let eof = self.repeat >= 0 && elapsed / duration > self.repeat as u64;
        let at = if eof {
            self.duration
        } else {
            (elapsed % duration) as u32
        };
        let key = self
            .keys
            .range(..=at)
            .next_back()
            .map_or(self.last, |(&k, _)| k);
        (eof || key != self.last).then_some((key, eof))
    }
    fn select(&mut self, now: u64) -> Option<&Key> {
        let (k, eof) = self.selection(now)?;
        self.finished = eof;
        let key = self.keys.get(&k)?;
        if self.last == k {
            return None;
        }
        self.last = k;
        Some(key)
    }
}

impl Layer {
    fn scalar(&mut self, key: &str) -> Result<&mut f32> {
        match key {
            "left" => Ok(&mut self.left),
            "top" => Ok(&mut self.top),
            "alpha" => Ok(&mut self.alpha),
            "rotate" => Ok(&mut self.rotation),
            "xscale" => Ok(&mut self.sx),
            "yscale" => Ok(&mut self.sy),
            _ => Err(format!("invalid layer tween property {key}")),
        }
    }
    pub(super) fn same_owners(&self, other: &Self) -> bool {
        let id = |l: &Layer| {
            if let Some(Source::Emote(n)) = l.source.as_ref() {
                Some(*n)
            } else {
                None
            }
        };
        id(self) == id(other)
            && match (&self.film, &other.film) {
                (None, None) => true,
                (Some(x), Some(y)) => Arc::ptr_eq(&x.keys, &y.keys),
                _ => false,
            }
    }
    pub(super) fn running(&self) -> bool {
        !self.tweens.is_empty()
            || self
                .film
                .as_ref()
                .is_some_and(|f| !f.finished && f.duration > 0)
    }
    pub(super) fn validate_tracks(&self) -> Result<()> {
        for (key, t) in &self.tweens {
            if !matches!(
                key.as_str(),
                "left" | "top" | "alpha" | "rotate" | "xscale" | "yscale"
            ) || t.repeat < -1
            {
                return Err("invalid saved tween".into());
            }
        }
        if let Some(film) = &self.film {
            if film.keys.len() > 4096 || !film.keys.contains_key(&0) {
                return Err("invalid saved film".into());
            }
        }
        Ok(())
    }
    fn advance(&mut self, now: u64, finish: bool, callbacks: &mut Vec<Tag>) -> Result<()> {
        let frame = self.film.as_mut().and_then(|f| f.select(now)).cloned();
        if let Some(key) = frame {
            self.source = key.source;
            self.width = key.width;
            self.height = key.height;
            self.source_alpha = key.alpha;
            self.apply(&key.fields)?;
        }
        if self.tweens.is_empty() {
            return Ok(());
        }
        let mut pending = std::mem::take(&mut self.tweens);
        pending.retain(|key, tween| {
            let (value, done) = if finish {
                (tween.end(), true)
            } else {
                tween.sample(now)
            };
            if let Ok(field) = self.scalar(key) {
                *field = value;
            }
            // One completion slot. A synchronous tween only releases its
            // waiting caret, even when a block also requests delete or a handler.
            if done && !tween.synchronous() {
                if let Some(tag) = tween.completion.take() {
                    callbacks.push(tag);
                }
            }
            !done
        });
        self.tweens = pending;
        Ok(())
    }
}

impl Scene {
    // Called after scheduling, before the next script command. In particular,
    // a yoyo with an implicit start keeps the actual starting coordinate.
    pub(crate) fn tween_destination(&self, id: &str, property: &str) -> Option<f32> {
        self.next.get(id)?.tweens.get(property).map(Tween::end)
    }

    pub(crate) fn sync_pending(&mut self, id: &str, now: u64) -> Result<bool> {
        let Some(next) = self.next.get(id) else {
            return Ok(false);
        };
        if !next.tweens.values().any(Tween::synchronous) {
            return Ok(false);
        }
        // Published tracks advanced in the layer phase. A sync registered on
        // NEXT alone must still finish before the script can issue its flip.
        if self
            .current
            .get(id)
            .is_some_and(|live| Arc::ptr_eq(live, next))
        {
            return Ok(true);
        }
        let mut candidate = next.as_ref().clone();
        let mut tweens = std::mem::take(&mut candidate.tweens);
        let mut pending = false;
        for (key, track) in &tweens {
            if track.synchronous() {
                let (value, done) = track.sample(now);
                *candidate.scalar(key)? = value;
                pending |= !done;
            }
        }
        tweens.retain(|_, t| !t.synchronous() || !t.sample(now).1);
        candidate.tweens = tweens;
        self.next_mutate(id, Arc::new(candidate));
        Ok(pending)
    }
    pub fn advance(&mut self, now: u64) -> Result<Vec<Tag>> {
        let mut callbacks = Vec::new();
        let mut changed = Vec::new();
        for id in &self.running {
            let Some(old) = self.current.get(id) else {
                continue;
            };
            // A film is sampled from its absolute origin. Staying on the
            // same key changes neither bank. EOF still retires the film.
            if old.tweens.is_empty() && old.film.as_ref().and_then(|f| f.selection(now)).is_none() {
                continue;
            }
            let mut candidate = old.as_ref().clone();
            candidate.advance(now, false, &mut callbacks)?;
            changed.push((id.clone(), Arc::new(candidate)));
        }
        for (id, l) in changed {
            self.replace_live(&id, l);
        }
        if self.text.advance(now) {
            self.dirty = true;
        }
        Ok(callbacks)
    }
}

fn schedule(scene: &mut Scene, tags: &[Tag], now: u64) -> Result<()> {
    let mut candidates = BTreeMap::<String, Layer>::new();
    for t in tags {
        let id = canonical(t.field("id"))?;
        let Some(old) = scene.next.get(&id) else {
            continue;
        };
        let layer = candidates.entry(id).or_insert_with(|| old.as_ref().clone());
        let property = t.field("param");
        let field = layer.scalar(property)?;
        let tween = Tween::create(t, now, *field)?;
        *field = tween.from;
        layer.tweens.insert(property.into(), tween);
    }
    for (id, layer) in candidates {
        if scene
            .current
            .get(&id)
            .zip(scene.next.get(&id))
            .is_some_and(|(a, b)| Arc::ptr_eq(a, b))
        {
            scene.replace_live(&id, Arc::new(layer));
        } else {
            scene.next_mutate(&id, Arc::new(layer));
        }
    }
    Ok(())
}

fn anime(c: &mut Core, t: &Tag, id: String) -> Result<()> {
    let mut layer = c
        .game
        .scene
        .next
        .get(&id)
        .map(|v| v.as_ref().clone())
        .unwrap_or_default();
    let mode = t.field("mode");
    if mode == "init" {
        layer.film = Some(Film {
            repeat: t.num("loop", 0),
            start: c.now,
            ..Film::default()
        });
    }
    if layer.film.is_none() {
        return Err("anime requires init".into());
    }
    if mode == "end" {
        let film = layer.film.as_mut().ok_or("missing anime")?;
        film.duration = t.ms("time");
        if let Some((&last, _)) = film.keys.last_key_value() {
            film.duration = film.duration.max(last);
        }
        film.start = c.now;
        film.finished = false;
    } else if mode == "init" || mode == "add" {
        let time = if mode == "init" { 0 } else { t.ms("time") };
        let mut props = t.clone();
        props.fields.remove("mode");
        let mut frame = if t.has("file") || t.has("color") {
            image::create(c, t)?
        } else {
            Layer {
                source: layer.source.clone(),
                width: layer.width,
                height: layer.height,
                source_alpha: layer.source_alpha,
                ..Layer::default()
            }
        };
        frame.apply(&props)?;
        let new_key = Key {
            source: frame.source.clone(),
            width: frame.width,
            height: frame.height,
            alpha: frame.source_alpha,
            fields: props,
        };
        if time == 0 {
            layer.source = frame.source;
            layer.width = frame.width;
            layer.height = frame.height;
            layer.source_alpha = frame.source_alpha;
            layer.apply(&new_key.fields)?;
        }
        let film = layer.film.as_mut().ok_or("missing anime")?;
        if film.keys.len() >= 4096 && !film.keys.contains_key(&time) {
            return Err("anime key limit reached".into());
        }
        Arc::make_mut(&mut film.keys).insert(time, new_key);
    } else {
        return Err(format!("invalid anime mode {mode}"));
    }
    if c.game.scene.next.contains_key(&id) {
        c.game.scene.next_mutate(&id, Arc::new(layer));
    } else {
        c.game.scene.insert(id, layer)?;
    }
    Ok(())
}

fn wait_if_synchronous(c: &mut Core, t: &Tag) -> Result<()> {
    if !t.flag("sync", false) || c.restoring || c.game.script.debug_target.is_some() {
        return Ok(());
    }
    let id = canonical(t.field("id"))?;
    if c.game
        .scene
        .next
        .get(&id)
        .and_then(|layer| layer.tweens.get(t.field("param")))
        .is_some_and(Tween::synchronous)
    {
        c.game
            .script
            .active
            .wait(false, crate::script::Reason::Tween(id));
        c.input.hold = false;
    }
    Ok(())
}

pub(super) fn command(c: &mut Core, t: &Tag) -> Result<()> {
    let scene = &mut c.game.scene;
    match t.name.as_str() {
        "tweenset" => {
            if scene.sequence.is_some() {
                return Err("nested tweenset".into());
            }
            scene.sequence = Some((t.clone(), Vec::new()));
        }
        "/tweenset" => {
            let Some((_, tags)) = scene.sequence.take() else {
                return Ok(());
            };
            schedule(scene, &tags, c.now)?;
            for tag in &tags {
                crate::persist::record(c, tag);
                wait_if_synchronous(c, tag)?;
            }
        }
        "lytween" => {
            if let Some((_, children)) = &mut scene.sequence {
                if children.len() >= 4096 {
                    return Err("tweenset exceeds budget".into());
                }
                children.push(t.clone());
            } else {
                schedule(scene, std::slice::from_ref(t), c.now)?;
                wait_if_synchronous(c, t)?;
            }
        }
        "lytweendel" => {
            let id = canonical(t.field("id"))?;
            let Some(source) = scene.next.get(&id) else {
                return Ok(());
            };
            let mut candidate = source.as_ref().clone();
            let mut events = Vec::new();
            candidate.advance(c.now, true, &mut events)?;
            if scene
                .current
                .get(&id)
                .is_some_and(|v| Arc::ptr_eq(v, source))
            {
                scene.replace_live(&id, Arc::new(candidate));
            } else {
                scene.next_mutate(&id, Arc::new(candidate));
            }
            c.game.script.deferred.extend(events);
        }
        "anime" => return anime(c, t, canonical(t.field("id"))?),
        _ => return Err("unknown timeline command".into()),
    }
    Ok(())
}

impl Scene {
    pub(super) fn retime(&mut self, old: u64, now: u64) -> crate::Result<()> {
        self.edit_saved_trees(|tree| {
            for l in tree.values_mut() {
                if l.film.is_none() && l.tweens.is_empty() {
                    continue;
                }
                let layer = Arc::make_mut(l);
                if let Some(f) = &mut layer.film {
                    f.start = crate::persist::origin(f.start, old, now);
                }
                for tween in layer.tweens.values_mut() {
                    tween.start = crate::persist::origin(tween.start, old, now);
                }
            }
            Ok(())
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn lytween_decimal_prefix_is_local_and_bounded() {
        let mut t = Tag {
            name: "lytween".into(),
            ..Tag::default()
        };
        assert_eq!(t.tween_endpoint("from", 9.).unwrap(), 9.);
        for (text, expected) in [
            ("off", 0.),
            ("", 0.),
            ("背景", 0.),
            ("+.", 0.),
            (" -.5px", -0.5),
            ("+4.2e+1ms", 42.),
            ("12e-?", 12.),
            ("4.75\0ignored", 4.75),
        ] {
            t.fields.insert("from".into(), text.into());
            assert_eq!(t.tween_endpoint("from", 9.).unwrap(), expected);
            assert!(t.float("from", 9.).is_err());
        }
        for text in [
            "NaN",
            " +Inf",
            "-INFINITY",
            "0x1p4",
            "1e9999",
            "-1000000.01",
        ] {
            t.fields.insert("to".into(), text.into());
            assert!(t.tween_endpoint("to", 9.).is_err());
        }
        t.fields.insert("to".into(), "a".repeat(16 * 1024 + 1));
        assert!(t.tween_endpoint("to", 9.).is_err());
    }

    #[test]
    fn endpoints_and_yoyo() {
        let t = Tween {
            from: 0.,
            to: 20.,
            start: 10,
            duration: 20,
            repeat: 1,
            delay: 5,
            yoyo: true,
            ease: "linear".into(),
            completion: None,
        };
        assert_eq!(t.sample(0), (0., false));
        assert_eq!(t.sample(20), (10., false));
        assert_eq!(t.sample(31), (20., false));
        assert_eq!(t.sample(45), (10., false));
        assert_eq!(t.sample(55), (0., true));
        for name in [
            "easein_circ",
            "easeinout_back",
            "easeout_bounce",
            "easein_quad",
            "easein_elastic",
        ] {
            assert_eq!(ease(name, 0.), 0.);
            assert_eq!(ease(name, 1.), 1.);
        }
    }
}
