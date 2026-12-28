// SPDX-License-Identifier: GPL-3.0-or-later
//! Mounted-media playback, independent of the device or presentation API.
use selenis_content::Resources;
use selenis_runtime::{Bitmap, Media, Playback};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

mod audio;
mod mixer;
mod video;

use mixer::{Control, Mixer};
pub use video::{
    ffmpeg_available, AudioPull, VideoDecoder, VideoMetadata, VideoRole, VideoSource, VideoUnit,
    VideoView,
};

pub const SAMPLE_RATE: u32 = 48_000;
pub type Result<T> = std::result::Result<T, String>;

/// Only Busy can be retried. Partial blocks already advanced the available tracks.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum MixStatus {
    Ready,
    Starved,
    Busy,
    Poisoned,
}

/// A late media read failure retires one producer. Outgoing fade tails no
/// longer own a script-visible channel and must not cancel the new voice.
#[derive(Debug)]
pub struct StreamFailure {
    pub channel: Option<String>,
    pub error: String,
}

pub struct MediaHost {
    resources: Arc<Resources>,
    decoder: Arc<dyn VideoSource>,
    control: Mutex<Control>,
    mixer: Mutex<Mixer>,
}

impl MediaHost {
    pub fn new(resources: Arc<Resources>) -> Self {
        Self::with_video_source(resources, video::default_source())
    }
    pub fn with_video_source(resources: Arc<Resources>, decoder: Arc<dyn VideoSource>) -> Self {
        Self {
            resources,
            decoder,
            control: Mutex::new(Control::default()),
            mixer: Mutex::new(Mixer::default()),
        }
    }
    pub fn media(&self, command: &Media) -> Result<()> {
        let mut owner = self.control.lock().map_err(|_| "media control poisoned")?;
        self.apply(&mut owner, command)
    }
    pub fn playback(&self, id: &str) -> Playback {
        self.mixer
            .lock()
            .map(|m| m.playback(id))
            .unwrap_or_default()
    }
    pub fn statuses(
        &self,
        ids: &mut dyn Iterator<Item = &str>,
        out: &mut Vec<Playback>,
        fullscreen: Option<Playback>,
    ) {
        let mixer = self.mixer.lock().ok();
        out.extend(ids.map(|id| {
            if id == "video" {
                if let Some(state) = fullscreen {
                    return state;
                }
            }
            mixer
                .as_ref()
                .map_or_else(Playback::default, |m| m.playback(id))
        }));
    }
    pub fn tick(&self, delta_ms: u32) -> Result<()> {
        // Standalone consumers still receive a decode error.
        match self.tick_report(delta_ms)?.into_iter().next() {
            Some(failure) => Err(failure.error),
            None => Ok(()),
        }
    }
    pub fn tick_report(&self, delta_ms: u32) -> Result<Vec<StreamFailure>> {
        let mut owner = self.control.lock().map_err(|_| "media control poisoned")?;
        self.advance(&mut owner, delta_ms)
    }
    /// Device callback. Never wait for a file read, decoder or control action.
    pub fn mix(&self, stereo: &mut [i16]) {
        self.try_mix(stereo);
    }
    /// Always initializes the full buffer. A busy mixer consumes no samples.
    pub fn try_mix(&self, stereo: &mut [i16]) -> MixStatus {
        self.mix_block(stereo, false).0
    }
    /// For a dedicated blocking writer, never a real-time callback. The
    /// optional duration measures waiting for the mix state alone. The
    /// control lock, decoder and device write are outside this section.
    pub fn mix_for_writer(&self, stereo: &mut [i16]) -> (MixStatus, Option<Duration>) {
        self.mix_block(stereo, true)
    }
    fn mix_block(&self, stereo: &mut [i16], wait: bool) -> (MixStatus, Option<Duration>) {
        use std::sync::TryLockError;
        stereo.fill(0);
        let mut waited = None;
        let mut mixer = match self.mixer.try_lock() {
            Ok(mixer) => mixer,
            Err(TryLockError::WouldBlock) if wait => {
                let start = Instant::now();
                let Ok(mixer) = self.mixer.lock() else {
                    return (MixStatus::Poisoned, None);
                };
                waited = Some(start.elapsed());
                mixer
            }
            Err(TryLockError::WouldBlock) => return (MixStatus::Busy, None),
            Err(TryLockError::Poisoned(_)) => return (MixStatus::Poisoned, None),
        };
        let starved = mixer.mix(stereo);
        if mixer.output_muted {
            stereo.fill(0);
        } else if starved {
            return (MixStatus::Starved, waited);
        }
        (MixStatus::Ready, waited)
    }
    pub fn set_output_muted(&self, muted: bool) -> Result<()> {
        self.mixer
            .lock()
            .map_err(|_| "media mixer poisoned")?
            .output_muted = muted;
        Ok(())
    }
    pub fn video_still(&self, id: &str) -> Option<Arc<Bitmap>> {
        self.mixer.lock().ok()?.still(id)
    }
    pub fn video(&self, id: &str) -> Option<Arc<Bitmap>> {
        self.mixer.lock().ok()?.video(id)
    }
    pub fn pause_all(&self, paused: bool) {
        if let Ok(mut mixer) = self.mixer.lock() {
            mixer.paused = paused;
        }
    }
    /// With a running output stream the hardware callback owns the playhead.
    /// Without it, tick advances the same timeline for silent/headless playback.
    pub fn set_output_active(&self, active: bool) {
        if let Ok(mut mixer) = self.mixer.lock() {
            mixer.output_active = active;
        }
    }
    pub fn shutdown(&self) {
        let Ok(mut owner) = self.control.lock() else {
            return;
        };
        let retired = self
            .mixer
            .lock()
            .ok()
            .map(|mut mixer| std::mem::take(&mut *mixer));
        drop(retired);
        *owner = Control::default();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn occupied_mixer_is_distinct_from_regular_silence() {
        let resources = Resources::from_memory([("empty", Vec::<u8>::new())]).unwrap();
        let host = MediaHost::new(Arc::new(resources));
        let mut block = [7i16; 960];
        let control = host.mixer.lock().unwrap();
        assert_eq!(host.try_mix(&mut block), MixStatus::Busy);
        assert_eq!(block, [0; 960]);
        drop(control);
        assert_eq!(host.try_mix(&mut block), MixStatus::Ready);
        assert_eq!(block, [0; 960]);
    }

    #[test]
    fn blocking_writer_does_not_advance_or_submit_a_busy_buffer() {
        use selenis_runtime::MediaKind;
        let mut bytes = b"RIFF".to_vec();
        let data_len = 1920u32;
        bytes.extend((36 + data_len).to_le_bytes());
        bytes.extend(b"WAVEfmt \x10\0\0\0\x01\0\x01\0");
        bytes.extend(48_000u32.to_le_bytes());
        bytes.extend(96_000u32.to_le_bytes());
        bytes.extend(b"\x02\0\x10\0data");
        bytes.extend(data_len.to_le_bytes());
        for sample in 0..960 {
            bytes.extend(if sample < 480 { 10_000i16 } else { -10_000i16 }.to_le_bytes());
        }
        let host = Arc::new(MediaHost::new(Arc::new(
            Resources::from_memory([("two.wav", bytes)]).unwrap(),
        )));
        host.set_output_active(true);
        host.media(&Media::Play {
            id: "two".into(),
            file: "two.wav".into(),
            kind: MediaKind::Sound,
            looping: false,
            volume: 1.,
            pan: 0.,
            fade_ms: 0,
            crossfade: false,
            start_ms: 0,
        })
        .unwrap();
        let guard = host.mixer.lock().unwrap();
        let worker = host.clone();
        let (tx, rx) = std::sync::mpsc::sync_channel(0);
        let job = std::thread::spawn(move || {
            let mut block = [0i16; 960];
            tx.send(worker.try_mix(&mut block)).unwrap();
            let (status, _) = worker.mix_for_writer(&mut block);
            (block, status)
        });
        assert_eq!(rx.recv().unwrap(), MixStatus::Busy);
        drop(guard);
        let (first, status) = job.join().unwrap();
        assert_eq!(status, MixStatus::Ready);
        assert!(first.iter().all(|&v| v > 0));
        assert_eq!(host.playback("two").position_ms, 10);
        let mut second = [0i16; 960];
        assert_eq!(host.mix_for_writer(&mut second).0, MixStatus::Ready);
        assert!(second.iter().all(|&v| v < 0));
        assert!(!host.playback("two").playing);
    }
}
