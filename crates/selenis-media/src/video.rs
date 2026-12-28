// SPDX-License-Identifier: GPL-3.0-or-later
//! Video clocks and paired layer alpha. Decoder implementations own a
//! positional resource, never a URL or an independently opened game file.
use super::{audio::Stereo, mixer::Batch, *};
use selenis_content::{resource_key, ResourceStream};
use std::collections::VecDeque;

mod chroma;
#[cfg(selenis_ffmpeg)]
#[path = "ffmpeg.rs"]
mod ffmpeg;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum VideoRole {
    Fullscreen,
    Layer,
    Alpha,
}
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct VideoMetadata {
    pub width: u32,
    pub height: u32,
    pub duration_us: Option<u64>,
    pub has_audio: bool,
}
impl VideoMetadata {
    fn pixels(self) -> Result<usize> {
        if !(1..=4096).contains(&self.width) || !(1..=4096).contains(&self.height) {
            return Err("video dimensions outside 1..4096".into());
        }
        Ok(self.width as usize * self.height as usize)
    }
}
/// Time is signed microseconds relative to the container start. Samples are
/// signed 16-bit interleaved stereo frames at 48 kHz, colors straight RGBA8.
pub enum VideoUnit {
    Frame {
        pts_us: i64,
        duration_us: u64,
        rgba: Vec<u8>,
    },
    Luma {
        pts_us: i64,
        duration_us: u64,
        coverage: Vec<u8>,
    },
    Audio {
        pts_us: i64,
        stereo: Vec<i16>,
    },
    End,
}
/// Optional demux hint while the bounded picture queue is full. Simple
/// decoders keep delivering the original units in order.
pub enum AudioPull {
    Unit(VideoUnit),
    Drained,
    Full,
}
/// A decoded surface is valid only until this decoder is advanced. The paired
/// mask has its own decoder. Neither borrow crosses the worker mailbox.
pub enum VideoView<'a> {
    Owned(VideoUnit),
    Yuv420 {
        pts_us: i64,
        duration_us: u64,
        planes: &'a [u8],
    },
    Luma {
        pts_us: i64,
        duration_us: u64,
        coverage: &'a [u8],
    },
    Rgba {
        pts_us: i64,
        duration_us: u64,
        bytes: &'a [u8],
    },
}
#[cfg(selenis_ffmpeg)]
impl VideoView<'_> {
    fn into_owned(self, info: VideoMetadata) -> Result<VideoUnit> {
        Ok(match self {
            Self::Owned(unit) => unit,
            Self::Yuv420 {
                pts_us,
                duration_us,
                planes,
            } => VideoUnit::Frame {
                pts_us,
                duration_us,
                rgba: theora_rgba(planes, info.width as usize, info.height as usize)?,
            },
            Self::Luma {
                pts_us,
                duration_us,
                coverage,
            } => VideoUnit::Luma {
                pts_us,
                duration_us,
                coverage: coverage.to_vec(),
            },
            Self::Rgba {
                pts_us,
                duration_us,
                bytes,
            } => VideoUnit::Frame {
                pts_us,
                duration_us,
                rgba: bytes.to_vec(),
            },
        })
    }
}
pub trait VideoDecoder: Send {
    fn metadata(&self) -> VideoMetadata;
    fn next(&mut self) -> Result<VideoUnit>;
    fn next_view(&mut self) -> Result<VideoView<'_>> {
        self.next().map(VideoView::Owned)
    }
    // A split pull must never require allocating another decoded picture.
    fn next_audio(&mut self) -> Result<AudioPull> {
        Ok(AudioPull::Full)
    }
    fn supports_audio_pull(&self) -> bool {
        false
    }
}
pub trait VideoSource: Send + Sync {
    fn open(&self, stream: ResourceStream, role: VideoRole) -> Result<Box<dyn VideoDecoder>>;
}
pub fn ffmpeg_available() -> bool {
    cfg!(selenis_ffmpeg)
}

#[cfg(not(selenis_ffmpeg))]
struct Unconfigured;
#[cfg(not(selenis_ffmpeg))]
impl VideoSource for Unconfigured {
    fn open(&self, _: ResourceStream, _: VideoRole) -> Result<Box<dyn VideoDecoder>> {
        Err("video requires an injected VideoSource or a build with SELENIS_FFMPEG_PREFIX".into())
    }
}
pub(super) fn default_source() -> Arc<dyn VideoSource> {
    #[cfg(selenis_ffmpeg)]
    {
        Arc::new(ffmpeg::Ffmpeg)
    }
    #[cfg(not(selenis_ffmpeg))]
    {
        Arc::new(Unconfigured)
    }
}

/// Layer Theora uses luma directly. Each 2x2 cell shares one Cb/Cr sample.
/// The alpha decoder returns the original Y plane without range conversion.
#[cfg(any(selenis_ffmpeg, test))]
pub(super) fn theora_rgba(yuv: &[u8], width: usize, height: usize) -> Result<Vec<u8>> {
    if width == 0 || height == 0 || width > 4096 || height > 4096 {
        return Err("invalid Theora dimensions".into());
    }
    let mut rgba = vec![0; width * height * 4];
    chroma::paint(yuv, None, width, height, &mut rgba)?;
    Ok(rgba)
}

#[test]
fn theora_odd_width_preserves_luma_and_checks_plane_lengths() {
    // Two 4:2:0 chroma cells for three columns. The last cell is red.
    let yuv = [0, 255, 128, 128, 128, 128, 255];
    let rgba = theora_rgba(&yuv, 3, 1).unwrap();
    assert_eq!(&rgba[..8], &[0, 0, 0, 255, 255, 255, 255, 255]);
    assert_eq!(&rgba[8..], &[255, 37, 128, 255]);
    assert!(theora_rgba(&yuv[..6], 3, 1).is_err());
    assert!(theora_rgba(&yuv, 0, 1).is_err());
}

struct Alpha {
    reader: Box<dyn VideoDecoder>,
    last: Option<Vec<u8>>,
    done: bool,
}
impl Alpha {
    fn plane(&mut self, pixels: usize, pts: i64, duration: u64, looping: bool) -> Result<&[u8]> {
        if !self.done {
            let validate = |time, span, len| -> Result<()> {
                if time != pts || span != duration || len != pixels {
                    return Err("Theora picture and alpha timing or dimensions differ".into());
                }
                Ok(())
            };
            match self.reader.next_view()? {
                VideoView::Luma {
                    pts_us,
                    duration_us,
                    coverage,
                } => {
                    validate(pts_us, duration_us, coverage.len())?;
                    // A non-looping mask may end before its colour stream.
                    // In that case the last valid coverage remains visible.
                    if looping {
                        return Ok(coverage);
                    }
                    let last = self.last.get_or_insert_with(Vec::new);
                    last.clear();
                    last.extend_from_slice(coverage);
                }
                VideoView::Owned(VideoUnit::Luma {
                    pts_us,
                    duration_us,
                    coverage,
                }) => {
                    validate(pts_us, duration_us, coverage.len())?;
                    self.last = Some(coverage);
                }
                VideoView::Owned(VideoUnit::End) if !looping => self.done = true,
                _ => return Err("missing Theora alpha frame".into()),
            }
        }
        self.last
            .as_deref()
            .ok_or_else(|| "Theora alpha stream is empty".into())
    }
}

fn rgba_storage(retired: Option<Arc<Bitmap>>, len: usize) -> Arc<[u8]> {
    // Never overwrite a snapshot, including a shallow clone of Bitmap or its pixels.
    if let Some(mut old) = retired.and_then(Arc::into_inner) {
        if old.rgba.len() == len && Arc::get_mut(&mut old.rgba).is_some() {
            return old.rgba;
        }
    }
    std::iter::repeat_n(0, len).collect()
}

fn picture(info: VideoMetadata, pts_us: i64, duration_us: u64, rgba: Arc<[u8]>) -> Decoded {
    Decoded::Picture {
        pts_us,
        duration_us,
        bitmap: Arc::new(Bitmap {
            width: info.width,
            height: info.height,
            rgba,
        }),
    }
}
struct VideoStreams {
    source: Arc<dyn VideoSource>,
    primary: ResourceStream,
    mask: Option<ResourceStream>,
    role: VideoRole,
}
impl VideoStreams {
    fn load(&self) -> Result<(Box<dyn VideoDecoder>, Option<Alpha>)> {
        let main = self.source.open(self.primary.clone(), self.role)?;
        let info = main.metadata();
        info.pixels()?;
        let alpha = if let Some(stream) = &self.mask {
            let reader = self.source.open(stream.clone(), VideoRole::Alpha)?;
            let meta = reader.metadata();
            if meta.has_audio || meta.width != info.width || meta.height != info.height {
                return Err("alpha video must be silent and match the layer".into());
            }
            Some(Alpha {
                reader,
                last: None,
                done: false,
            })
        } else {
            None
        };
        Ok((main, alpha))
    }
}
fn us_to_frames(us: u64) -> u64 {
    ((us as u128 * u128::from(SAMPLE_RATE) + 500_000) / 1_000_000) as u64
}
fn sample_position(pts_us: i64, base: u64) -> Result<i64> {
    let n = us_to_frames(pts_us.unsigned_abs()) as i64;
    let base = i64::try_from(base).map_err(|_| "video clock overflow")?;
    base.checked_add(if pts_us < 0 { -n } else { n })
        .ok_or_else(|| "video timestamp overflow".to_owned())
}

enum Decoded {
    Picture {
        pts_us: i64,
        duration_us: u64,
        bitmap: Arc<Bitmap>,
    },
    Sound {
        pts_us: i64,
        samples: Vec<i16>,
    },
    AudioDrained,
    InterleaveLimit,
    End,
}
struct DecodeRequest {
    audio: bool,
    retired: Option<Arc<Bitmap>>,
}
/// One explicit credit per decoded unit. The owner never requests a picture
/// when its reservation is occupied, including on a short initial PCM block.
/// No graphics, script or mixer handles are passed to this thread.
struct Worker {
    rx: Option<std::sync::mpsc::Receiver<Result<Decoded>>>,
    join: Option<std::thread::JoinHandle<()>>,
    commands: Option<std::sync::mpsc::SyncSender<DecodeRequest>>,
    outstanding: Option<bool>,
    frame_bytes: usize,
    mask_bytes: usize,
    audio_pull: bool,
}
impl Worker {
    fn start(
        streams: VideoStreams,
        mut main: Box<dyn VideoDecoder>,
        mut alpha: Option<Alpha>,
        looping: bool,
    ) -> Result<Self> {
        let info = main.metadata();
        let pixels = info.pixels()?;
        let mask_bytes = pixels * usize::from(alpha.is_some());
        let audio_pull = main.supports_audio_pull();
        let (tx, rx) = std::sync::mpsc::sync_channel(1);
        let (commands, requests) = std::sync::mpsc::sync_channel(1);
        let join = std::thread::Builder::new()
            .name("SelenisVideo".into())
            .spawn(move || {
                let mut restart = false;
                while let Ok(DecodeRequest {
                    audio: prefer_audio,
                    retired,
                }) = requests.recv()
                {
                    let result = (|| -> Result<Decoded> {
                        if restart {
                            let (decoder, mask) = streams.load()?;
                            if decoder.metadata() != info
                                || decoder.supports_audio_pull() != audio_pull
                            {
                                return Err("video metadata changed during loop".into());
                            }
                            main = decoder;
                            alpha = mask;
                            restart = false;
                        }
                        let unit = if prefer_audio {
                            match main.next_audio()? {
                                AudioPull::Unit(unit) => VideoView::Owned(unit),
                                AudioPull::Drained => {
                                    return Ok(Decoded::AudioDrained);
                                }
                                AudioPull::Full => return Ok(Decoded::InterleaveLimit),
                            }
                        } else {
                            main.next_view()?
                        };
                        match unit {
                            VideoView::Yuv420 {
                                pts_us,
                                duration_us,
                                planes,
                            } => {
                                let mask = alpha
                                    .as_mut()
                                    .map(|a| a.plane(pixels, pts_us, duration_us, looping))
                                    .transpose()?;
                                let mut rgba = rgba_storage(retired, pixels * 4);
                                chroma::paint(
                                    planes,
                                    mask,
                                    info.width as usize,
                                    info.height as usize,
                                    Arc::get_mut(&mut rgba).ok_or("non-exclusive decoded frame")?,
                                )?;
                                Ok(picture(info, pts_us, duration_us, rgba))
                            }
                            VideoView::Rgba {
                                pts_us,
                                duration_us,
                                bytes,
                            } => {
                                if bytes.len() != pixels * 4 {
                                    return Err("decoder frame size mismatch".into());
                                }
                                let mut rgba = rgba_storage(retired, bytes.len());
                                let dst =
                                    Arc::get_mut(&mut rgba).ok_or("non-exclusive decoded frame")?;
                                dst.copy_from_slice(bytes);
                                if let Some(a) = alpha.as_mut() {
                                    let mask = a.plane(pixels, pts_us, duration_us, looping)?;
                                    for (pixel, &a) in
                                        dst.as_chunks_mut::<4>().0.iter_mut().zip(mask)
                                    {
                                        pixel[3] = a;
                                    }
                                }
                                Ok(picture(info, pts_us, duration_us, rgba))
                            }
                            VideoView::Owned(VideoUnit::Frame {
                                pts_us,
                                duration_us,
                                mut rgba,
                            }) => {
                                if rgba.len() != pixels * 4 {
                                    return Err("decoder frame size mismatch".into());
                                }
                                if let Some(a) = alpha.as_mut() {
                                    let mask = a.plane(pixels, pts_us, duration_us, looping)?;
                                    for (pixel, &a) in
                                        rgba.as_chunks_mut::<4>().0.iter_mut().zip(mask)
                                    {
                                        pixel[3] = a;
                                    }
                                }
                                Ok(picture(info, pts_us, duration_us, rgba.into()))
                            }
                            VideoView::Owned(VideoUnit::Audio { pts_us, stereo }) => {
                                Ok(Decoded::Sound {
                                    pts_us,
                                    samples: stereo,
                                })
                            }
                            VideoView::Luma { .. } | VideoView::Owned(VideoUnit::Luma { .. }) => {
                                Err("unexpected primary luma plane".into())
                            }
                            VideoView::Owned(VideoUnit::End) => {
                                if let Some(a) = &mut alpha {
                                    if !a.done
                                        && !matches!(
                                            a.reader.next_view()?,
                                            VideoView::Owned(VideoUnit::End)
                                        )
                                    {
                                        return Err("alpha stream outlasts primary video".into());
                                    }
                                }
                                // Deliver the completed cycle before opening a new reader.
                                restart = looping;
                                Ok(Decoded::End)
                            }
                        }
                    })();
                    let terminal =
                        result.is_err() || (!looping && matches!(result, Ok(Decoded::End)));
                    if tx.send(result).is_err() || terminal {
                        break;
                    }
                }
            })
            .map_err(|e| format!("video worker: {e}"))?;
        Ok(Self {
            rx: Some(rx),
            join: Some(join),
            commands: Some(commands),
            outstanding: None,
            frame_bytes: pixels * 4,
            mask_bytes,
            audio_pull,
        })
    }
    fn schedule(&mut self, audio: bool, old: &mut Option<Arc<Bitmap>>) -> Result<()> {
        if self.outstanding.is_none() {
            let tx = self.commands.as_ref().ok_or("closed video worker")?;
            // One request in flight. Never wait for decoding under the mixer lock.
            let request = DecodeRequest {
                audio,
                retired: old.take(),
            };
            if let Err(e) = tx.try_send(request) {
                use std::sync::mpsc::TrySendError::*;
                let (Full(request) | Disconnected(request)) = e;
                *old = request.retired;
                return Err("video decoder stopped unexpectedly".into());
            }
            self.outstanding = Some(audio);
        }
        Ok(())
    }
    fn take(&mut self, audio: bool, wait: bool) -> Result<Option<Decoded>> {
        use std::sync::mpsc::TryRecvError;
        self.schedule(audio, &mut None)?;
        let rx = self.rx.as_ref().ok_or("closed video worker")?;
        let value = if wait {
            rx.recv()
                .map_err(|_| "video decoder stopped unexpectedly")?
        } else {
            match rx.try_recv() {
                Ok(v) => v,
                Err(TryRecvError::Empty) => return Ok(None),
                Err(TryRecvError::Disconnected) => {
                    return Err("video decoder stopped unexpectedly".into())
                }
            }
        };
        self.outstanding = None;
        value.map(Some)
    }
}
impl Drop for Worker {
    fn drop(&mut self) {
        drop(self.commands.take());
        drop(self.rx.take());
        if let Some(worker) = self.join.take() {
            let _ = worker.join();
        }
    }
}
fn picture_slots(available: usize, frame_bytes: usize, mask_bytes: usize) -> Result<usize> {
    // Exclude the current frame and the alpha reader's retained luma plane.
    let slots = available.saturating_sub(mask_bytes) / frame_bytes;
    if slots < 2 {
        return Err("insufficient aggregate video picture budget".into());
    }
    Ok(slots - 1)
}

pub(super) struct Movie {
    worker: Worker,
    primed: bool,
    refill_reserved: bool,
    first_only: bool,
    info: VideoMetadata,
    looping: bool,
    base: u64,
    length: u64,
    last_pts: Option<i64>,
    last_end: u64,
    final_end: Option<u64>,
    images: VecDeque<(u64, Arc<Bitmap>)>,
    audio: VecDeque<(u64, Vec<i16>)>,
    audio_end: u64,
    max_images: usize,
    max_interleaved: usize,
    drained_audio: bool,
    loop_failure: Option<String>,
}
impl Movie {
    pub fn open(
        resources: &Resources,
        source: &Arc<dyn VideoSource>,
        path: &str,
        layer: bool,
        looping: bool,
    ) -> Result<Self> {
        let mut key = resource_key(path).map_err(|e| e.to_string())?;
        let get = |key: &str| resources.open_movie(key).map_err(|e| e.to_string());
        let mut stream = get(&key)?;
        if stream.is_none() && !key.rsplit('/').next().unwrap_or_default().contains('.') {
            key.push_str(".ogv");
            stream = get(&key)?;
        }
        let primary = stream.ok_or_else(|| format!("video resource missing: {key}"))?;
        let mask = match key.strip_suffix(".ogv") {
            Some(stem) if layer => resources
                .open(&format!("{stem}_m.ogv"))
                .map_err(|e| e.to_string())?,
            _ => None,
        };
        let role = if layer {
            VideoRole::Layer
        } else {
            VideoRole::Fullscreen
        };
        let streams = VideoStreams {
            source: source.clone(),
            primary,
            mask,
            role,
        };
        let (main, alpha) = streams.load()?;
        let info = main.metadata();
        let max_images = if info.has_audio {
            ((64 << 20) / (info.pixels()? * 4)).clamp(1, 8)
        } else {
            1
        };
        let first_only = !info.has_audio && !looping;
        let worker = Worker::start(streams, main, alpha, looping)?;
        Ok(Self {
            worker,
            primed: false,
            refill_reserved: false,
            first_only,
            info,
            looping,
            base: 0,
            length: info.duration_us.map_or(0, us_to_frames),
            last_pts: None,
            last_end: 0,
            final_end: None,
            images: VecDeque::new(),
            audio: VecDeque::new(),
            audio_end: 0,
            max_images,
            max_interleaved: ((64 << 20) / (info.pixels()? * 4)).clamp(1, 256),
            drained_audio: false,
            loop_failure: None,
        })
    }
    pub fn metadata(&self) -> VideoMetadata {
        self.info
    }
    pub fn duration(&self) -> u64 {
        self.length
    }
    pub fn buffered(&self) -> (usize, usize) {
        let in_flight = usize::from(self.refill_reserved || self.worker.outstanding == Some(false));
        // The first slot is the visible image, even before its initial PTS.
        // Keep at least one future slot available to make forward progress.
        let frames = self.worker.frame_bytes * (1 + (self.images.len() + in_flight).max(1))
            + self.worker.mask_bytes;
        let sound = self
            .audio
            .iter()
            .map(|(_, samples)| samples.len() * 2)
            .sum();
        (frames, sound)
    }

    fn packet(
        &mut self,
        frame: u64,
        audio_start: u64,
        image: &mut Option<Arc<Bitmap>>,
        unit: Decoded,
    ) -> Result<()> {
        match unit {
            Decoded::Picture {
                pts_us,
                duration_us,
                bitmap: picture,
            } => {
                if self.last_pts.is_some_and(|prev| prev > pts_us) {
                    return Err("invalid video presentation order".into());
                }
                self.last_pts = Some(pts_us);
                let at = sample_position(pts_us, self.base)?.max(0) as u64;
                self.last_end = self
                    .last_end
                    .max(at.saturating_add(us_to_frames(duration_us).max(1)));
                if at <= frame {
                    *image = Some(picture);
                } else {
                    self.images.push_back((at, picture));
                }
            }
            Decoded::Sound {
                pts_us,
                samples: stereo,
            } => {
                if !self.info.has_audio
                    || stereo.is_empty()
                    || stereo.len() % 2 != 0
                    || stereo.len() > 131_072
                {
                    return Err("invalid video PCM block".into());
                }
                let signed = sample_position(pts_us, self.base)?;
                let count = (stereo.len() / 2) as u64;
                if signed < 0 && signed.unsigned_abs() >= count {
                    return Ok(());
                }
                let mut at = signed.max(0) as u64;
                let mut skip = if signed < 0 { signed.unsigned_abs() } else { 0 };
                if at < self.audio_end {
                    skip += self.audio_end - at;
                    at = self.audio_end;
                }
                if skip >= count {
                    return Ok(());
                }
                self.audio_end = at.saturating_add(count - skip);
                if self.audio_end > audio_start {
                    if self.audio.len() >= 256
                        || self.audio_end.saturating_sub(audio_start) > 6 * u64::from(SAMPLE_RATE)
                    {
                        return Err("video PCM read-ahead limit exceeded".into());
                    }
                    if skip == 0 {
                        self.audio.push_back((at, stereo));
                    } else {
                        self.audio
                            .push_back((at, stereo[skip as usize * 2..].to_vec()));
                    }
                }
            }
            Decoded::AudioDrained => self.drained_audio = true,
            Decoded::InterleaveLimit => {
                return Err("video/audio interleave exceeds input budget".into())
            }
            Decoded::End => {
                if self.last_pts.is_none() {
                    return Err("video contains no pictures".into());
                }
                let end = self.last_end.max(self.audio_end);
                if end <= self.base {
                    return Err("empty video timeline".into());
                }
                self.length = end - self.base;
                if self.looping {
                    self.last_pts = None;
                    self.base = end;
                    self.drained_audio = false;
                    self.audio_end = end;
                } else {
                    self.final_end = Some(end);
                }
            }
        }
        Ok(())
    }

    // One future picture was budgeted in pump. Transfer the retired display
    // buffer only once the replacement passed the aggregate mixer budget.
    pub(super) fn refill(&mut self, retired: &mut Option<Arc<Bitmap>>) -> Result<()> {
        if std::mem::take(&mut self.refill_reserved) {
            self.worker.schedule(false, retired)?;
        }
        Ok(())
    }
    pub fn pump(&mut self, frame: u64, queued: usize, available: usize) -> Result<Batch> {
        self.refill(&mut None)?;
        let hard = picture_slots(available, self.worker.frame_bytes, self.worker.mask_bytes)?
            .min(self.max_interleaved);
        let soft = self.max_images.min(hard);
        let mut image = None;
        while self.images.front().is_some_and(|(pts, _)| *pts <= frame) {
            image = self.images.pop_front().map(|(_, img)| img);
        }
        let audio_start = frame.saturating_add(queued as u64);
        let target = frame.saturating_add(8_192);
        let mut packets = 0;
        if self.loop_failure.is_some() && frame >= self.base {
            return Err(self.loop_failure.take().unwrap_or_default());
        }
        while self.final_end.is_none() && self.loop_failure.is_none() {
            let known_audio = if self.drained_audio {
                self.audio_end.max(self.last_end)
            } else {
                self.audio_end
            };
            let needs_audio = self.info.has_audio && known_audio < target;
            let shortage = needs_audio
                && !self.drained_audio
                && known_audio.max(audio_start) < frame.saturating_add(4096);
            if !self.images.is_empty() && (!needs_audio || (self.images.len() >= soft && !shortage))
            {
                break;
            }
            packets += 1;
            if packets > 65_536 {
                return Err("video decode work budget exceeded".into());
            }
            let audio_only =
                self.images.len() >= hard || (self.worker.audio_pull && self.images.len() >= soft);
            let wait = !self.primed || self.images.is_empty() || shortage || queued < 4096;
            let unit = match self.worker.take(audio_only, wait) {
                Ok(Some(unit)) => unit,
                Ok(None) => break,
                Err(e) if self.looping && self.base > frame && self.last_pts.is_none() => {
                    self.loop_failure = Some(e);
                    break;
                }
                Err(e) => return Err(e),
            };
            if self.images.len() >= hard && matches!(unit, Decoded::Picture { .. }) {
                return Err("decoder exceeded picture reservation".into());
            }
            self.packet(frame, audio_start, &mut image, unit)?;
            // Only the initial zero-time admission may stop at the first
            // picture. A seek must expose the picture at its requested time.
            if !self.primed && self.first_only && frame == 0 && image.is_some() {
                break;
            }
        }
        // Decode a single unit ahead when there is room. For a full picture
        // queue do not speculate past a still-unknown audio timestamp.
        if self.final_end.is_none() && self.loop_failure.is_none() && self.images.len() < hard {
            if self.primed
                && image.is_some()
                && !self.info.has_audio
                && self.worker.outstanding.is_none()
            {
                self.refill_reserved = true;
            } else {
                self.worker.schedule(false, &mut None)?;
            }
        }
        self.primed = true;
        let mut samples = Vec::<Stereo>::new();
        if self.info.has_audio {
            // Preserve a true gap as silence. Overlapping preroll samples were
            // trimmed on intake, in the same clock domain as the mixer cursor.
            let ready = self.final_end.unwrap_or_else(|| {
                if self.drained_audio {
                    self.audio_end.max(self.last_end)
                } else {
                    self.audio_end
                }
            });
            let until = ready.min(target);
            if until > audio_start {
                samples.resize((until - audio_start) as usize, [0; 2]);
                while let Some((start, pcm)) = self.audio.front() {
                    if *start >= until {
                        break;
                    }
                    let end = *start + (pcm.len() / 2) as u64;
                    let lo = (*start).max(audio_start);
                    let hi = end.min(until);
                    if lo < hi {
                        let dst = (lo - audio_start) as usize;
                        let src = (lo - *start) as usize;
                        let n = (hi - lo) as usize;
                        let stereo = pcm.as_chunks::<2>().0;
                        samples[dst..dst + n].copy_from_slice(&stereo[src..src + n]);
                    }
                    if end > until {
                        break;
                    }
                    self.audio.pop_front();
                }
            }
        }
        Ok(Batch {
            image,
            samples,
            duration: (self.length != 0).then_some(self.length),
            ends_at: self.final_end.filter(|_| self.images.is_empty()),
        })
    }
}

#[cfg(test)]
mod interleave {
    use super::*;
    #[test]
    fn four_k_reservation_counts_current_future_and_mask() {
        let pixels = 3840 * 2160;
        assert_eq!(picture_slots(96 << 20, pixels * 4, 0).unwrap(), 2);
        assert_eq!(picture_slots(96 << 20, pixels * 4, pixels).unwrap(), 1);
        assert!(picture_slots(60 << 20, pixels * 4, 0).is_err());
        assert_eq!(picture_slots(72 << 20, pixels * 4, pixels).unwrap(), 1);
    }

    #[test]
    fn reserved_picture_queue_tops_up_audio_only_and_keeps_the_next_frame() {
        struct Source;
        struct Demux {
            next: u8,
            audio: i64,
        }
        impl VideoSource for Source {
            fn open(&self, _: ResourceStream, _: VideoRole) -> Result<Box<dyn VideoDecoder>> {
                Ok(Box::new(Demux { next: 0, audio: 0 }))
            }
        }
        impl VideoDecoder for Demux {
            fn metadata(&self) -> VideoMetadata {
                VideoMetadata {
                    width: 1,
                    height: 1,
                    duration_us: Some(100_000),
                    has_audio: true,
                }
            }
            fn next(&mut self) -> Result<VideoUnit> {
                if self.next == 10 {
                    return Ok(VideoUnit::End);
                }
                let i = self.next;
                self.next += 1;
                Ok(VideoUnit::Frame {
                    pts_us: i as i64 * 10_000,
                    duration_us: 10_000,
                    rgba: vec![i, 0, 0, 255],
                })
            }
            fn supports_audio_pull(&self) -> bool {
                true
            }
            fn next_audio(&mut self) -> Result<AudioPull> {
                if self.audio == 10 {
                    return Ok(AudioPull::Drained);
                }
                let pts_us = self.audio * 10_000;
                self.audio += 1;
                Ok(AudioPull::Unit(VideoUnit::Audio {
                    pts_us,
                    stereo: vec![4444; 960],
                }))
            }
        }
        let input = Resources::from_memory([("m.ogv", vec![1])]).unwrap();
        let source: Arc<dyn VideoSource> = Arc::new(Source);
        let mut m = Movie::open(&input, &source, "m.ogv", false, false).unwrap();
        let start = m.pump(0, 0, 8).unwrap();
        assert_eq!(start.image.unwrap().rgba[0], 0);
        assert!(start.samples.len() >= 4096 && start.samples.iter().all(|s| s == &[4444, 4444]));
        assert_eq!(m.buffered().0, 8);
        let mut remaining = start.samples.len();
        for i in 1u8..10 {
            remaining -= 480;
            let batch = m.pump(u64::from(i) * 480, remaining, 8).unwrap();
            assert_eq!(batch.image.unwrap().rgba[0], i);
            remaining += batch.samples.len();
            assert!(m.buffered().0 <= 8);
        }
        assert_eq!(remaining, 480);
    }
}

#[test]
fn reuse_only_detached_retired_storage() {
    let frame = || {
        Arc::new(Bitmap {
            width: 1,
            height: 1,
            rgba: Arc::from([7, 6, 5, 4]),
        })
    };
    let f = frame();
    let retired = Arc::downgrade(&f);
    let address = f.rgba.as_ptr();
    let reuse = rgba_storage(Some(f), 4);
    assert_eq!(reuse.as_ptr(), address);
    assert!(retired.upgrade().is_none());
    let snapshot = frame();
    assert_ne!(
        rgba_storage(Some(snapshot.clone()), 4).as_ptr(),
        snapshot.rgba.as_ptr()
    );
    let bytes = snapshot.rgba.clone();
    assert_ne!(rgba_storage(Some(snapshot), 4).as_ptr(), bytes.as_ptr());
    assert_eq!(rgba_storage(Some(frame()), 8).len(), 8);
}
