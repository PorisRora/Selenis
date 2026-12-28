// SPDX-License-Identifier: GPL-3.0-or-later
//! Exactly one owner of the full-screen "video" channel. The mixer still
//! owns every other channel, including named layer videos.
use crate::runtime::{Media, MediaKind, Playback, Result};
use selenis_content::{ResourceStream, Resources};
use std::{
    collections::BTreeMap,
    sync::{
        atomic::{AtomicI64, Ordering},
        Arc, Mutex, Weak,
    },
};

static NEXT: AtomicI64 = AtomicI64::new(1);
static SOURCES: Mutex<BTreeMap<i64, Weak<Clip>>> = Mutex::new(BTreeMap::new());

fn unavailable<T>(_: T) -> String {
    "platform movie state unavailable".into()
}
pub(crate) struct Clip {
    pub token: i64,
    pub source: ResourceStream,
    pub status: Mutex<Playback>,
}
pub(crate) fn clip(token: i64) -> Option<Arc<Clip>> {
    SOURCES.lock().ok()?.get(&token)?.upgrade()
}

#[derive(Default, Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Controls {
    pub channels: Option<(i32, i32, i32)>,
    pub seek: Option<i64>,
}

struct Active {
    clip: Arc<Clip>,
    volume: f32,
    pan: f32,
    paused: bool,
    pending: Controls,
}

fn gain(v: f32) -> i32 {
    (v.clamp(0., 1.) * 1000.).round() as i32
}
impl Active {
    fn mix(&mut self, fade_ms: u32) {
        self.pending.channels = Some((
            gain(self.volume * (1. - self.pan.max(0.))),
            gain(self.volume * (1. + self.pan.min(0.))),
            fade_ms.min(i32::MAX as u32) as i32,
        ));
    }

    fn control(&mut self, command: &Media) -> Result<()> {
        match *command {
            Media::Pause { paused, .. } => self.paused = paused,
            Media::Volume {
                volume, fade_ms, ..
            } if volume.is_finite() => {
                self.volume = volume.clamp(0., 1.);
                self.mix(fade_ms);
            }
            Media::Pan { pan, fade_ms, .. } if pan.is_finite() => {
                self.pan = pan.clamp(-1., 1.);
                self.mix(fade_ms);
            }
            Media::Seek { ms, .. } => {
                self.pending.seek = Some(ms.try_into().map_err(|_| "movie seek out of range")?);
            }
            _ => return Err("invalid movie control".into()),
        }
        Ok(())
    }
}

impl Drop for Active {
    fn drop(&mut self) {
        // An in-flight read can finish on its Arc. Future platform events
        // for the retired token cannot affect the next movie.
        if let Ok(mut sources) = SOURCES.lock() {
            sources.remove(&self.clip.token);
        }
    }
}

#[derive(Default)]
pub(crate) struct Movies {
    active: Mutex<Option<Active>>,
}

impl Movies {
    pub fn request(
        &self,
        resources: &Resources,
        command: &Media,
        mixer: impl FnOnce(&Media) -> Result<()>,
    ) -> Result<()> {
        let (id, play) = match command {
            Media::Play { id, .. } => (id, true),
            Media::Stop { id, .. }
            | Media::Pause { id, .. }
            | Media::Seek { id, .. }
            | Media::Volume { id, .. }
            | Media::Pan { id, .. } => (id, false),
        };
        if id != "video" {
            return mixer(command);
        }
        let mut active = self.active.lock().map_err(unavailable)?;
        if let Media::Play {
            file,
            kind: MediaKind::Video,
            looping: false,
            start_ms: 0,
            volume,
            pan,
            ..
        } = command
        {
            if file.rsplit_once('.').is_some_and(|(_, ext)| {
                ["mp4", "m4v", "webm", "3gp"]
                    .iter()
                    .any(|x| x.eq_ignore_ascii_case(ext))
            }) {
                if !volume.is_finite() || !pan.is_finite() {
                    return Err("invalid movie gain".into());
                }
                let source = resources
                    .open(file)
                    .map_err(|e| e.to_string())?
                    .ok_or("missing platform movie")?;
                if source.is_empty() {
                    return Err("empty platform movie".into());
                }
                let token = NEXT
                    .try_update(Ordering::Relaxed, Ordering::Relaxed, |n| n.checked_add(1))
                    .map_err(|_| "movie tokens exhausted")?;
                let clip = Arc::new(Clip {
                    token,
                    source,
                    status: Mutex::new(Playback {
                        playing: true,
                        ..Playback::default()
                    }),
                });
                let mut next = Active {
                    clip,
                    volume: volume.clamp(0., 1.),
                    pan: pan.clamp(-1., 1.),
                    paused: false,
                    pending: Controls::default(),
                };
                if next.pan != 0. {
                    next.mix(0);
                }
                SOURCES
                    .lock()
                    .map_err(unavailable)?
                    .insert(token, Arc::downgrade(&next.clip));
                // Finish preparing the source before displacing an existing
                // mixer track. Failure drops only the unpublished token.
                mixer(&Media::Stop {
                    id: id.clone(),
                    fade_ms: 0,
                })?;
                *active = Some(next);
                return Ok(());
            }
        }
        if play || matches!(command, Media::Stop { .. }) {
            // Mixer preparation can fail. Retire the platform view only
            // after a successful switch, never on an unrelated layer command.
            mixer(command)?;
            *active = None;
            return Ok(());
        }
        match active.as_mut() {
            Some(movie) => movie.control(command),
            None => mixer(command),
        }
    }

    pub fn playback(&self) -> Option<Playback> {
        let mut active = self.active.lock().ok()?;
        let current = active.as_ref()?;
        let mut status = *current.clip.status.lock().ok()?;
        if !status.playing && !status.paused {
            *active = None;
        } else if current.paused {
            status.playing = false;
            status.paused = true;
        }
        Some(status)
    }

    pub fn presentation(
        &self,
        foreground: bool,
        closing: bool,
    ) -> Result<(i64, i32, bool, Controls)> {
        let mut active = self.active.lock().map_err(unavailable)?;
        if closing {
            *active = None;
        }
        Ok(match active.as_mut() {
            None => (0, 0, false, Controls::default()),
            Some(m) => (
                m.clip.token,
                gain(m.volume),
                foreground && !m.paused,
                std::mem::take(&mut m.pending),
            ),
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::RefCell;

    fn assets() -> Resources {
        Resources::from_memory([("intro.mp4", vec![1, 2, 3]), ("empty.webm", Vec::new())]).unwrap()
    }
    fn start(file: &str) -> Media {
        Media::Play {
            id: "video".into(),
            file: file.into(),
            kind: MediaKind::Video,
            looping: false,
            volume: 0.8,
            pan: 0.,
            fade_ms: 0,
            crossfade: false,
            start_ms: 0,
        }
    }
    #[test]
    fn replacements_commit_after_preparation_and_do_not_capture_layers() {
        let files = assets();
        let m = Movies::default();
        let calls = RefCell::new(Vec::new());
        let mixer = |c: &Media| {
            calls.borrow_mut().push(c.clone());
            Ok(())
        };
        let stop = Media::Stop {
            id: "video".into(),
            fade_ms: 0,
        };
        m.request(&files, &start("demo.ogv"), mixer).unwrap();
        for name in ["absent.mp4", "empty.webm"] {
            assert!(m.request(&files, &start(name), mixer).is_err());
        }
        m.request(&files, &start("intro.mp4"), mixer).unwrap();
        let (token, gain, playing, pending) = m.presentation(true, false).unwrap();
        assert!(playing && token != 0);
        assert_eq!((gain, pending), (800, Controls::default()));
        let source = clip(token).unwrap();
        assert_eq!(source.source.len(), 3);
        assert_eq!(*calls.borrow(), [start("demo.ogv"), stop.clone()]);
        let bad = |_: &Media| Err("failed preparation".to_owned());
        assert!(m.request(&files, &start("bad.wmv"), bad).is_err());
        assert!(m.request(&files, &start("intro.mp4"), bad).is_err());
        let mut layer = start("intro.mp4");
        if let Media::Play { id, .. } = &mut layer {
            *id = "video:1.2".into();
        }
        m.request(&files, &layer, mixer).unwrap();
        assert_eq!(m.presentation(true, false).unwrap().0, token);
        m.request(&files, &start("out.wmv"), mixer).unwrap();
        assert!(clip(token).is_none() && m.playback().is_none());
        assert_eq!(source.source.len(), 3);
        assert_eq!(
            *calls.borrow(),
            [start("demo.ogv"), stop.clone(), layer, start("out.wmv")]
        );
        m.request(&files, &start("intro.mp4"), mixer).unwrap();
        let handle = m.presentation(true, false).unwrap().0;
        m.request(&files, &stop, mixer).unwrap();
        assert!(clip(handle).is_none() && !m.presentation(true, false).unwrap().2);
    }

    #[test]
    fn controls_are_single_use_and_pause_survives_activity_resume() {
        let files = assets();
        let m = Movies::default();
        let id = || "video".to_owned();
        let send = |c| m.request(&files, &c, |_| panic!("wrong movie backend"));
        m.request(&files, &start("intro.mp4"), |_| Ok(())).unwrap();
        send(Media::Pause {
            id: id(),
            paused: true,
        })
        .unwrap();
        send(Media::Volume {
            id: id(),
            volume: 0.45,
            fade_ms: 30,
        })
        .unwrap();
        send(Media::Pan {
            id: id(),
            pan: -1.,
            fade_ms: 30,
        })
        .unwrap();
        send(Media::Seek { id: id(), ms: 950 }).unwrap();
        send(Media::Seek { id: id(), ms: 150 }).unwrap();
        assert!(send(Media::Volume {
            id: id(),
            volume: f32::NAN,
            fade_ms: 0
        })
        .is_err());
        assert!(send(Media::Seek {
            id: id(),
            ms: u64::MAX
        })
        .is_err());
        let (token, level, play, changes) = m.presentation(false, false).unwrap();
        assert_eq!(level, 450);
        assert!(!play && m.playback().unwrap().paused);
        assert_eq!(
            changes,
            Controls {
                channels: Some((450, 0, 30)),
                seek: Some(150)
            }
        );
        assert_eq!(
            m.presentation(true, false).unwrap(),
            (token, 450, false, Controls::default())
        );
        send(Media::Pause {
            id: id(),
            paused: false,
        })
        .unwrap();
        assert!(!m.presentation(false, false).unwrap().2);
        assert!(m.presentation(true, false).unwrap().2);
        send(Media::Seek { id: id(), ms: 150 }).unwrap();
        assert_eq!(m.presentation(true, false).unwrap().3.seek, Some(150));
        *clip(token).unwrap().status.lock().unwrap() = Playback::default();
        assert!(!m.playback().unwrap().playing && clip(token).is_none());
        m.request(&files, &start("intro.mp4"), |_| Ok(())).unwrap();
        assert_eq!(m.presentation(true, true).unwrap().0, 0);
    }
}
