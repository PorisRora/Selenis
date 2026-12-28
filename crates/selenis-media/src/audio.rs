// SPDX-License-Identifier: GPL-3.0-or-later
//! Mounted mono/stereo PCM and Vorbis. All codec state stays with the serial
//! producer. The device thread sees only ready interleaved 48 kHz frames.
use super::{Result, SAMPLE_RATE};
use hound::{SampleFormat, WavReader};
use lewton::inside_ogg::OggStreamReader;
use selenis_content::{resource_key, ResourceStream, Resources};
use std::{collections::VecDeque, io::BufReader, sync::Arc};

pub(crate) type Stereo = [i16; 2];
const RATE: u64 = SAMPLE_RATE as u64;
const MAX_FRAMES: u64 = 16 << 20;
const MAX_ENCODED: u64 = 64 << 20;
const CACHE_FRAMES: u64 = RATE * 2;
type Input = BufReader<ResourceStream>;

fn error(e: impl std::fmt::Display) -> String {
    e.to_string()
}
fn frame_count(rate: u32, frames: u64, channels: u16) -> Result<u64> {
    if !(1..=192_000).contains(&rate)
        || !(1..=2).contains(&channels)
        || !(1..=MAX_FRAMES).contains(&frames)
    {
        return Err("unsupported sound format or duration".into());
    }
    let count = (frames * RATE).div_ceil(u64::from(rate));
    if count > MAX_FRAMES {
        return Err("resampled sound exceeds frame limit".into());
    }
    Ok(count)
}
fn vorbis_length(stream: &ResourceStream, serial: u32) -> Result<u64> {
    // A complete Ogg page is at most 27 + 255 + 255*255 bytes.
    let len = stream.len().min(65_536) as usize;
    let mut tail = vec![0; len];
    let got = stream
        .read_at(stream.len() - len as u64, &mut tail)
        .map_err(error)?;
    if got != len {
        return Err("short Ogg tail".into());
    }
    for pos in (0..=len.saturating_sub(27)).rev() {
        let p = &tail[pos..];
        if p.len() < 27
            || !p.starts_with(b"OggS\0")
            || p[5] & 4 == 0
            || p[14..18] != serial.to_le_bytes()
        {
            continue;
        }
        let end = 27 + usize::from(p[26]);
        if p.len() < end
            || end + p[27..end].iter().map(|&n| usize::from(n)).sum::<usize>() != p.len()
        {
            continue;
        }
        return Ok(u64::from_le_bytes(p[6..14].try_into().map_err(error)?));
    }
    Err("missing final Vorbis page or unsupported chained Ogg".into())
}

enum Codec {
    Vorbis(Box<OggStreamReader<Input>>),
    Wave(WavReader<Input>),
}
impl Codec {
    fn open(stream: &ResourceStream, vorbis: bool) -> Result<Self> {
        let input = BufReader::with_capacity(32 << 10, stream.clone());
        if vorbis {
            OggStreamReader::new(input)
                .map(|r| Self::Vorbis(Box::new(r)))
                .map_err(error)
        } else {
            WavReader::new(input).map(Self::Wave).map_err(error)
        }
    }
    fn format(&self, stream: &ResourceStream) -> Result<(u16, u32, u64)> {
        match self {
            Self::Vorbis(v) => {
                let h = &v.ident_hdr;
                Ok((
                    u16::from(h.audio_channels),
                    h.audio_sample_rate,
                    vorbis_length(stream, v.stream_serial())?,
                ))
            }
            Self::Wave(w) => {
                let s = w.spec();
                let supported = match s.sample_format {
                    SampleFormat::Int => matches!(s.bits_per_sample, 8 | 16 | 24 | 32),
                    SampleFormat::Float => s.bits_per_sample == 32,
                };
                if !supported {
                    return Err("unsupported WAVE sample type".into());
                }
                Ok((s.channels, s.sample_rate, u64::from(w.duration())))
            }
        }
    }
    fn packet(&mut self, channels: usize, rate: u32, out: &mut VecDeque<Stereo>) -> Result<()> {
        match self {
            Self::Vorbis(v) => {
                for _ in 0..64 {
                    let raw = v
                        .read_dec_packet_itl()
                        .map_err(error)?
                        .ok_or("early end of Vorbis packet stream")?;
                    if usize::from(v.ident_hdr.audio_channels) != channels
                        || v.ident_hdr.audio_sample_rate != rate
                        || raw.len() % channels != 0
                        || raw.len() > 2 * 8192
                    {
                        return Err("inconsistent Vorbis packet".into());
                    }
                    if raw.is_empty() {
                        continue;
                    }
                    out.extend(raw.chunks_exact(channels).map(|p| [p[0], p[channels - 1]]));
                    return Ok(());
                }
                Err("too many empty Vorbis packets".into())
            }
            Self::Wave(w) => {
                let spec = w.spec();
                let frames = (w.samples::<i32>().len() / channels).min(2048);
                if frames == 0 {
                    return Err("early WAVE end".into());
                }
                let mut append = |sample: &mut dyn FnMut() -> Result<i16>| -> Result<()> {
                    for _ in 0..frames {
                        let left = sample()?;
                        let right = if channels == 1 { left } else { sample()? };
                        out.push_back([left, right]);
                    }
                    Ok(())
                };
                match spec.sample_format {
                    SampleFormat::Int => {
                        let mut samples = w.samples::<i32>();
                        append(&mut || {
                            let x = samples
                                .next()
                                .ok_or("truncated WAVE sample")?
                                .map_err(error)?;
                            let bits = spec.bits_per_sample;
                            Ok(if bits >= 16 {
                                (x >> (bits - 16)) as i16
                            } else {
                                (x << (16 - bits)) as i16
                            })
                        })
                    }
                    SampleFormat::Float => {
                        let mut samples = w.samples::<f32>();
                        append(&mut || {
                            let x = samples
                                .next()
                                .ok_or("truncated WAVE sample")?
                                .map_err(error)?;
                            if !x.is_finite() {
                                return Err("non-finite WAVE sample".into());
                            }
                            Ok(
                                (x.clamp(-1., 1.) * if x < 0. { 32768. } else { 32767. }).round()
                                    as i16,
                            )
                        })
                    }
                }
            }
        }
    }
}

// Store positions we actually reached in this immutable mount. Short and
// long Vorbis blocks can change the offset between granules and PCM frames.
#[derive(Clone, Copy, Default)]
struct Marker {
    granule: u32,
    pcm: u32,
    tail: Stereo,
}
#[derive(Clone, Copy)]
struct Alignment {
    serial: u32,
    last: Marker,
}
impl Alignment {
    fn observe(
        mut self,
        serial: u32,
        granule: Option<u64>,
        decoded: u64,
        tail: Stereo,
    ) -> Option<Self> {
        if self.serial != serial {
            return None;
        }
        if let Some(pos) = granule {
            if pos.abs_diff(decoded) > 8192
                || pos <= u64::from(self.last.granule)
                || decoded <= u64::from(self.last.pcm)
            {
                return None;
            }
            self.last = Marker {
                granule: u32::try_from(pos).ok()?,
                pcm: u32::try_from(decoded).ok()?,
                tail,
            };
        }
        Some(self)
    }
}
struct Prefix {
    stream: ResourceStream,
    serial: u32,
    points: Vec<Marker>,
}
#[derive(Default)]
pub(super) struct SeekHistory(VecDeque<Prefix>);

impl SeekHistory {
    fn remember(&mut self, part: &Part) {
        let Samples::Stream(w) = &part.samples else {
            return;
        };
        let Some(map) = w.proven else { return };
        if map.last.pcm == 0 {
            return;
        }
        let key = |p: &Prefix| p.serial == map.serial && p.stream.same_fixed_member(&w.stream);
        let mut entry = if let Some(i) = self.0.iter().position(key) {
            let Some(p) = self.0.remove(i) else { return };
            p
        } else {
            if self.0.len() >= 8 {
                self.0.pop_back();
            }
            Prefix {
                stream: w.stream.clone(),
                serial: map.serial,
                points: Vec::new(),
            }
        };
        // At most 8 * 2048 * 12 bytes of bookmarks per media host.
        if entry.points.len() < 2048
            && entry.points.last().is_none_or(|p| {
                map.last.granule > p.granule
                    && map.last.pcm.saturating_sub(p.pcm) >= (w.rate / 8).max(1024)
            })
        {
            entry.points.push(map.last);
        }
        self.0.push_front(entry);
    }
    fn prime(&self, part: &mut Part, frame: u64) -> Result<()> {
        let Samples::Stream(w) = &mut part.samples else {
            return Ok(());
        };
        let Some(map) = w.proven else { return Ok(()) };
        let current = frame * u64::from(w.rate) / RATE;
        let Some(p) = self
            .0
            .iter()
            .find(|p| p.serial == map.serial && p.stream.same_fixed_member(&w.stream))
        else {
            return Ok(());
        };
        let valid = &p.points[..p.points.partition_point(|q| u64::from(q.pcm) <= current)];
        let Some(target) = valid.last() else {
            return Ok(());
        };
        let rate = u64::from(w.rate);
        // A page search plus overlap preroll costs more than a short linear decode.
        if u64::from(target.granule) < rate * 4 || current >= w.native_count {
            return Ok(());
        }
        let Codec::Vorbis(v) = &mut w.codec else {
            return Ok(());
        };
        // Decode a full overlap window. Do not infer the sample cursor from
        // a page timestamp. Match an observed packet boundary and its final
        // stereo sample before using the original absolute resampling phase.
        let align = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            v.seek_absgp_pg(u64::from(target.granule) - rate - rate / 4)
                .ok()?;
            for _ in 0..512 {
                let chunk = v.read_dec_packet_itl().ok()??;
                if v.stream_serial() != map.serial
                    || v.ident_hdr.audio_sample_rate != w.rate
                    || usize::from(v.ident_hdr.audio_channels) != w.channels
                    || chunk.len() % w.channels != 0
                    || chunk.len() > 16384
                {
                    return None;
                }
                if chunk.is_empty() {
                    continue;
                }
                let Some(n) = v.get_last_absgp() else {
                    continue;
                };
                let pos = u32::try_from(n).ok()?;
                if pos > target.granule {
                    return None;
                }
                let Ok(i) = valid.binary_search_by_key(&pos, |q| q.granule) else {
                    continue;
                };
                let end = chunk.len();
                if [chunk[end - w.channels], chunk[end - 1]] != valid[i].tail {
                    return None;
                }
                return Some(valid[i]);
            }
            None
        }))
        .ok()
        .flatten();
        if let Some(last) = align {
            w.native_start = u64::from(last.pcm);
            w.proven = Some(Alignment { last, ..map });
            Ok(())
        } else {
            w.reset()
        }
    }
}

struct Window {
    stream: ResourceStream,
    codec: Codec,
    channels: usize,
    rate: u32,
    native_count: u64,
    proven: Option<Alignment>,
    native_start: u64,
    native: VecDeque<Stereo>,
}
impl Window {
    fn reset(&mut self) -> Result<()> {
        let vorbis = matches!(self.codec, Codec::Vorbis(_));
        self.codec = Codec::open(&self.stream, vorbis)?;
        self.native_start = 0;
        if let Some(proof) = &mut self.proven {
            proof.last = Marker::default()
        }
        self.native.clear();
        Ok(())
    }
    fn at(&mut self, frame: u64) -> Result<Stereo> {
        let phase = frame * u64::from(self.rate);
        let current = phase / RATE;
        let fraction = phase % RATE;
        if current < self.native_start {
            self.reset()?;
        }
        let last = (current + u64::from(fraction != 0)).min(self.native_count - 1);
        if let Codec::Wave(w) = &mut self.codec {
            if current.saturating_sub(self.native_start) >= 8192 {
                w.seek(current as u32).map_err(error)?;
                self.native.clear();
                self.native_start = current;
            }
        }
        while last >= self.native_start + self.native.len() as u64 {
            self.codec
                .packet(self.channels, self.rate, &mut self.native)?;
            if let (Some(map), Codec::Vorbis(v)) = (self.proven, &self.codec) {
                self.proven = map.observe(
                    v.stream_serial(),
                    v.get_last_absgp(),
                    self.native_start + self.native.len() as u64,
                    *self.native.back().ok_or("empty native packet")?,
                );
            }
            let skip = (current - self.native_start).min(self.native.len() as u64);
            self.native.drain(..skip as usize);
            self.native_start += skip;
        }
        let i = (current - self.native_start) as usize;
        let a = self.native[i];
        if current == last {
            return Ok(a);
        }
        let b = self.native[i + 1];
        let mut out = [0; 2];
        for c in 0..2 {
            let v = i64::from(a[c]) * (RATE - fraction) as i64 + i64::from(b[c]) * fraction as i64;
            let half = RATE as i64 / 2;
            out[c] = ((v + if v < 0 { -half } else { half }) / RATE as i64) as i16;
        }
        Ok(out)
    }
}

// The control thread owns this cache. Only immutable, completely decoded
// PCM can be shared. Every Play still gets its own queue, cursor and ramps.
const EFFECT_ENTRIES: usize = 32;
const EFFECT_BYTES: usize = 2 << 20;

struct Effect {
    stream: ResourceStream,
    vorbis: bool,
    pcm: Arc<Vec<Stereo>>,
}
impl Effect {
    fn bytes(&self) -> usize {
        self.pcm.capacity() * std::mem::size_of::<Stereo>()
    }
}
#[derive(Default)]
pub(super) struct EffectCache {
    recent: VecDeque<Effect>,
    bytes: usize,
}
impl EffectCache {
    fn get(&mut self, stream: &ResourceStream, require_vorbis: bool) -> Option<Part> {
        let index = self.recent.iter().position(|entry| {
            (!require_vorbis || entry.vorbis) && entry.stream.same_fixed_member(stream)
        })?;
        let entry = self.recent.remove(index)?;
        let part = Part {
            samples: Samples::Flat(entry.pcm.clone()),
            length: entry.pcm.len() as u64,
            vorbis: entry.vorbis,
        };
        self.recent.push_front(entry);
        Some(part)
    }

    fn insert(&mut self, entry: Effect) {
        let bytes = entry.bytes();
        if bytes > EFFECT_BYTES {
            return;
        }
        while self.recent.len() >= EFFECT_ENTRIES || self.bytes + bytes > EFFECT_BYTES {
            let Some(old) = self.recent.pop_back() else {
                return;
            };
            self.bytes -= old.bytes();
        }
        self.recent.push_front(entry);
        self.bytes += bytes;
    }
}

enum Samples {
    Flat(Arc<Vec<Stereo>>),
    Stream(Box<Window>),
}
struct Part {
    samples: Samples,
    length: u64,
    vorbis: bool,
}
impl Part {
    fn open(
        stream: ResourceStream,
        require_vorbis: bool,
        effects: Option<&mut EffectCache>,
    ) -> Result<Self> {
        let mut effects = effects.filter(|_| stream.is_fixed_member());
        if let Some(part) = effects
            .as_deref_mut()
            .and_then(|cache| cache.get(&stream, require_vorbis))
        {
            return Ok(part);
        }
        if stream.len() > MAX_ENCODED {
            return Err("sound resource exceeds 64 MiB".into());
        }
        let mut head = [0; 12];
        if stream.read_at(0, &mut head).map_err(error)? < 12 {
            return Err("truncated sound header".into());
        }
        let vorbis = head.starts_with(b"OggS");
        if !vorbis && (require_vorbis || !head.starts_with(b"RIFF") || &head[8..] != b"WAVE") {
            return Err("expected Ogg Vorbis or RIFF WAVE".into());
        }
        let codec = Codec::open(&stream, vorbis)?;
        let (channels, rate, native_count) = codec.format(&stream)?;
        let length = frame_count(rate, native_count, channels)?;
        let proven = match &codec {
            Codec::Vorbis(v)
                if length > CACHE_FRAMES && stream.loose_metadata().is_ok_and(|m| m.is_none()) =>
            {
                Some(Alignment {
                    serial: v.stream_serial(),
                    last: Marker::default(),
                })
            }
            _ => None,
        };
        let mut window = Window {
            proven,
            stream,
            codec,
            channels: usize::from(channels),
            rate,
            native_count,
            native_start: 0,
            native: VecDeque::with_capacity(8192),
        };
        let samples = if length <= CACHE_FRAMES {
            let mut pcm = Vec::with_capacity(length as usize);
            for i in 0..length {
                pcm.push(window.at(i)?);
            }
            let pcm = Arc::new(pcm);
            if let Some(cache) = effects {
                cache.insert(Effect {
                    stream: window.stream,
                    vorbis,
                    pcm: pcm.clone(),
                });
            }
            Samples::Flat(pcm)
        } else {
            Samples::Stream(Box::new(window))
        };
        Ok(Self {
            samples,
            length,
            vorbis,
        })
    }
    fn at(&mut self, frame: u64) -> Result<Stereo> {
        if frame >= self.length {
            return Err("audio cursor exceeded part".into());
        }
        match &mut self.samples {
            Samples::Flat(pcm) => Ok(pcm[frame as usize]),
            Samples::Stream(window) => window.at(frame),
        }
    }
}

pub(super) struct Sound {
    first: Part,
    continuation: Option<Part>,
}
impl Sound {
    pub fn open(
        resources: &Resources,
        path: &str,
        mut effects: Option<&mut EffectCache>,
    ) -> Result<Self> {
        let key = resource_key(path).map_err(error)?;
        let mut reason = None;
        for suffix in ["", ".ogg", ".OGG", ".wav", ".WAV"] {
            let candidate = format!("{key}{suffix}");
            let Some(stream) = resources.open(&candidate).map_err(error)? else {
                continue;
            };
            let first = match Part::open(stream, false, effects.as_deref_mut()) {
                Ok(part) => part,
                Err(e) => {
                    reason.get_or_insert(e);
                    continue;
                }
            };
            let mut continuation = None;
            if first.vorbis {
                if let Some((base, ext)) = candidate.rsplit_once('.') {
                    if let Some(stem) = base.strip_suffix("_a") {
                        let next = format!("{stem}_b.{ext}");
                        if let Some(stream) = resources.open(&next).map_err(error)? {
                            if stream.len() > MAX_ENCODED {
                                return Err("oversized Vorbis continuation".into());
                            }
                            // A malformed optional _b must not invalidate a valid _a.
                            // Resolve the companion separately even on a cached intro.
                            continuation = Part::open(stream, true, effects.as_deref_mut()).ok();
                        }
                    }
                }
            }
            let sound = Self {
                first,
                continuation,
            };
            if sound.duration() > MAX_FRAMES {
                return Err("joined sound exceeds duration limit".into());
            }
            return Ok(sound);
        }
        Err(format!(
            "sound {path}: {}",
            reason.as_deref().unwrap_or("resource was not found")
        ))
    }
    pub fn duration(&self) -> u64 {
        self.first.length + self.continuation.as_ref().map_or(0, |part| part.length)
    }
    pub fn loop_start(&self) -> u64 {
        if self.continuation.is_some() {
            self.first.length
        } else {
            0
        }
    }
    pub(super) fn resume(&mut self, frame: u64, history: &SeekHistory) -> Result<()> {
        if frame < RATE * 4 || frame >= self.duration() {
            return Ok(());
        }
        if frame < self.first.length {
            history.prime(&mut self.first, frame)?;
        } else if let Some(body) = &mut self.continuation {
            history.prime(body, frame - self.first.length)?;
        }
        Ok(())
    }
    pub fn fill(
        &mut self,
        mut frame: u64,
        count: usize,
        looping: bool,
        history: &mut SeekHistory,
    ) -> Result<Vec<Stereo>> {
        let mut output = Vec::with_capacity(count);
        let length = self.duration();
        let repeat = self.loop_start();
        while output.len() < count {
            if frame >= length {
                if !looping {
                    break;
                }
                frame = repeat + (frame - repeat) % (length - repeat);
            }
            let next = if frame < self.first.length {
                self.first.at(frame)?
            } else {
                self.continuation
                    .as_mut()
                    .ok_or("missing continuation")?
                    .at(frame - self.first.length)?
            };
            output.push(next);
            frame += 1;
        }
        history.remember(&self.first);
        if let Some(part) = &self.continuation {
            history.remember(part);
        }
        Ok(output)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn sample_rate_bounds_and_round_up() {
        assert_eq!(frame_count(44100, 441, 1).unwrap(), 480);
        assert_eq!(frame_count(96000, 3, 2).unwrap(), 2);
        assert!(frame_count(0, 10, 2).is_err());
        assert!(frame_count(48000, 10, 3).is_err());
    }
}

#[cfg(test)]
mod restart_identity_tests {
    use super::*;
    #[test]
    fn packet_timing_tracks_changing_offsets_and_rejects_discontinuities() {
        let empty = Alignment {
            serial: 17,
            last: Marker::default(),
        };
        let first = empty.observe(17, Some(43968), 44416, [1, 2]).unwrap();
        assert_eq!((first.last.granule, first.last.pcm), (43968, 44416));
        let next = first.observe(17, Some(53696), 53696, [3, 4]).unwrap();
        assert_eq!(next.last.tail, [3, 4]);
        assert_eq!(next.last.pcm, next.last.granule);
        assert!(first.observe(17, Some(43968), 45440, [1, 2]).is_none());
        assert!(first.observe(18, Some(44992), 45440, [1, 2]).is_none());
        assert!(empty.observe(17, Some(u64::MAX), 61, [0, 0]).is_none());
        assert!(empty.observe(17, Some(1), 65536, [0, 0]).is_none());
    }
    #[test]
    fn prior_mount_or_neighbour_never_authorizes_a_skip() {
        let mount = || Resources::from_memory([("x", vec![0; 4]), ("y", vec![0; 4])]).unwrap();
        let a = mount();
        let b = mount();
        let x = a.open("x").unwrap().unwrap();
        assert!(x.same_fixed_member(&a.open("x").unwrap().unwrap()));
        assert!(!x.same_fixed_member(&a.open("y").unwrap().unwrap()));
        assert!(!x.same_fixed_member(&b.open("x").unwrap().unwrap()));
    }
}

#[cfg(test)]
mod effect_tests {
    use super::*;

    fn wav(value: i16, frames: usize) -> Vec<u8> {
        let mut output = std::io::Cursor::new(Vec::new());
        let spec = hound::WavSpec {
            channels: 1,
            sample_rate: SAMPLE_RATE,
            bits_per_sample: 16,
            sample_format: SampleFormat::Int,
        };
        let mut writer = hound::WavWriter::new(&mut output, spec).unwrap();
        for _ in 0..frames {
            writer.write_sample(value).unwrap();
        }
        writer.finalize().unwrap();
        output.into_inner()
    }

    fn short(files: &Resources, name: &str, cache: &mut EffectCache) -> Arc<Vec<Stereo>> {
        let sound = Sound::open(files, name, Some(cache)).unwrap();
        let Samples::Flat(pcm) = sound.first.samples else {
            panic!("expected a short sample");
        };
        pcm
    }

    #[test]
    fn only_complete_fixed_members_with_the_right_format_share_pcm() {
        let files = Resources::from_memory([
            ("tap.wav", wav(77, 96)),
            ("tap_b.ogg", wav(11, 96)),
            ("bad.wav", vec![0; 44]),
            ("long.wav", wav(22, CACHE_FRAMES as usize + 1)),
        ])
        .unwrap();
        let mut cache = EffectCache::default();
        let first = short(&files, "tap", &mut cache);
        let again = short(&files, "tap.wav", &mut cache);
        assert!(Arc::ptr_eq(&first, &again));
        let other = Resources::from_memory([("tap.wav", wav(-77, 96))]).unwrap();
        assert_eq!(short(&other, "tap", &mut cache)[0], [-77; 2]);
        // The suffix is not proof of Vorbis. An individually playable WAV
        // cannot become a companion just because its PCM is already cached.
        assert_eq!(short(&files, "tap_b.ogg", &mut cache)[0], [11; 2]);
        let body = files.open("tap_b.ogg").unwrap().unwrap();
        assert!(Part::open(body, true, Some(&mut cache)).is_err());
        assert!(Sound::open(&files, "bad", Some(&mut cache)).is_err());
        let long = Sound::open(&files, "long", Some(&mut cache)).unwrap();
        assert!(matches!(long.first.samples, Samples::Stream(_)));
        assert_eq!(cache.recent.len(), 3);
    }

    #[test]
    fn loose_override_is_reopened_even_after_a_same_size_edit() {
        let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../build/tmp");
        std::fs::create_dir_all(&root).unwrap();
        let path = root.join(format!("media-effect-{}", std::process::id()));
        std::fs::create_dir(&path).unwrap();
        let file = path.join("tap.wav");
        std::fs::write(&file, wav(25, 96)).unwrap();
        let mut cache = EffectCache::default();
        let fixed = Resources::from_memory([("tap.wav", wav(11, 96))]).unwrap();
        assert_eq!(short(&fixed, "tap", &mut cache)[0], [11; 2]);
        let overlay = Resources::from_directory(&path, "").unwrap();
        let files = Resources::chain([overlay, fixed]).unwrap();
        assert_eq!(short(&files, "tap", &mut cache)[0], [25; 2]);
        std::fs::write(&file, wav(-25, 96)).unwrap();
        assert_eq!(short(&files, "tap", &mut cache)[0], [-25; 2]);
        assert_eq!(cache.recent.len(), 1);
        std::fs::remove_file(file).unwrap();
        assert!(Sound::open(&files, "tap", Some(&mut cache)).is_err());
        std::fs::remove_dir(path).unwrap();
    }

    #[test]
    fn eviction_respects_recency_and_pcm_budget_without_retiring_live_samples() {
        let files = Resources::from_memory(
            (0..=EFFECT_ENTRIES).map(|i| (format!("fx{i}"), wav(i as i16, 4))),
        )
        .unwrap();
        let mut cache = EffectCache::default();
        let zero = short(&files, "fx0", &mut cache);
        let one = short(&files, "fx1", &mut cache);
        for i in 2..EFFECT_ENTRIES {
            short(&files, &format!("fx{i}"), &mut cache);
        }
        assert!(Arc::ptr_eq(&zero, &short(&files, "fx0", &mut cache)));
        short(&files, &format!("fx{EFFECT_ENTRIES}"), &mut cache);
        assert_eq!(cache.recent.len(), EFFECT_ENTRIES);
        assert!(Arc::ptr_eq(&zero, &short(&files, "fx0", &mut cache)));
        assert!(!Arc::ptr_eq(&one, &short(&files, "fx1", &mut cache)));
        assert_eq!(one[0], [1; 2]);

        let mut cache = EffectCache::default();
        let frames = CACHE_FRAMES as usize;
        let limit = EFFECT_BYTES / (frames * std::mem::size_of::<Stereo>());
        for i in 0..=limit {
            cache.insert(Effect {
                stream: files.open(&format!("fx{i}")).unwrap().unwrap(),
                vorbis: false,
                pcm: Arc::new(vec![[0; 2]; frames]),
            });
        }
        assert_eq!(cache.recent.len(), limit);
        assert!(cache.bytes <= EFFECT_BYTES);
        let oldest = files.open("fx0").unwrap().unwrap();
        assert!(cache.get(&oldest, false).is_none());
    }
}
