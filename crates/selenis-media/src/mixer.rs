// SPDX-License-Identifier: GPL-3.0-or-later
use super::{
    audio::{EffectCache, SeekHistory, Sound, Stereo},
    video::Movie,
    *,
};
use selenis_runtime::MediaKind;
use std::{
    collections::{BTreeMap, VecDeque},
    panic::{catch_unwind, AssertUnwindSafe},
    sync::MutexGuard,
};

const LIMIT: usize = 128;
const PICTURE_BUDGET: usize = 96 << 20;
const AUDIO_HIGH: usize = 16_384;
const AUDIO_LOW: usize = 8_192;
const FRAMES_PER_MS: u64 = SAMPLE_RATE as u64 / 1000;

fn frames(ms: u64) -> Result<u64> {
    ms.checked_mul(FRAMES_PER_MS)
        .ok_or_else(|| "media time overflow".into())
}
fn guard_codec<T>(f: impl FnOnce() -> Result<T>) -> Result<T> {
    catch_unwind(AssertUnwindSafe(f)).unwrap_or_else(|_| Err("media decoder panicked".into()))
}

#[derive(Default)]
pub(super) struct Control {
    serial: u64,
    producers: BTreeMap<u64, Producer>,
    history: SeekHistory,
    effects: EffectCache,
}
enum Producer {
    Audio(Sound),
    Movie(Box<Movie>),
}

#[derive(Default)]
struct VideoBudget {
    tracks: usize,
    pictures: usize,
    pcm: usize,
}
impl VideoBudget {
    fn held(&mut self, t: &Track) -> Result<()> {
        if !t.retained_tail() {
            return Ok(());
        }
        self.tracks += 1;
        self.pictures += t.image.as_ref().map_or(0, |b| b.rgba.len());
        if self.pictures > 96 << 20 || self.tracks > 32 {
            return Err("held layer budget".into());
        }
        Ok(())
    }
    fn add(&mut self, track: &Track, producer: &Producer, incoming: Option<&Batch>) -> Result<()> {
        let Producer::Movie(movie) = producer else {
            return Ok(());
        };
        let (images, samples) = movie.buffered();
        self.tracks += 1;
        self.pictures += images;
        self.pcm +=
            samples + 4 * (track.queue.len() + incoming.map_or(0, |batch| batch.samples.len()));
        if self.tracks > 32 || self.pictures > 96 << 20 || self.pcm > 4 << 20 {
            return Err("aggregate video track, picture or PCM limit exceeded".into());
        }
        Ok(())
    }
}

#[derive(Default)]
pub(super) struct Batch {
    pub samples: Vec<Stereo>,
    pub image: Option<Arc<Bitmap>>,
    pub duration: Option<u64>,
    pub ends_at: Option<u64>,
}

#[derive(Clone, Copy)]
struct Ramp {
    from: f32,
    target: f32,
    elapsed: u64,
    span: u64,
}
impl Ramp {
    fn new(x: f32) -> Self {
        Self {
            from: x,
            target: x,
            elapsed: 0,
            span: 0,
        }
    }
    fn value(self) -> f32 {
        if self.elapsed == self.span {
            self.target
        } else {
            self.from + (self.target - self.from) * (self.elapsed as f32 / self.span as f32)
        }
    }
    fn set(&mut self, target: f32, ms: u32) {
        *self = Self {
            from: self.value(),
            target,
            elapsed: 0,
            span: u64::from(ms) * FRAMES_PER_MS,
        };
    }
    fn advance(&mut self, count: u64) {
        self.elapsed = self.elapsed.saturating_add(count).min(self.span);
    }
}
#[derive(Clone)]
struct Request {
    id: String,
    file: String,
    kind: MediaKind,
    looping: bool,
}
struct Track {
    serial: u64,
    request: Request,
    visible: bool,
    stopped: bool,
    stopping: bool,
    paused: bool,
    frame: u64,
    duration: u64,
    ends_at: Option<u64>,
    loop_start: u64,
    volume: Ramp,
    pan: Ramp,
    attenuation: Ramp,
    pan_value: f32,
    gains: [f32; 2],
    has_audio: bool,
    awaiting_display: bool,
    queue: VecDeque<Stereo>,
    width: u32,
    height: u32,
    image: Option<Arc<Bitmap>>,
}
mod restore;

impl Track {
    fn status(&self, device_paused: bool) -> Playback {
        let paused = (device_paused || self.paused) && !self.stopped;
        Playback {
            playing: !self.stopped && !paused,
            paused,
            position_ms: self.current() / FRAMES_PER_MS,
            duration_ms: self.duration.div_ceil(FRAMES_PER_MS),
            width: self.width,
            height: self.height,
        }
    }
    fn retained_tail(&self) -> bool {
        self.visible
            && self.stopped
            && !self.stopping
            && self.request.kind == MediaKind::Video
            && self.request.id.starts_with("video:")
            && self.image.is_some()
            && self.ends_at == Some(self.frame)
    }
    fn current(&self) -> u64 {
        if self.duration == 0 || self.frame < self.duration {
            return self.frame;
        }
        if !self.request.looping {
            return self.duration;
        }
        self.loop_start + (self.frame - self.loop_start) % (self.duration - self.loop_start)
    }
    fn install(&mut self, batch: Batch) {
        if let Some(frame) = batch.image {
            self.image = Some(frame);
        }
        if let Some(duration) = batch.duration {
            self.duration = duration;
        }
        if let Some(end) = batch.ends_at {
            self.ends_at = Some(end);
        }
        self.queue.extend(batch.samples);
        self.advance(0);
    }
    fn stop(&mut self, ms: u32) {
        self.stopping = true;
        self.attenuation.set(0., ms);
        if ms == 0 || self.awaiting_display {
            self.stopped = true;
        }
    }
    fn apply_mix_control(&mut self, command: &Media) -> Result<()> {
        match *command {
            Media::Stop { fade_ms, .. } => self.stop(fade_ms),
            Media::Volume {
                volume, fade_ms, ..
            } if volume.is_finite() => self.volume.set(volume.clamp(0., 1.), fade_ms),
            Media::Pan { pan, fade_ms, .. } if pan.is_finite() => {
                self.pan.set(pan.clamp(-1., 1.), fade_ms)
            }
            _ => return Err("invalid media control value".into()),
        }
        Ok(())
    }
    fn advance(&mut self, n: u64) {
        self.volume.advance(n);
        self.pan.advance(n);
        self.attenuation.advance(n);
        self.frame = self.frame.saturating_add(n);
        if let Some(end) = self.ends_at {
            if self.frame >= end {
                self.frame = end;
                self.stopped = true;
            }
        }
        if self.stopping && self.attenuation.elapsed == self.attenuation.span {
            self.stopped = true;
        }
    }
    fn silent_tick(&mut self, count: u64) {
        if self.paused || self.stopped || self.awaiting_display && !self.stopping {
            return;
        }
        let consume = count.min(self.queue.len() as u64) as usize;
        self.queue.drain(..consume);
        self.advance(count);
    }
    // Only an active source that still owes samples counts as starvation.
    fn mix_into(&mut self, out: &mut [[f32; 2]]) -> bool {
        if self.stopped || self.paused || !self.has_audio {
            return false;
        }
        for frame in out {
            let Some(pcm) = self.queue.pop_front() else {
                return !self.awaiting_display && self.ends_at.is_none_or(|end| self.frame < end);
            };
            let pan = self.pan.value();
            if self.pan_value != pan {
                let (sin, cos) = (pan * std::f32::consts::FRAC_PI_4).sin_cos();
                let scale = std::f32::consts::FRAC_1_SQRT_2;
                self.gains = [scale * (cos - sin), scale * (cos + sin)];
                self.pan_value = pan;
            }
            let gain = (self.volume.value() * self.attenuation.value()).clamp(0., 1.);
            for i in 0..2 {
                let sample = f32::from(pcm[i]) / if pcm[i] < 0 { 32768. } else { 32767. };
                frame[i] += sample * gain * self.gains[i];
            }
            self.advance(1);
            if self.stopped {
                break;
            }
        }
        false
    }
}

#[derive(Default)]
pub(super) struct Mixer {
    tracks: Vec<Track>,
    pub paused: bool,
    pub output_active: bool,
    pub output_muted: bool,
}
impl Mixer {
    fn track(&self, id: &str) -> Option<&Track> {
        self.tracks.iter().find(|t| t.visible && t.request.id == id)
    }
    pub fn playback(&self, id: &str) -> Playback {
        let Some(t) = self.track(id) else {
            return Playback::default();
        };
        t.status(self.paused)
    }
    pub(super) fn still(&self, id: &str) -> Option<Arc<Bitmap>> {
        let track = self.track(id)?;
        if track.stopped && !track.retained_tail() {
            return None;
        }
        track.image.clone()
    }
    pub fn video(&mut self, id: &str) -> Option<Arc<Bitmap>> {
        let track = self
            .tracks
            .iter_mut()
            .find(|t| t.visible && t.request.id == id)?;
        if track.stopped && !track.retained_tail() {
            return None;
        }
        // The first display request starts elapsed time even when the
        // container intentionally delays its first picture.
        track.awaiting_display = false;
        track.image.clone()
    }
    /// No decoder calls, allocation, lock acquisition or resource destruction.
    pub fn mix(&mut self, stereo: &mut [i16]) -> bool {
        if self.paused || self.tracks.is_empty() {
            return false;
        }
        let mut starved = false;
        const FRAMES: usize = 256;
        let even = stereo.len() & !1;
        for chunk in stereo[..even].chunks_mut(FRAMES * 2) {
            let mut sum = [[0f32; 2]; FRAMES];
            for track in &mut self.tracks {
                starved |= track.mix_into(&mut sum[..chunk.len() / 2]);
            }
            for (sample, value) in chunk.iter_mut().zip(sum.iter().flatten()) {
                let x = value.clamp(-1., 1.);
                *sample = (x * if x < 0. { 32768. } else { 32767. }).round() as i16;
            }
        }
        starved
    }
}

struct Start {
    request: Request,
    volume: f32,
    pan: f32,
    fade_ms: u32,
    crossfade: bool,
    ms: u64,
    paused: bool,
}
impl MediaHost {
    fn lock_mixer(&self) -> Result<MutexGuard<'_, Mixer>> {
        self.mixer.lock().map_err(|_| "media mixer poisoned".into())
    }
    fn prepare(
        &self,
        start: &Start,
        serial: u64,
        owner: &mut Control,
        available: usize,
    ) -> Result<(Track, Producer)> {
        let request = &start.request;
        if request.id.is_empty()
            || request.id.len() > 1024
            || !start.volume.is_finite()
            || !start.pan.is_finite()
        {
            return Err("invalid media request".into());
        }
        let position = frames(start.ms)?;
        let mut track = Track {
            serial,
            request: request.clone(),
            visible: true,
            stopped: false,
            stopping: false,
            paused: start.paused,
            frame: position,
            duration: 0,
            ends_at: None,
            loop_start: 0,
            volume: Ramp::new(start.volume.clamp(0., 1.)),
            pan: Ramp::new(start.pan.clamp(-1., 1.)),
            attenuation: Ramp::new(if start.fade_ms == 0 { 1. } else { 0. }),
            pan_value: f32::NAN,
            gains: [0.; 2],
            has_audio: true,
            awaiting_display: false,
            queue: VecDeque::with_capacity(AUDIO_HIGH),
            width: 0,
            height: 0,
            image: None,
        };
        track.attenuation.set(1., start.fade_ms);
        let producer = if request.kind == MediaKind::Video {
            let mut movie = Movie::open(
                &self.resources,
                &self.decoder,
                &request.file,
                request.id.starts_with("video:"),
                request.looping,
            )?;
            let info = movie.metadata();
            track.width = info.width;
            track.height = info.height;
            track.has_audio = info.has_audio;
            track.awaiting_display = !info.has_audio && request.id.starts_with("video:");
            track.duration = movie.duration();
            if track.duration > 0 && position > track.duration {
                return Err("video seek past duration".into());
            }
            let first = movie.pump(position, 0, available)?;
            track.install(first);
            Producer::Movie(Box::new(movie))
        } else {
            let effects = (request.kind == MediaKind::Sound && !request.looping)
                .then_some(&mut owner.effects);
            let mut sound = Sound::open(&self.resources, &request.file, effects)?;
            track.duration = sound.duration();
            track.loop_start = sound.loop_start();
            if position > track.duration {
                return Err("sound seek past duration".into());
            }
            if !request.looping {
                track.ends_at = Some(track.duration);
            }
            sound.resume(position, &owner.history)?;
            track.queue.extend(sound.fill(
                position,
                AUDIO_HIGH,
                request.looping,
                &mut owner.history,
            )?);
            track.advance(0);
            Producer::Audio(sound)
        };
        Ok((track, producer))
    }
    fn free_pictures(&self, owner: &Control, keep: impl Fn(&Track) -> bool) -> Result<usize> {
        let mixer = self.lock_mixer()?;
        let mut used = VideoBudget::default();
        for t in &mixer.tracks {
            if !keep(t) {
                continue;
            }
            if t.stopped {
                used.held(t)?;
            } else if let Some(p) = owner.producers.get(&t.serial) {
                used.add(t, p, None)?;
            }
        }
        Ok(PICTURE_BUDGET.saturating_sub(used.pictures))
    }
    fn start(&self, owner: &mut Control, start: Start) -> Result<()> {
        let serial = owner
            .serial
            .checked_add(1)
            .ok_or("media instance counter overflow")?;

        let cross = start.crossfade && start.fade_ms != 0;
        // One logical channel owns at most one outgoing ramp. In particular
        // A→B→C must retire A, even if B was not yet audible or already ended.
        let keep = |t: &Track| {
            t.request.id != start.request.id || (cross && t.visible && !t.paused && !t.stopped)
        };
        let available = if start.request.kind == MediaKind::Video {
            self.free_pictures(owner, keep)?
        } else {
            0
        };
        let (new, producer) = guard_codec(|| self.prepare(&start, serial, owner, available))?;
        let mut mixer = self.lock_mixer()?;
        let retained = mixer
            .tracks
            .iter()
            .filter(|t| (!t.stopped || t.retained_tail()) && keep(t))
            .count();
        if retained >= LIMIT {
            return Err("concurrent media limit exceeded".into());
        }
        if start.request.kind == MediaKind::Video {
            let mut budget = VideoBudget::default();
            budget.add(&new, &producer, None)?;
            for old in &mixer.tracks {
                if !keep(old) {
                    continue;
                }
                if old.stopped {
                    budget.held(old)?;
                    continue;
                }
                if let Some(feed) = owner.producers.get(&old.serial) {
                    budget.add(old, feed, None)?;
                }
            }
        }
        for t in &mut mixer.tracks {
            if t.request.id == start.request.id {
                let ramp = if keep(t) { start.fade_ms } else { 0 };
                t.visible = false;
                t.stop(ramp);
            }
        }
        owner.serial = serial;
        owner.producers.insert(serial, producer);
        mixer.tracks.push(new);
        let removed = collect_finished(&mut mixer);
        drop(mixer);
        for serial in removed {
            owner.producers.remove(&serial);
        }
        Ok(())
    }
    pub fn retire_music(&self, primary_fade: Option<u32>) -> Result<()> {
        let mut owner = self.control.lock().map_err(|_| "media control poisoned")?;
        let mut mixer = self.lock_mixer()?;
        for t in mixer.tracks.iter_mut().filter(|t| t.request.id == "bgm") {
            if !t.visible {
                t.stop(0);
            } else if let Some(fade) = primary_fade {
                t.visible = false;
                t.stop(if t.paused { 0 } else { fade });
            }
        }
        let retired = collect_finished(&mut mixer);
        drop(mixer);
        for id in retired {
            owner.producers.remove(&id);
        }
        Ok(())
    }

    pub(super) fn apply(&self, owner: &mut Control, command: &Media) -> Result<()> {
        let id = match command {
            Media::Play {
                id,
                file,
                kind,
                looping,
                volume,
                pan,
                fade_ms,
                crossfade,
                start_ms,
            } => {
                let request = Request {
                    id: id.clone(),
                    file: file.clone(),
                    kind: *kind,
                    looping: *looping,
                };
                return self.start(
                    owner,
                    Start {
                        request,
                        volume: *volume,
                        pan: *pan,
                        fade_ms: *fade_ms,
                        crossfade: *crossfade,
                        ms: *start_ms,
                        paused: false,
                    },
                );
            }
            Media::Seek { id, ms } => {
                let start = {
                    let mixer = self.lock_mixer()?;
                    let track = mixer.track(id).ok_or("seek needs a live media channel")?;
                    Start {
                        request: track.request.clone(),
                        volume: track.volume.target,
                        pan: track.pan.target,
                        fade_ms: 0,
                        crossfade: false,
                        ms: *ms,
                        paused: track.paused,
                    }
                };
                return self.start(owner, start);
            }
            Media::Pause { id, .. }
            | Media::Stop { id, .. }
            | Media::Volume { id, .. }
            | Media::Pan { id, .. } => id,
        };
        let mut mixer = self.lock_mixer()?;
        for track in mixer.tracks.iter_mut().filter(|t| &t.request.id == id) {
            match *command {
                Media::Pause { paused, .. } => track.paused = paused,
                _ if !track.visible => continue,
                _ => track.apply_mix_control(command)?,
            }
        }
        let removed = collect_finished(&mut mixer);
        drop(mixer);
        for serial in removed {
            owner.producers.remove(&serial);
        }
        Ok(())
    }
    pub(super) fn advance(&self, owner: &mut Control, delta_ms: u32) -> Result<Vec<StreamFailure>> {
        let (pending, retired) = {
            let mut mixer = self.lock_mixer()?;
            if mixer.paused {
                return Ok(Vec::new());
            }
            let audible = mixer.output_active;
            let delta = u64::from(delta_ms) * FRAMES_PER_MS;
            for t in &mut mixer.tracks {
                if !audible || !t.has_audio {
                    t.silent_tick(delta);
                }
            }
            let retired = collect_finished(&mut mixer);
            let pending = mixer
                .tracks
                .iter()
                .filter(|t| {
                    !t.paused
                        && !t.stopped
                        && !t.awaiting_display
                        && (t.request.kind == MediaKind::Video
                            || (t.queue.len() < AUDIO_LOW
                                && t.ends_at
                                    .is_none_or(|end| t.frame + (t.queue.len() as u64) < end)))
                })
                .map(|t| (t.serial, t.frame, t.queue.len(), t.request.looping))
                .collect::<Vec<_>>();
            (pending, retired)
        };
        for serial in retired {
            owner.producers.remove(&serial);
        }
        let mut failures = Vec::new();
        for (serial, frame, queued, looping) in pending {
            let available = if matches!(owner.producers.get(&serial), Some(Producer::Movie(_))) {
                self.free_pictures(owner, |t| t.serial != serial)?
            } else {
                0
            };
            let Some(producer) = owner.producers.get_mut(&serial) else {
                continue;
            };
            // A panic or a poisoned mixer is not a recoverable file error.
            let result = guard_codec(|| {
                Ok(match producer {
                    Producer::Audio(sound) => sound
                        .fill(
                            frame + queued as u64,
                            AUDIO_HIGH.saturating_sub(queued),
                            looping,
                            &mut owner.history,
                        )
                        .map(|samples| Batch {
                            samples,
                            ..Default::default()
                        }),
                    Producer::Movie(movie) => movie.pump(frame, queued, available),
                })
            })?;
            let mut mixer = self.lock_mixer()?;
            let result = result.and_then(|batch| {
                if matches!(owner.producers.get(&serial), Some(Producer::Movie(_))) {
                    let mut budget = VideoBudget::default();
                    for t in &mixer.tracks {
                        if t.stopped {
                            budget.held(t)?;
                            continue;
                        }
                        if let Some(feed) = owner.producers.get(&t.serial) {
                            budget.add(t, feed, (t.serial == serial).then_some(&batch))?;
                        }
                    }
                }
                Ok(batch)
            });
            if let Some(t) = mixer
                .tracks
                .iter_mut()
                .find(|t| t.serial == serial && !t.stopped)
            {
                let result = result.and_then(|batch| {
                    if batch.image.is_some() {
                        if let Some(Producer::Movie(movie)) = owner.producers.get_mut(&serial) {
                            movie.refill(&mut t.image)?;
                        }
                    }
                    Ok(batch)
                });
                match result {
                    Ok(batch) => t.install(batch),
                    Err(e) => {
                        t.stopped = true;
                        if t.request.kind == MediaKind::Video {
                            // Keep the last good picture until its layer is
                            // replaced. The script receives a failure, not EOF.
                            t.ends_at = Some(t.frame);
                        }
                        failures.push(StreamFailure {
                            channel: t.visible.then(|| t.request.id.clone()),
                            error: e,
                        });
                    }
                }
            }
        }
        if !failures.is_empty() {
            let removed = collect_finished(&mut *self.lock_mixer()?);
            for serial in removed {
                owner.producers.remove(&serial);
            }
        }
        Ok(failures)
    }
}
fn collect_finished(mixer: &mut Mixer) -> Vec<u64> {
    let mut retired = Vec::new();
    mixer.tracks.retain_mut(|t| {
        if !t.stopped {
            return true;
        }
        // Retire the producer once. EOF leaves an immutable still on the named
        // layer until the script removes it or replaces the source.
        if t.serial != 0 {
            retired.push(t.serial);
            t.serial = 0;
        }
        t.retained_tail()
    });
    retired
}
