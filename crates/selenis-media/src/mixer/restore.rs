// SPDX-License-Identifier: GPL-3.0-or-later
//! An unpublished bank for a single restore. Preparation never locks the
//! device mixer. Rejected loads cannot play any candidate samples.
use super::*;
use selenis_runtime::MediaRestore;

struct Candidate {
    host: Arc<MediaHost>,
    ready: BTreeMap<String, (Media, Track, Producer)>,
}

impl MediaHost {
    pub fn restore_bank(self: &Arc<Self>) -> Box<dyn MediaRestore> {
        Box::new(Candidate {
            host: self.clone(),
            ready: BTreeMap::new(),
        })
    }
}

impl MediaRestore for Candidate {
    fn stage(&mut self, command: &Media) -> Result<Playback> {
        let Media::Play {
            id,
            file,
            kind,
            looping,
            volume,
            pan,
            start_ms,
            fade_ms,
            ..
        } = command
        else {
            return Err("only playback can be staged".into());
        };
        if let Some((old, t, _)) = self.ready.get(id) {
            if *old == *command {
                return Ok(t.status(false));
            }
        }
        if self.ready.len() >= LIMIT && !self.ready.contains_key(id) {
            return Err("concurrent media limit exceeded".into());
        }
        let start = Start {
            request: Request {
                id: id.clone(),
                file: file.clone(),
                kind: *kind,
                looping: *looping,
            },
            volume: *volume,
            pan: *pan,
            fade_ms: *fade_ms,
            crossfade: false,
            ms: *start_ms,
            paused: false,
        };
        let host = &self.host;
        let mut budget = VideoBudget::default();
        if *kind == MediaKind::Video {
            for (key, (_, t, feed)) in &self.ready {
                if key != id {
                    budget.add(t, feed, None)?;
                }
            }
        }
        let available = PICTURE_BUDGET.saturating_sub(budget.pictures);
        let (track, producer) = {
            let mut owner = host.control.lock().map_err(|_| "media control poisoned")?;
            guard_codec(|| host.prepare(&start, 0, &mut owner, available))?
        };
        if *kind == MediaKind::Video {
            budget.add(&track, &producer, None)?;
        }
        let playback = track.status(false);
        self.ready
            .insert(id.clone(), (command.clone(), track, producer));
        Ok(playback)
    }
    fn playback(&self, id: &str) -> Playback {
        self.ready
            .get(id)
            .map_or_else(Playback::default, |(_, t, _)| t.status(false))
    }
    fn still(&self, id: &str) -> Option<Arc<Bitmap>> {
        self.ready.get(id)?.1.image.clone()
    }
    fn supports_mix_ramps(&self) -> bool {
        true
    }

    fn publish(mut self: Box<Self>, commands: &[Media]) -> Result<()> {
        // Each producer has one Play and up to three independent envelopes.
        if commands.len() > 4 * LIMIT {
            return Err("concurrent media limit exceeded".into());
        }
        // Drop superseded prerolls before checking the final picture budget.
        self.ready.retain(|id, _| {
            commands
                .iter()
                .any(|c| matches!(c, Media::Play{id:k,..} if k==id))
        });
        let mut channels = 0;
        for group in commands.chunk_by(|_, b| !matches!(b, Media::Play { .. })) {
            let [play @ Media::Play { id, .. }, controls @ ..] = group else {
                return Err("restore control without a channel".into());
            };
            self.stage(play)?;
            channels += 1;
            // A stopped, reordered or unrelated channel must never absorb controls.
            // Arm the same envelopes as live playback before swapping the mixer.
            let (_, track, _) = self.ready.get_mut(id).ok_or("missing staged track")?;
            let mut previous = 0;
            for control in controls {
                let (order, key, ms) = match control {
                    Media::Volume { id, fade_ms, .. } => (1, id, *fade_ms),
                    Media::Pan { id, fade_ms, .. } => (2, id, *fade_ms),
                    Media::Stop { id, fade_ms } => (3, id, *fade_ms),
                    _ => return Err("invalid restore control".into()),
                };
                if previous >= order || key != id || ms == 0 {
                    return Err("invalid restore control order, target or time".into());
                }
                track.apply_mix_control(control)?;
                previous = order;
            }
        }
        if self.ready.len() != channels {
            return Err("duplicate restore channel".into());
        }
        let mut tracks = Vec::with_capacity(self.ready.len());
        let mut producers = BTreeMap::new();
        let mut owner = self
            .host
            .control
            .lock()
            .map_err(|_| "media control poisoned")?;
        let mut serial = owner.serial;
        for (_, mut track, producer) in self.ready.into_values() {
            serial = serial
                .checked_add(1)
                .ok_or("media instance counter overflow")?;
            track.serial = serial;
            tracks.push(track);
            producers.insert(serial, producer);
        }
        // No fallible work, allocation, destruction or worker joins while
        // holding the audio lock. Preserve pause, mute and device ownership.
        let mut mixer = self.host.lock_mixer()?;
        std::mem::swap(&mut tracks, &mut mixer.tracks);
        std::mem::swap(&mut producers, &mut owner.producers);
        owner.serial = serial;
        drop(mixer);
        drop(owner);
        Ok(())
    }
}
