// SPDX-License-Identifier: GPL-3.0-or-later
//! Completion listeners belong to the playing instance. A replacement never
//! inherits a previous track's callbacks, start time, fade or loop setting.
use crate::{
    scene::Layer,
    script::{Reason, Script},
    vars::Variables,
    vm::{edit, read, Core},
    Host, Media, MediaKind, Result, Source, Tag,
};
use mlua::Lua;
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet};

#[derive(Clone, Serialize, Deserialize)]
pub(crate) struct Track {
    pub source: Tag,
    pub kind: MediaKind,
    pub path: String,
    pub gain: i32,
    #[serde(skip)]
    gain_key: std::sync::OnceLock<String>,
    pub pan: i32,
    pub start: u64,
    #[serde(default, skip_serializing_if = "is_zero")]
    pub position: u64,
    /// A terminal layer keeps its frame and resource until both banks detach.
    /// EOF is per instance, never part of the saved video command.
    #[serde(skip)]
    pub layer_eof: bool,
    pub looping: bool,
    pub finish: Option<Tag>,
    pub effective: f32,
    pub stopping: bool,
    // Transient commands belong to the replacement instance, never to BOWS.
    #[serde(skip)]
    restore_mix: Option<Box<RestoreMix>>,
}
// No sample can advance while a candidate is unpublished. Successive timed
// controls therefore share their initial value, until an immediate set changes it.
#[derive(Clone, Default)]
struct RestoreMix {
    attack_ms: u32,
    volume: Option<(f32, u32)>,
    pan: Option<(f32, u32)>,
    stop_ms: u32,
}

impl RestoreMix {
    fn ramp(slot: &mut Option<(f32, u32)>, current: f32, ms: u32) {
        *slot = (ms != 0).then(|| (slot.map_or(current, |(from, _)| from), ms));
    }
}

fn is_zero(n: &u64) -> bool {
    *n == 0
}
impl Track {
    fn volume(&self, vars: &Variables) -> f32 {
        let base = vars.int(
            match self.kind {
                MediaKind::Music => "s.bgmvol",
                MediaKind::Video => "s.videovol",
                _ => "s.sevol",
            },
            1000,
        );
        let system = if matches!(self.kind, MediaKind::Sound | MediaKind::Voice) {
            vars.int(
                self.gain_key
                    .get_or_init(|| format!("s.segain.{}", self.source.field("id"))),
                1000,
            )
        } else {
            1000
        };
        ((base as f32 / 1000.) * (self.gain as f32 / 1000.) * (system as f32 / 1000.)).clamp(0., 1.)
    }
    fn mix_plan(&mut self) -> &mut RestoreMix {
        self.restore_mix.get_or_insert_with(Default::default)
    }
    fn pan_value(&self) -> f32 {
        (self.pan as f32 / 1000.).clamp(-1., 1.)
    }
    pub(crate) fn restore_request(&self, id: &str, ramps: bool) -> Media {
        let mut play = self.request(id, true);
        if let (
            Some(plan),
            Media::Play {
                fade_ms,
                volume,
                pan,
                ..
            },
        ) = (&self.restore_mix, &mut play)
        {
            *fade_ms = plan.attack_ms;
            if ramps {
                if let Some((from, _)) = plan.volume {
                    *volume = from;
                }
                if let Some((from, _)) = plan.pan {
                    *pan = from;
                }
            }
        }
        play
    }
    fn restore_sequence(&mut self, id: &str, ramps: bool) -> (Media, impl Iterator<Item = Media>) {
        let play = self.restore_request(id, ramps);
        let mut controls = [None, None, None];
        if let Some(plan) = self.restore_mix.take() {
            if ramps {
                if let Some((_, fade_ms)) = plan.volume {
                    controls[0] = Some(Media::Volume {
                        id: id.into(),
                        volume: self.effective,
                        fade_ms,
                    });
                }
                if let Some((_, fade_ms)) = plan.pan {
                    controls[1] = Some(Media::Pan {
                        id: id.into(),
                        pan: self.pan_value(),
                        fade_ms,
                    });
                }
            }
            if plan.stop_ms != 0 {
                controls[2] = Some(Media::Stop {
                    id: id.into(),
                    fade_ms: plan.stop_ms,
                });
            }
        }
        (play, controls.into_iter().flatten())
    }
    pub(crate) fn request(&self, key: &str, restore: bool) -> Media {
        Media::Play {
            id: key.into(),
            file: self.path.clone(),
            kind: self.kind,
            looping: self.looping,
            volume: self.effective,
            pan: self.pan_value(),
            fade_ms: if restore { 0 } else { self.source.ms("time") },
            crossfade: !restore && self.source.name == "sxfade",
            start_ms: self.position,
        }
    }
}
#[derive(Clone, Default, Serialize, Deserialize)]
pub(crate) struct MediaState {
    pub tracks: BTreeMap<String, Track>,
    #[serde(skip)]
    statuses: Vec<crate::Playback>,
    // A failed replacement stops the old handle before opening the file,
    // but never publishes an unplayable command to the save bank.
    #[serde(skip)]
    displaced: BTreeMap<String, Track>,
    // A jump does not play the intermediate cues. Keep at most one desired
    // loop or tombstone per channel, separate from the live mixer.
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    debug_audio: BTreeMap<String, Option<Track>>,
}

impl MediaState {
    fn displace(&mut self, key: &str) {
        if let Some(mut track) = self.tracks.remove(key) {
            if track.looping
                && !track.stopping
                && matches!(track.kind, MediaKind::Music | MediaKind::Sound)
            {
                track.finish = None;
                track.position = 0;
                self.displaced.insert(key.into(), track);
            }
        }
    }
    pub fn archived(&self, key: &str) -> Option<&Track> {
        self.tracks.get(key).or_else(|| self.displaced.get(key))
    }
    pub fn archived_channels(&self) -> impl Iterator<Item = (&String, &Track)> {
        self.tracks.iter().chain(&self.displaced)
    }
    pub fn discard_debug_audio(&mut self) {
        self.debug_audio.clear();
    }

    fn remember(&mut self, id: String, track: Option<Track>) -> Result<()> {
        if !self.debug_audio.contains_key(&id) && self.debug_audio.len() >= 1024 {
            return Err("debug audio instance limit exceeded".into());
        }
        self.debug_audio.insert(id, track);
        Ok(())
    }

    pub fn finish_debug_audio(&mut self, now: u64, vars: &Variables) -> Result<()> {
        self.tracks
            .retain(|_, t| (t.looping && !t.stopping) || t.kind == MediaKind::Video);
        for (id, desired) in std::mem::take(&mut self.debug_audio) {
            self.displaced.remove(&id);
            if let Some(mut t) = desired {
                t.effective = t.volume(vars);
                t.start = now;
                t.position = 0;
                self.tracks.insert(id, t);
            } else {
                self.tracks.remove(&id);
            }
        }
        if self.tracks.len() > 1024 {
            return Err("restored media instance limit exceeded".into());
        }
        Ok(())
    }

    /// Section 53 stores a blank command for a one-shot. A named load must
    /// not play the tail of a saved click or voice alongside the new cues
    /// issued by onLoad. Keep a one-shot if the saved script is waiting for it.
    pub(crate) fn prepare_named_load(&mut self, script: &Script) {
        let mut waiting = BTreeSet::new();
        let mut auto_wait = false;
        for caret in script.calls.iter().chain(std::iter::once(&script.active)) {
            match &caret.reason {
                Reason::Sound(id) => {
                    waiting.insert(id.as_str());
                }
                Reason::Auto(_) => auto_wait = true,
                // The click wait may still be revealing text before its AUTO timer.
                Reason::None if caret.status == 1 => auto_wait = true,
                _ => {}
            }
        }
        if auto_wait && script.auto {
            if let Some(ids) = &script.auto_sync_se {
                waiting.extend(ids.iter().map(String::as_str));
            }
        }
        self.tracks.retain(|key, track| {
            track.looping
                || key
                    .strip_prefix("se:")
                    .is_none_or(|id| waiting.contains(id))
        });
    }
    pub fn snapshot(&self, host: &dyn Host) -> Self {
        let mut copy = self.clone();
        for (id, t) in &mut copy.tracks {
            t.position = host.playback(id).position_ms;
        }
        copy
    }
    pub fn saved(&self, host: &dyn Host) -> Self {
        let mut copy = self.clone();
        // A fading-out voice/effect/music track has been stopped by script.
        // Its transient tail must not become an ordinary Play on load.
        copy.tracks
            .retain(|_, t| !t.stopping && (t.kind != MediaKind::Music || t.looping));
        copy.tracks.append(&mut copy.displaced);
        for (id, t) in &mut copy.tracks {
            if id.starts_with("video:") {
                // BOWS replays layer video from frame zero even at natural EOF.
                // Playhead positions are retained only by the rollback snapshot.
                t.position = 0;
                t.start = 0;
                t.finish = None;
                t.layer_eof = false;
            } else {
                if !self.displaced.contains_key(id) {
                    t.position = host.playback(id).position_ms;
                }
            }
        }
        copy
    }
    /// Prepare resource paths first. A failure during host publication restarts
    /// only touched channels, using their previously captured playheads.
    pub fn activate(
        &mut self,
        host: &dyn Host,
        old: &Self,
        bank: Option<Box<dyn crate::MediaRestore>>,
    ) -> Result<()> {
        if let Some(bank) = bank {
            let mut group = Vec::with_capacity(self.tracks.len());
            let ramps = bank.supports_mix_ramps();
            for (id, track) in &mut self.tracks {
                let (play, controls) = track.restore_sequence(id, ramps);
                group.push(play);
                group.extend(controls);
            }
            return bank.publish(&group);
        }
        // External hosts without staged publication keep their existing API.
        let mut changed = Vec::<String>::new();
        let result = (|| {
            for (id, track) in &mut self.tracks {
                let (play, controls) = track.restore_sequence(id, true);
                host.media(&play)?;
                changed.push(id.clone());
                for control in controls {
                    host.media(&control)?;
                }
            }
            for id in old
                .tracks
                .keys()
                .filter(|id| !self.tracks.contains_key(*id))
            {
                host.media(&Media::Stop {
                    id: id.clone(),
                    fade_ms: 0,
                })?;
                changed.push(id.clone());
            }
            Ok::<_, String>(())
        })();
        if let Err(cause) = result {
            let mut failures = Vec::new();
            for id in changed.into_iter().rev() {
                let request = old
                    .tracks
                    .get(&id)
                    .map(|t| t.request(&id, true))
                    .unwrap_or(Media::Stop { id, fade_ms: 0 });
                if let Err(e) = host.media(&request) {
                    failures.push(e);
                }
            }
            if !failures.is_empty() {
                return Err(format!("{cause}, media rollback: {}", failures.join(", ")));
            }
            return Err(cause);
        }
        Ok(())
    }
}

pub(crate) fn command(c: &mut Core, t: &Tag) -> Result<()> {
    apply(c, t, c.restoring)
}

/// Reinstating a saved loop does not replay its historical opening fade.
pub(crate) fn replay_saved(c: &mut Core, t: &Tag) -> Result<()> {
    apply(c, t, false)
}

fn apply(c: &mut Core, t: &Tag, script_during_load: bool) -> Result<()> {
    let id = t.field("id");
    let kind = match t.name.as_str() {
        "voice" => MediaKind::Voice,
        "video" | "setonvideofinish" | "delonvideofinish" => MediaKind::Video,
        "setonsoundfinish" | "delonsoundfinish" if t.has("id") => MediaKind::Sound,
        "seplay" | "sefadein" | "sefadeout" | "sefade" | "sestop" | "sepan" => MediaKind::Sound,
        _ => MediaKind::Music,
    };
    let key = match kind {
        MediaKind::Music => "bgm".to_owned(),
        MediaKind::Video if id.is_empty() => "video".to_owned(),
        MediaKind::Video => {
            if let Some(channel) = c.game.scene.next_video(id) {
                channel.to_owned()
            } else {
                if t.name != "video" {
                    return Ok(());
                }
                // A renamed layer can still be playing on its original channel.
                // Reusing its old path must not replace the renamed instance.
                let name = crate::scene::canonical(id)?;
                let key = format!("video:{name}");
                if c.game.media.tracks.contains_key(&key)
                    && c.game
                        .scene
                        .video_owner(&key)
                        .is_some_and(|owner| owner != name)
                {
                    (1..=1024)
                        .map(|i| format!("{key}#{i}"))
                        .find(|k| !c.game.media.tracks.contains_key(k))
                        .ok_or("video instance limit exceeded")?
                } else {
                    key
                }
            }
        }
        _ => format!("se:{id}"),
    };
    let jumping = c.game.script.debug_target.is_some();
    if jumping && (kind == MediaKind::Voice || key == "video") {
        return Ok(());
    }
    let mut reg = t.clone();
    if t.has("label") && !t.has("file") {
        reg.fields
            .insert("file".into(), c.game.script.active.file.clone());
    }
    if matches!(
        t.name.as_str(),
        "setonvideofinish" | "delonvideofinish" | "setonsoundfinish" | "delonsoundfinish"
    ) {
        if let Some(track) = c.game.media.tracks.get_mut(&key) {
            if !track.layer_eof {
                track.finish = t.name.starts_with("set").then_some(reg);
            }
        }
        return Ok(());
    }
    if matches!(
        t.name.as_str(),
        "splay" | "seplay" | "sfadein" | "sefadein" | "sxfade" | "voice" | "video"
    ) {
        // A normal SE/voice command replaces the named channel even when
        // the new asset is missing or suppressed. Restore and debug replay
        // own a separate candidate bank until publication succeeds.
        if !jumping && !c.restoring && matches!(kind, MediaKind::Sound | MediaKind::Voice) {
            if c.game.media.tracks.contains_key(&key) {
                c.host.media(&Media::Stop {
                    id: key.clone(),
                    fade_ms: 0,
                })?;
                c.game.media.displace(&key);
            }
            // Entering an unread script block can turn command skip off.
            // A direct SE dispatch observes the resulting live switches.
            let s = &c.game.script;
            if t.num("skippable", 0) != 0 && s.allow_skip && (s.skip || s.control_skip) {
                return Ok(());
            }
        }
        if c.game.media.tracks.len() + c.game.media.displaced.len() >= 1024
            && c.game.media.archived(&key).is_none()
        {
            return Err("media instance budget exceeded".into());
        }
        let music = !jumping && !c.restoring && kind == MediaKind::Music;
        let cross = music && t.name == "sxfade";
        if music {
            let stop = !cross && c.game.media.tracks.contains_key(&key);
            c.host.retire_music(stop.then_some(0))?;
            if stop {
                c.game.media.displace(&key);
            }
        }
        let failed_cross = |c: &mut Core| -> Result<()> {
            if cross && c.game.media.tracks.contains_key(&key) {
                c.host.retire_music(Some(t.ms("time")))?;
                c.game.media.displace(&key);
            }
            Ok(())
        };
        let path = match c.resolve(t.field("file")) {
            Ok(Some(path)) => path,
            other => {
                failed_cross(c)?;
                return Err(other
                    .err()
                    .unwrap_or_else(|| "no media file selected".into()));
            }
        };
        // The host selects the concrete codec and extension, including paired streams.
        let mut track = Track {
            gain_key: Default::default(),
            kind,
            source: t.clone(),
            path,
            gain: t.num("gain", 1000),
            pan: t.num("pan", 0),
            start: c.now,
            position: 0,
            layer_eof: false,
            looping: t.flag("loop", kind == MediaKind::Music),
            finish: None,
            effective: 0.,
            stopping: false,
            restore_mix: None,
        };
        track.effective = track.volume(&c.game.vars);
        if script_during_load && kind != MediaKind::Video {
            let attack = t.ms("time");
            if attack > 0 {
                track.mix_plan().attack_ms = attack;
            }
        }
        let insertion = if kind == MediaKind::Video && !id.is_empty() {
            Some(c.game.scene.insertion(id)?)
        } else {
            if kind == MediaKind::Video && !matches!(t.num("skip", 1), 0..=2) {
                return Err("unknown video skip policy".into());
            }
            None
        };
        if jumping && kind != MediaKind::Video {
            if t.event {
                return Ok(());
            }
            return c.game.media.remember(key, track.looping.then_some(track));
        }
        let prior = if insertion.is_some() && c.game.media.tracks.contains_key(&key) {
            match c.restore_bank.as_ref() {
                Some(b) => b.still(&key),
                None if !c.restoring => c.host.video_still(&key),
                _ => None,
            }
        } else {
            None
        };
        let status = if !c.restoring {
            if let Err(error) = c.host.media(&track.request(&key, false)) {
                failed_cross(c)?;
                return Err(error);
            }
            insertion.as_ref().map(|_| c.host.playback(&key))
        } else if let (Some(bank), Some(_)) = (c.restore_bank.as_mut(), &insertion) {
            Some(bank.stage(&track.request(&key, true))?)
        } else {
            None
        };
        if let Some(plan) = insertion {
            let unknown = status.is_none();
            let info = status.unwrap_or_default();
            let w = if info.width == 0 {
                c.options.width
            } else {
                info.width
            };
            let h = if info.height == 0 {
                c.options.height
            } else {
                info.height
            };
            let mut layer = Layer::new(Source::Video(key.as_str().into()), w, h);
            if unknown {
                c.game.scene.awaiting_extents = true;
                layer.pending_extent = Some((true, true));
            }
            c.game.scene.insert_ready(plan, layer);
            if let Some(old) = prior {
                c.game.scene.hold_replaced(&key, old);
            }
        } else if kind == MediaKind::Video {
            let script = &mut c.game.script;
            script.fullscreen = Some((script.active.status, t.num("skip", 1)));
            script.active.status = 7;
            c.input.movie_boundary();
        }
        c.game.media.displaced.remove(&key);
        c.game.media.tracks.insert(key, track);
        if kind == MediaKind::Video && !id.is_empty() {
            crate::persist::record(c, t);
            retire_layers(c)?;
        }
        return Ok(());
    }
    let desired = jumping
        .then(|| c.game.media.debug_audio.get(&key))
        .flatten();
    let selected = match desired {
        Some(track) => track.as_ref(),
        None => c.game.media.archived(&key),
    };
    let Some(track) = selected else { return Ok(()) };
    let mut candidate = track.clone();
    let fade_ms = t.ms("time");
    let request = match t.name.as_str() {
        "sstop" | "sestop" | "sfadeout" | "sefadeout" => {
            candidate.finish = None;
            candidate.stopping = true;
            if script_during_load && fade_ms != 0 {
                candidate.mix_plan().stop_ms = fade_ms;
            }
            Media::Stop {
                id: key.clone(),
                fade_ms,
            }
        }
        "sfade" | "sefade" => {
            if script_during_load && (fade_ms != 0 || candidate.restore_mix.is_some()) {
                RestoreMix::ramp(&mut candidate.mix_plan().volume, track.effective, fade_ms);
            }
            candidate.gain = t.num("gain", 0);
            candidate
                .source
                .fields
                .insert("gain".into(), candidate.gain.to_string());
            candidate.effective = candidate.volume(&c.game.vars);
            Media::Volume {
                id: key.clone(),
                volume: candidate.effective,
                fade_ms,
            }
        }
        "span" | "sepan" => {
            if script_during_load && (fade_ms != 0 || candidate.restore_mix.is_some()) {
                RestoreMix::ramp(&mut candidate.mix_plan().pan, track.pan_value(), fade_ms);
            }
            candidate.pan = t.num("pan", 0);
            candidate
                .source
                .fields
                .insert("pan".into(), candidate.pan.to_string());
            Media::Pan {
                id: key.clone(),
                pan: candidate.pan_value(),
                fade_ms,
            }
        }
        _ => return Err("unknown media control".into()),
    };
    if jumping {
        return c.game.media.remember(
            key,
            (candidate.looping && !candidate.stopping).then_some(candidate),
        );
    }
    if let Some(previous) = c.game.media.displaced.get_mut(&key) {
        if candidate.stopping {
            c.game.media.displaced.remove(&key);
        } else {
            *previous = candidate;
        }
        return Ok(());
    }
    if !c.restoring {
        c.host.media(&request)?;
    }
    if matches!(request, Media::Stop { fade_ms: 0, .. }) {
        c.game.media.tracks.remove(&key);
    } else {
        c.game.media.tracks.insert(key, candidate);
    }
    Ok(())
}

pub(crate) fn retire_layers(c: &mut Core) -> Result<()> {
    let retired = c
        .game
        .media
        .tracks
        .keys()
        .filter(|id| id.starts_with("video:") && c.game.scene.video_owner(id).is_none())
        .cloned()
        .collect::<Vec<_>>();
    for id in retired {
        if !c.restoring {
            c.host.media(&Media::Stop {
                id: id.clone(),
                fade_ms: 0,
            })?;
        }
        c.game.media.tracks.remove(&id);
    }
    Ok(())
}

pub(crate) fn poll(lua: &Lua) -> Result<()> {
    let skip = read(lua, |c| {
        let Some((_, policy)) = c.game.script.fullscreen else {
            return false;
        };
        match policy {
            1 => c.input.role(&c.game.bindings, 0) || c.game.script.skipping(),
            2 => c.input.role(&c.game.bindings, 1),
            _ => false,
        }
    });
    edit(lua, |c| {
        retire_layers(c)?;
        if skip {
            c.host.media(&Media::Stop {
                id: "video".into(),
                fade_ms: 0,
            })?;
            c.input.consumed = true;
        }
        let mut finished = Vec::new();
        let media = &mut c.game.media;
        if media.tracks.is_empty() {
            return Ok(());
        }
        media.statuses.clear();
        media.statuses.reserve(media.tracks.len());
        c.host.poll_media(
            &mut media.tracks.keys().map(String::as_str),
            &mut media.statuses,
        );
        if media.statuses.len() != media.tracks.len() {
            return Err("media snapshot length mismatch".into());
        }
        for ((id, track), status) in media.tracks.iter_mut().zip(&media.statuses) {
            if track.layer_eof {
                continue;
            }
            if id.starts_with("video:") && !status.playing && !status.paused {
                track.layer_eof = true;
                if let Some(callback) = track.finish.take() {
                    c.game
                        .script
                        .post_listener(callback, c.game.scene.transition.is_some())?;
                }
                continue;
            }
            if (!status.playing && !status.paused) || (skip && id == "video") {
                finished.push(id.clone());
                continue;
            }
            if !track.stopping && track.kind != MediaKind::Video {
                let volume = track.volume(&c.game.vars);
                if volume != track.effective {
                    c.host.media(&Media::Volume {
                        id: id.clone(),
                        volume,
                        fade_ms: 0,
                    })?;
                    track.effective = volume;
                }
            }
        }
        for id in finished {
            if let Some(track) = c.game.media.tracks.remove(&id) {
                if id == "video" {
                    if let Some((previous, _)) = c.game.script.fullscreen.take() {
                        c.game.script.active.status = previous;
                        c.input.movie_boundary();
                        c.input.hold = previous == 1 && c.game.allow_auto;
                    }
                }
                if let Some(callback) = track.finish {
                    c.game
                        .script
                        .post_listener(callback, c.game.scene.transition.is_some())?;
                }
            }
        }
        Ok(())
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    fn track(kind: MediaKind) -> Track {
        Track {
            gain_key: Default::default(),
            source: Tag::default(),
            kind,
            path: "x".into(),
            gain: 2000,
            pan: 0,
            start: 0,
            position: 0,
            layer_eof: false,
            looping: false,
            finish: None,
            effective: 0.,
            stopping: false,
            restore_mix: None,
        }
    }
    #[test]
    fn multiply_before_clamp() {
        let mut vars = Variables::default();
        vars.set("s.bgmvol", 500.into(), false).unwrap();
        assert_eq!(track(MediaKind::Music).volume(&vars), 1.);
    }

    #[test]
    fn named_load_keeps_a_waiting_caller_and_a_non_looping_layer() {
        let mut script = Script::default();
        script.active.wait(false, Reason::Sound("line".into()));
        script.select(String::new(), 0, true).unwrap();
        let mut media = MediaState::default();
        for (id, kind) in [
            ("se:line", MediaKind::Voice),
            ("se:click", MediaKind::Sound),
            ("video:1", MediaKind::Video),
        ] {
            media.tracks.insert(id.into(), track(kind));
        }
        media.prepare_named_load(&script);
        assert!(media.tracks.contains_key("se:line"));
        assert!(media.tracks.contains_key("video:1"));
        assert!(!media.tracks.contains_key("se:click"));
    }
}
