// SPDX-License-Identifier: GPL-3.0-or-later
//! Bounded game image decoding. PNG palette expansion, Adam7 and tRNS are
//! resolved before publishing. Bitmap bytes are always straight RGBA8.
mod png8;
mod prefetch;
mod restore;
use crate::cache::Cache;
use selenis_content::Resources;
use selenis_runtime::{Bitmap, Result};
use std::{
    collections::BTreeSet,
    io::Cursor,
    sync::Arc,
    time::{Duration, Instant},
};
use zune_jpeg::{
    zune_core::{colorspace::ColorSpace, options::DecoderOptions},
    JpegDecoder,
};

pub(crate) fn length(w: u32, h: u32) -> Result<usize> {
    if w == 0 || h == 0 || w > 8192 || h > 8192 {
        return Err(format!("invalid surface {w} x {h}"));
    }
    Ok(w as usize * h as usize * 4)
}
pub(crate) fn blank(len: usize) -> Arc<[u8]> {
    std::iter::repeat_n(0, len).collect()
}
#[derive(Clone)]
struct Image {
    main: Arc<Bitmap>,
    gray8: bool,
    mask: Option<Arc<Bitmap>>,
}
impl Image {
    fn new(width: u32, height: u32, rgba: Arc<[u8]>, gray8: bool) -> Self {
        Self {
            main: Arc::new(Bitmap {
                width,
                height,
                rgba,
            }),
            gray8,
            mask: None,
        }
    }
    fn bytes(&self) -> usize {
        self.main.rgba.len() + self.mask.as_ref().map_or(0, |m| m.rgba.len())
    }
    fn as_mask(&mut self) -> Arc<Bitmap> {
        if !self.gray8 {
            return self.main.clone();
        }
        let main = &self.main;
        self.mask
            .get_or_insert_with(|| {
                let mut rgba = main.rgba.clone();
                for p in Arc::make_mut(&mut rgba).as_chunks_mut::<4>().0 {
                    p[3] = p[0]
                }
                Arc::new(Bitmap {
                    rgba,
                    width: main.width,
                    height: main.height,
                })
            })
            .clone()
    }
}
fn png_image(bytes: &[u8], limit: usize) -> Result<Image> {
    let mut decoder = png::Decoder::new(Cursor::new(bytes));
    decoder.set_limits(png::Limits { bytes: 96 << 20 });
    decoder.set_ignore_text_chunk(true);
    decoder.set_ignore_iccp_chunk(true);
    decoder.set_transformations(
        png::Transformations::ALPHA | png::Transformations::EXPAND | png::Transformations::STRIP_16,
    );
    let mut reader = decoder.read_info().map_err(|e| e.to_string())?;
    let info = reader.info();
    let (w, h) = (info.width, info.height);
    let gray8 = info.bit_depth == png::BitDepth::Eight
        && info.color_type == png::ColorType::Grayscale
        && info.trns.is_none();
    let size = length(w, h)?;
    if size > limit {
        return Err("PNG preload budget".into());
    }
    if reader.output_buffer_size() > size {
        return Err("PNG output budget".into());
    }
    let mut out = blank(size);
    let data = Arc::get_mut(&mut out).unwrap();
    if png8::eligible(bytes, size) {
        if png8::decode(bytes, w, data).is_some() {
            return Ok(Image::new(w, h, out, false));
        }
        // Only a fully checked stream is published. Restore the reader's
        // original initial buffer and let it classify all other inputs.
        data.fill(0);
    }
    let result = reader.next_frame(data).map_err(|e| e.to_string())?;
    if result.width != w || result.height != h || result.bit_depth != png::BitDepth::Eight {
        return Err("unsupported PNG sample layout".into());
    }
    expand(data, result.buffer_size(), result.color_type.samples())?;
    reader.finish().map_err(|e| e.to_string())?;
    Ok(Image::new(w, h, out, gray8))
}
fn expand(data: &mut [u8], used: usize, n: usize) -> Result<()> {
    if !(1..=4).contains(&n) || used != data.len() / 4 * n {
        return Err("image byte count mismatch".into());
    }
    if n == 4 {
        return Ok(());
    }
    // Expand toward the tail so each source pixel is read before being overwritten.
    for i in (0..data.len() / 4).rev() {
        let j = i * n;
        let r = data[j];
        let rgba = match n {
            1 => [r, r, r, 255],
            2 => [r, r, r, data[j + 1]],
            _ => [r, data[j + 1], data[j + 2], 255],
        };
        data[i * 4..i * 4 + 4].copy_from_slice(&rgba);
    }
    Ok(())
}
fn jpeg_image(bytes: &[u8], limit: usize) -> Result<Image> {
    let opt = DecoderOptions::default()
        .set_max_width(8192)
        .set_max_height(8192)
        .jpeg_set_max_scans(128)
        .jpeg_set_out_colorspace(ColorSpace::RGBA);
    let mut decoder = JpegDecoder::new_with_options(bytes, opt);
    decoder.decode_headers().map_err(|e| e.to_string())?;
    let info = decoder.info().ok_or("JPEG header")?;
    let (w, h) = (info.width as u32, info.height as u32);
    let size = length(w, h)?;
    if size > limit {
        return Err("JPEG preload budget".into());
    }
    let n = decoder
        .get_output_colorspace()
        .ok_or("JPEG colorspace")?
        .num_components();
    let used = decoder
        .output_buffer_size()
        .filter(|&n| n <= size)
        .ok_or("JPEG output budget")?;
    let mut out = blank(size);
    let data = Arc::get_mut(&mut out).unwrap();
    decoder
        .decode_into(&mut data[..used])
        .map_err(|e| e.to_string())?;
    expand(data, used, n)?;
    Ok(Image::new(w, h, out, false))
}
fn parse(bytes: &[u8]) -> Result<Image> {
    parse_limited(bytes, usize::MAX)
}
fn parse_limited(bytes: &[u8], limit: usize) -> Result<Image> {
    if bytes.len() > 128 << 20 {
        return Err("encoded image too large".into());
    }
    if bytes.starts_with(b"\x89PNG\r\n\x1a\n") {
        png_image(bytes, limit)
    } else if bytes.starts_with(&[0xff, 0xd8]) {
        jpeg_image(bytes, limit)
    } else {
        Err("unrecognized image format".into())
    }
}
pub fn decode(bytes: &[u8]) -> Result<Arc<Bitmap>> {
    Ok(parse(bytes)?.main)
}
struct Resident {
    image: Image,
    fixed: bool,
    retained: bool,
    last_use: Instant,
}

fn borrowed(bitmap: &Arc<Bitmap>) -> bool {
    Arc::strong_count(bitmap) > 1 || Arc::strong_count(&bitmap.rgba) > 1
}

fn held(keys: &BTreeSet<Arc<str>>, key: &str) -> bool {
    keys.contains(key)
        || key.rsplit_once('.').is_some_and(|(base, ext)| {
            matches!(ext, "png" | "PNG" | "jpg" | "JPG" | "jpeg" | "JPEG") && keys.contains(base)
        })
}

// Hysteresis keeps the hard insertion limit independent of background work.
// These are soft limits. An in-use or non-reproducible image is never a victim.
const START: usize = 160 << 20;
const STEADY: usize = 128 << 20;
const PAUSED: usize = 80 << 20;
const LARGE: usize = 2 << 20;

pub struct Images {
    resources: Arc<Resources>,
    cache: Cache<String, Resident>,
    restore: Option<restore::Restore>,
    worker: prefetch::Worker,
    trimming: bool,
    hits: u64,
    decodes: u64,
}
impl Images {
    pub fn new(resources: Arc<Resources>, bytes: usize) -> Self {
        Self {
            resources,
            cache: Cache::new(bytes, 4096),
            restore: None,
            worker: Default::default(),
            trimming: false,
            hits: 0,
            decodes: 0,
        }
    }
    pub fn retained_bytes(&self) -> usize {
        self.cache.used()
    }
    pub fn stats(&self) -> (u64, u64) {
        (self.hits, self.decodes)
    }
    pub fn clear(&mut self) {
        self.restore = None;
        self.worker.cancel();
        self.trimming = false;
        self.cache.clear()
    }
    pub(crate) fn needs_trim(&self, paused: bool) -> bool {
        self.cache.used()
            > if paused {
                PAUSED
            } else if self.trimming {
                STEADY
            } else {
                START
            }
    }
    pub(crate) fn reclaim(
        &mut self,
        now: Instant,
        keys: &BTreeSet<Arc<str>>,
        paused: bool,
    ) -> usize {
        if !self.needs_trim(paused) {
            self.trimming = false;
            return 0;
        }
        let (target, quota) = if paused { (PAUSED, 8) } else { (STEADY, 1) };
        let bytes = self.cache.trim_to(target, quota, |key, entry, bytes| {
            if !entry.fixed {
                return None;
            }
            // Displayed items can hold a bitmap for many seconds without
            // touching the LRU again. A mask may be its only active use.
            entry.retained = held(keys, key);
            if borrowed(&entry.image.main)
                || entry.image.mask.as_ref().is_some_and(borrowed)
                || entry.retained
            {
                entry.last_use = now;
                return None;
            }
            let age = now.saturating_duration_since(entry.last_use);
            if bytes >= LARGE && age >= Duration::from_secs(if paused { 3 } else { 10 }) {
                Some(0)
            } else if paused && age >= Duration::from_secs(60) {
                Some(1)
            } else {
                None
            }
        });
        if !paused || self.trimming {
            self.trimming = self.cache.used() > STEADY;
        }
        bytes
    }
    fn admit(&mut self, key: String, value: Resident, bytes: usize) {
        let now = value.last_use;
        self.cache.insert_by(key, value, bytes, |other, size| {
            // Script preloads are normally older than a succession of CGs.
            // Prefer cold, reproducible surfaces before bound or live ones.
            if !other.fixed
                || borrowed(&other.image.main)
                || other.image.mask.as_ref().is_some_and(borrowed)
            {
                return 3;
            }
            if other.retained
                || now.saturating_duration_since(other.last_use) < Duration::from_millis(600)
            {
                return 2;
            }
            u8::from(size < LARGE)
        });
    }
    pub fn get(&mut self, key: &str, mask: bool) -> Result<Option<Arc<Bitmap>>> {
        if let Some(entry) = self.cache.get_mut(key) {
            let now = Instant::now();
            entry.last_use = now;
            let cached = &entry.image;
            self.hits += 1;
            if !mask || !cached.gray8 {
                return Ok(Some(cached.main.clone()));
            }
            if let Some(image) = &cached.mask {
                return Ok(Some(image.clone()));
            }
            let mut pair = cached.clone();
            let out = pair.as_mask();
            let len = pair.bytes();
            let fixed = entry.fixed;
            let retained = entry.retained;
            self.admit(
                key.into(),
                Resident {
                    image: pair,
                    retained,
                    fixed,
                    last_use: now,
                },
                len,
            );
            return Ok(Some(out));
        }
        let from_bind = self.worker.take(key);
        let retained = from_bind.is_some();
        let warm = from_bind.or_else(|| self.restore.as_mut()?.demand(key, &mut self.worker));
        let (mut image, fixed) = if let Some(image) = warm {
            (image, true)
        } else {
            let Some(stream) = self.resources.open(key).map_err(|e| e.to_string())? else {
                return Ok(None);
            };
            let fixed = stream.is_fixed_member();
            let bytes = stream.read_all(128 << 20).map_err(|e| e.to_string())?;
            drop(stream);
            (
                parse(&bytes).map_err(|e| format!("decode {key}: {e}"))?,
                fixed,
            )
        };
        self.decodes += 1;
        let value = if mask {
            image.as_mask()
        } else {
            image.main.clone()
        };
        let len = image.bytes();
        self.admit(
            key.into(),
            Resident {
                image,
                retained,
                fixed,
                last_use: Instant::now(),
            },
            len,
        );
        Ok(Some(value))
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn alpha_and_colour_share_a_decode_but_not_storage() {
        let mut data = vec![];
        {
            let mut e = png::Encoder::new(&mut data, 3, 1);
            e.set_color(png::ColorType::Grayscale);
            let mut w = e.write_header().unwrap();
            w.write_image_data(&[0, 70, 255]).unwrap();
        }
        let res = Resources::from_memory([("x.png", data)]).unwrap();
        let mut images = Images::new(Arc::new(res), 64);
        let a = images.get("x.png", false).unwrap().unwrap();
        let b = images.get("x.png", true).unwrap().unwrap();
        assert_eq!(images.stats(), (1, 1));
        assert_eq!(&a.rgba[4..8], &[70, 70, 70, 255]);
        assert_eq!(&b.rgba[4..8], &[70, 70, 70, 70]);
        images.clear();
        assert_eq!(a.rgba[7], 255);
    }
    #[test]
    fn malformed_and_large_fail() {
        assert!(decode(b"\x89PNG\r\n\x1a\n").is_err());
        assert!(decode(&[255, 216, 255, 217]).is_err());
        assert!(length(u32::MAX, 1024).is_err());
    }

    // Simulated charges keep policy tests small. The decoder round trip
    // below measures real payload bytes.
    fn ledger() -> Images {
        Images::new(Arc::new(Resources::default()), 256 << 20)
    }
    fn add(c: &mut Images, key: &str, size: usize, now: Instant, fixed: bool) {
        let image = Image::new(1, 1, Arc::from([3u8, 3, 3, 255]), true);
        c.cache.insert(
            key.to_owned(),
            Resident {
                image,
                fixed,
                retained: false,
                last_use: now,
            },
            size,
        );
    }

    #[test]
    fn hard_pressure_uses_the_script_working_set_but_never_overcommits() {
        let now = Instant::now();
        let old = now - Duration::from_secs(3);
        let mut c = ledger();
        add(&mut c, "held.png", 8 << 20, old, true);
        add(&mut c, "loose.png", 8 << 20, old, false);
        for k in 0..3 {
            add(&mut c, &format!("past{k}"), 80 << 20, old, true);
        }
        let mut held_now = BTreeSet::from([Arc::from("held")]);
        assert_eq!(c.reclaim(now, &held_now, false), 0);
        let resident = || Resident {
            image: Image::new(1, 1, Arc::from([1u8; 4]), false),
            fixed: true,
            retained: false,
            last_use: now,
        };
        c.admit("next".into(), resident(), 96 << 20);
        assert!(c.cache.contains("held.png") && c.cache.contains("loose.png"));
        assert_eq!(c.retained_bytes(), 192 << 20);
        held_now.clear();
        c.reclaim(now, &held_now, false);
        assert!(!c.cache.get("held.png").unwrap().retained);
        c.admit("large".into(), resident(), 256 << 20);
        assert_eq!(c.retained_bytes(), 256 << 20);
        assert!(!c.cache.contains("held.png"));
    }
    #[test]
    fn foreground_keeps_menu_and_bounded_cold_batches() {
        let now = Instant::now();
        let mut c = ledger();
        let keys = BTreeSet::new();
        add(&mut c, "icon", 1024, now, true);
        for key in ["a", "b", "c", "d", "e", "f"] {
            add(&mut c, key, 32 << 20, now, true);
        }
        assert_eq!(c.reclaim(now + Duration::from_secs(9), &keys, false), 0);
        let later = now + Duration::from_secs(12);
        assert_eq!(c.reclaim(later, &keys, false), 32 << 20);
        assert!(c.cache.get("a").is_none());
        c.get("b", false).unwrap();
        assert_eq!(c.reclaim(later, &keys, false), 32 << 20);
        assert!(c.cache.get("c").is_none());
        assert_eq!(c.reclaim(later, &keys, false), 32 << 20);
        assert!(!c.needs_trim(false));
        assert_eq!(c.reclaim(later, &keys, false), 0);
        assert!(c.cache.get("icon").is_some());
    }

    #[test]
    fn pins_loose_sources_active_pixels_and_masks_cannot_be_swept() {
        let mut c = ledger();
        let now = Instant::now();
        let later = now + Duration::from_secs(120);
        for key in ["plain", "mask", "bitmap", "stage.png", "bind.JPEG"] {
            add(&mut c, key, 32 << 20, now, true);
        }
        add(&mut c, "override", 32 << 20, now, false);
        let keys = BTreeSet::from([Arc::<str>::from("bind"), Arc::from("stage.png")]);
        let pixels = c.get("plain", false).unwrap().unwrap().rgba.clone();
        let mask = c.cache.get_mut("mask").unwrap().image.as_mask();
        let main = c.get("bitmap", false).unwrap().unwrap();
        assert_eq!(c.reclaim(later, &keys, false), 0);
        assert_eq!(c.reclaim(later, &keys, true), 0);
        drop((pixels, mask, main));
        assert_eq!(c.reclaim(later, &keys, true), 0);
        assert_eq!(
            c.reclaim(later + Duration::from_secs(4), &keys, true),
            96 << 20
        );
        assert_eq!(c.retained_bytes(), 96 << 20);
        assert_eq!(c.reclaim(later + Duration::from_secs(90), &keys, true), 0);
        assert!(c.cache.get("override").is_some());
    }

    #[test]
    fn paused_cache_prefers_large_images_and_limits_each_sweep() {
        let now = Instant::now();
        let mut c = ledger();
        let keys = BTreeSet::new();
        add(&mut c, "pin", 96 << 20, now, false);
        for i in 0..10 {
            add(&mut c, &i.to_string(), 1024, now, true);
        }
        add(&mut c, "bg", 8 << 20, now, true);
        assert_eq!(c.reclaim(now + Duration::from_secs(2), &keys, true), 0);
        assert_eq!(
            c.reclaim(now + Duration::from_secs(70), &keys, true),
            (8 << 20) + 7 * 1024
        );
        assert_eq!(
            c.reclaim(now + Duration::from_secs(71), &keys, true),
            3 * 1024
        );
        assert_eq!(c.retained_bytes(), 96 << 20);
    }

    #[test]
    fn fixed_image_reloaded_byte_for_byte_and_loose_override_left_intact() {
        let mut data = vec![];
        {
            let mut e = png::Encoder::new(&mut data, 3, 1);
            e.set_color(png::ColorType::Grayscale);
            e.write_header()
                .unwrap()
                .write_image_data(&[0, 70, 255])
                .unwrap();
        }
        let r = Resources::from_memory([("x.png", data.clone())]).unwrap();
        let mut c = Images::new(Arc::new(r), 256 << 20);
        let now = Instant::now();
        let later = now + Duration::from_secs(90);
        add(&mut c, "pinned", 96 << 20, now, false);
        let get = |c: &mut Images, m| c.get("x.png", m).unwrap().unwrap().rgba.to_vec();
        let pixels = (get(&mut c, false), get(&mut c, true));
        assert_eq!(c.reclaim(later, &BTreeSet::new(), true), 24);
        assert_eq!((get(&mut c, false), get(&mut c, true)), pixels);
        assert_eq!(c.stats(), (2, 2));

        let root = std::env::temp_dir().join(format!("selenis-cold-loose-{}", std::process::id()));
        std::fs::create_dir(&root).unwrap();
        let path = root.join("x.png");
        std::fs::write(&path, data).unwrap();
        let loose = Resources::from_directory(&root, "").unwrap();
        let mut c = Images::new(Arc::new(loose), 256 << 20);
        add(&mut c, "pinned", 96 << 20, now, false);
        assert_eq!(get(&mut c, false), pixels.0);
        std::fs::remove_file(path).unwrap();
        std::fs::remove_dir(root).unwrap();
        assert_eq!(c.reclaim(later, &BTreeSet::new(), true), 0);
        assert_eq!(get(&mut c, false), pixels.0);
    }
}
