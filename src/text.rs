// SPDX-License-Identifier: GPL-3.0-or-later
//! Glyphs are rasterized on demand. A script size is a cell height, and
//! outline and shadow take space in the line just as they do in the bitmap.
use crate::{
    cache::Cache,
    image::{blank, length},
};
use ab_glyph_rasterizer::{point, Point, Rasterizer};
use selenis_content::Resources;
use selenis_runtime::{Bitmap, Rect, Result, Text};
use std::{
    collections::HashMap,
    io::Read,
    path::{Path, PathBuf},
    sync::Arc,
};
use ttf_parser::{Face, OutlineBuilder};

#[derive(Clone)]
pub(crate) struct Raster {
    pub image: Arc<Bitmap>,
    pub region: Rect,
    pub crop: Option<Rect>,
    pub advance: (f32, f32),
}
#[derive(Eq, PartialEq, Hash, Clone)]
struct Key {
    font: FontId,
    text: String,
    size: u32,
    italic: bool,
    bold: bool,
    vertical: bool,
    pitch: u32,
    color: u32,
    outline: u32,
    edge: u32,
    shadow: Option<(i32, i32, u32)>,
}
impl Key {
    fn new(font: FontId, t: &Text) -> Self {
        Self {
            font,
            text: t.text.clone(),
            size: t.size.to_bits(),
            italic: t.italic,
            bold: t.bold,
            vertical: t.vertical,
            pitch: t.pitch.to_bits(),
            color: t.color,
            outline: t.outline.ceil().clamp(0., 32.) as u32,
            edge: t.outline_color,
            shadow: t
                .shadow
                .filter(|(x, y, _)| *x != 0. || *y != 0.)
                .map(|(x, y, c)| {
                    (
                        x.round().clamp(-128., 128.) as i32,
                        y.round().clamp(-128., 128.) as i32,
                        c,
                    )
                }),
        }
    }
}
struct Pen<'a> {
    out: &'a mut Rasterizer,
    first: Point,
    at: Point,
    scale: f32,
    slant: f32,
    left: f32,
    baseline: f32,
}
impl Pen<'_> {
    fn place(&self, x: f32, y: f32) -> Point {
        point(
            (x + self.slant * y) * self.scale - self.left,
            self.baseline - y * self.scale,
        )
    }
}
impl OutlineBuilder for Pen<'_> {
    fn move_to(&mut self, x: f32, y: f32) {
        self.at = self.place(x, y);
        self.first = self.at
    }
    fn line_to(&mut self, x: f32, y: f32) {
        let p = self.place(x, y);
        self.out.draw_line(self.at, p);
        self.at = p
    }
    fn quad_to(&mut self, x1: f32, y1: f32, x: f32, y: f32) {
        let p = self.place(x, y);
        self.out.draw_quad(self.at, self.place(x1, y1), p);
        self.at = p
    }
    fn curve_to(&mut self, x1: f32, y1: f32, x2: f32, y2: f32, x: f32, y: f32) {
        let p = self.place(x, y);
        self.out
            .draw_cubic(self.at, self.place(x1, y1), self.place(x2, y2), p);
        self.at = p
    }
    fn close(&mut self) {
        self.out.draw_line(self.at, self.first);
        self.at = self.first
    }
}

const MAX_FONT_BYTES: usize = 48 << 20;
const FONT_BUDGET: usize = 128 << 20;
const MAX_FACES: usize = 32;

// IDs refer to the immutable mount index, never to an evictable cache slot.
// A rendered run can stay useful after its font bytes have been reclaimed.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
enum FontId {
    Platform,
    Resource(usize),
}

pub(crate) struct Fonts {
    mount: Arc<Resources>,
    platform: Option<PathBuf>,
    candidates: Vec<String>,
    names: HashMap<String, FontId>,
    fonts: Cache<FontId, Arc<Vec<u8>>>,
    pub(crate) atlas: Option<Arc<selenis_runtime::FontAtlas>>,
    cache: Cache<Key, Raster>,
}
fn default_font() -> Option<PathBuf> {
    #[cfg(target_os = "android")]
    let names = [
        "/system/fonts/NotoSansCJK-Regular.ttc",
        "/product/fonts/NotoSansCJK-Regular.ttc",
        "/system/fonts/DroidSansFallback.ttf",
        "/system/fonts/NotoSansJP-Regular.otf",
        "/system/fonts/Roboto-Regular.ttf",
    ];
    #[cfg(target_os = "windows")]
    let names = [
        "C:/Windows/Fonts/msyh.ttc",
        "C:/Windows/Fonts/msgothic.ttc",
        "C:/Windows/Fonts/arial.ttf",
    ];
    #[cfg(not(any(target_os = "windows", target_os = "android")))]
    let names = [
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    ];
    names.iter().map(PathBuf::from).find(|p| p.is_file())
}
impl Fonts {
    pub fn new(mount: Arc<Resources>, path: Option<PathBuf>) -> Self {
        let candidates = mount
            .names()
            .filter(|k| {
                k.rsplit_once('.').is_some_and(|(_, ex)| {
                    ["ttf", "ttc", "otf"]
                        .iter()
                        .any(|x| ex.eq_ignore_ascii_case(x))
                })
            })
            .take(1024)
            .map(String::from)
            .collect();
        Self {
            mount,
            platform: path.or_else(default_font),
            candidates,
            names: HashMap::new(),
            fonts: Cache::new(FONT_BUDGET, MAX_FACES),
            atlas: None,
            cache: Cache::new(32 << 20, 8192),
        }
    }
    fn font(&mut self, n: &str) -> Result<FontId> {
        if n.len() > 1024 {
            return Err("font name length".into());
        }
        if let Some(&id) = self.names.get(n) {
            return Ok(id);
        }
        let matched = self.candidates.iter().position(|s| {
            let stem = Path::new(s)
                .file_stem()
                .and_then(|s| s.to_str())
                .unwrap_or("");
            s.eq_ignore_ascii_case(n)
                || stem.eq_ignore_ascii_case(n)
                || s.rsplit('/')
                    .next()
                    .is_some_and(|leaf| leaf.eq_ignore_ascii_case(n))
        });
        let id = match matched {
            Some(i) => FontId::Resource(i),
            None if self.platform.is_some() => FontId::Platform,
            None if !self.candidates.is_empty() => FontId::Resource(0),
            None => return Err("no usable platform or resource font".into()),
        };
        if self.names.len() < 2048 {
            self.names.insert(n.into(), id);
        }
        Ok(id)
    }

    fn make_room(&mut self, len: u64) -> Result<usize> {
        if len == 0 || len > MAX_FONT_BYTES as u64 {
            return Err("invalid font length".into());
        }
        let len = len as usize;
        let target = FONT_BUDGET - len;
        // While resolving a fallback the primary face is borrowed by raster_run.
        // Make room before reading, without charging its pixels as font data.
        self.fonts.trim_to(target, MAX_FACES, |_, data, _| {
            (Arc::strong_count(data) == 1).then_some(0)
        });
        if self.fonts.used() > target {
            return Err("font residency limit".into());
        }
        Ok(len)
    }

    fn face_bytes(&mut self, id: FontId) -> Result<Arc<Vec<u8>>> {
        if let Some(data) = self.fonts.get(&id) {
            return Ok(data.clone());
        }
        let bytes = match id {
            FontId::Resource(i) => {
                let stream = self
                    .mount
                    .open(&self.candidates[i])
                    .map_err(|e| e.to_string())?
                    .ok_or("missing font resource")?;
                let len = self.make_room(stream.len())?;
                stream.read_all(len).map_err(|e| e.to_string())?
            }
            FontId::Platform => {
                let path = self.platform.as_ref().ok_or("missing platform font")?;
                let mut file = std::fs::File::open(path).map_err(|e| e.to_string())?;
                let len = self.make_room(file.metadata().map_err(|e| e.to_string())?.len())?;
                let mut data = vec![0; len];
                file.read_exact(&mut data).map_err(|e| e.to_string())?;
                data
            }
        };
        Face::parse(&bytes, 0).map_err(|e| format!("invalid font: {e:?}"))?;
        let data = Arc::new(bytes);
        self.fonts.insert(id, data.clone(), data.len());
        Ok(data)
    }

    pub fn raster(&mut self, t: &Text) -> Result<Raster> {
        if !t.size.is_finite()
            || !(1.0..=1024.).contains(&t.size)
            || t.text.len() > 65536
            || !t.pitch.is_finite()
        {
            return Err("text bounds".into());
        }
        let id = self.font(&t.font)?;
        if let Some(glyph) = self
            .atlas
            .as_deref()
            .and_then(|cache| cache.find(t))
            .cloned()
        {
            // As on the native path, a glyph hit does not bypass font selection.
            self.face_bytes(id)?;
            let height = t.size + t.outline * 2. + t.shadow.map_or(0., |s| s.1);
            return Ok(Raster {
                image: glyph.bitmap,
                region: Rect {
                    x: glyph.bearing[0],
                    y: glyph.bearing[1],
                    width: glyph.crop.width,
                    height: glyph.crop.height,
                },
                crop: Some(glyph.crop),
                advance: if t.vertical {
                    (t.size, height)
                } else {
                    (glyph.advance, t.size)
                },
            });
        }
        let key = Key::new(id, t);
        if let Some(rendered) = self.cache.get(&key) {
            return Ok(rendered.clone());
        }
        let main_bytes = self.face_bytes(id)?;
        let main = Face::parse(&main_bytes, 0).map_err(|_| "cannot parse font")?;
        let fallback =
            if !t.font.is_empty() && t.text.chars().any(|c| main.glyph_index(c).is_none()) {
                self.font("")
                    .ok()
                    .filter(|&alt| alt != id)
                    .and_then(|alt| self.face_bytes(alt).ok())
            } else {
                None
            };
        let backup = fallback.as_ref().and_then(|data| Face::parse(data, 0).ok());
        let run = raster_run(&main, backup.as_ref(), &key)?;
        self.cache
            .insert(key, run.clone(), run.image.rgba.len() + t.text.len() + 96);
        Ok(run)
    }
    pub fn names(&self) -> Vec<String> {
        let mut names = self
            .candidates
            .iter()
            .map(PathBuf::from)
            .chain(self.platform.iter().cloned())
            .filter_map(|p| p.file_stem()?.to_str().map(str::to_owned))
            .collect::<Vec<_>>();
        names.sort();
        names.dedup();
        names
    }
    pub fn clear(&mut self) {
        self.fonts.clear();
        self.cache.clear()
    }
}

/// Keep the integer rounding points of a cell-height request. The advance
/// is in whole pixels, but outline coordinates still use the fractional em.
#[derive(Clone, Copy)]
struct Cell {
    scale_26_6: i64,
    ppem: i64,
    baseline: f32,
}

impl Cell {
    fn new(units: u16, ascender: i16, descender: i16, height: f32) -> Result<Self> {
        let span = i64::from(ascender) - i64::from(descender);
        if span <= 0 || units == 0 {
            return Err("invalid font cell metrics".into());
        }
        let size = (height * 64.).round() as i64;
        let factor = (size * 65536 + span / 2) / span;
        let em = i64::from(units);
        let ppem = (((em * factor + 32768) >> 16) + 32) >> 6;
        if ppem > 65535 {
            return Err("font cell scale out of range".into());
        }
        Ok(Self {
            scale_26_6: factor,
            ppem,
            baseline: (ppem * i64::from(ascender) / em) as f32,
        })
    }

    fn for_face(face: &Face<'_>, height: f32) -> Result<Self> {
        Self::new(
            face.units_per_em(),
            face.ascender(),
            face.descender(),
            height,
        )
    }

    fn scale(self) -> f32 {
        self.scale_26_6 as f32 / 4194304.
    }
    fn advance(self, units: u16) -> f32 {
        ((i64::from(units) * self.scale_26_6 + 32768) >> 22) as f32
    }
}

/// A square maximum filter is separable. No cross-row wrap and no samples
/// from another glyph, even when the outline is wider than the ink.
fn outline_coverage(mask: &[u8], w: usize, radius: usize) -> Result<Vec<u8>> {
    let h = mask.len() / w;
    if mask.len() * (2 * radius + 1) > 32 << 20 {
        return Err("text outline work limit".into());
    }
    let mut horizontal = vec![0; mask.len()];
    for (source, row) in mask.chunks_exact(w).zip(horizontal.chunks_exact_mut(w)) {
        for (x, coverage) in row.iter_mut().enumerate() {
            let range = x.saturating_sub(radius)..w.min(x + radius + 1);
            *coverage = source[range].iter().copied().max().unwrap_or(0);
        }
    }
    let mut result = vec![0; mask.len()];
    for (y, row) in result.chunks_exact_mut(w).enumerate() {
        let range = y.saturating_sub(radius) * w..h.min(y + radius + 1) * w;
        for near in horizontal[range].chunks_exact(w) {
            for (out, src) in row.iter_mut().zip(near) {
                *out = (*out).max(*src);
            }
        }
    }
    Ok(result)
}

// Bounds include the origin. An edge outside this range already exceeds
// the run budget, even before adding outline, bold or shadow padding.
fn glyph_edge(edge: f32) -> Result<i32> {
    if !(-65536.0..=65536.0).contains(&edge) {
        return Err("glyph edge outside surface budget".into());
    }
    Ok(edge as i32)
}

fn raster_run(main: &Face<'_>, backup: Option<&Face<'_>>, key: &Key) -> Result<Raster> {
    let size = f32::from_bits(key.size);
    let pitch = f32::from_bits(key.pitch);
    let slant = if key.italic { 0.207 } else { 0. };
    let main_cell = Cell::for_face(main, size)?;
    let alternate = backup.map(|f| Cell::for_face(f, size)).transpose()?;
    let bold = if key.bold {
        (main_cell.ppem / 24).max(1) as i32
    } else {
        0
    };
    let edge = key.outline as i32;
    let (sx, sy, _) = key.shadow.unwrap_or_default();
    let horizontal = (2 * edge + sx.abs()) as f32;
    let vertical = (2 * edge + sy.abs()) as f32;
    let mut letters = Vec::new();
    let mut cursor: f32 = 0.;
    let mut cross = size;
    let (mut left, mut top, mut right, mut bottom) = (0i32, 0i32, 1i32, 1i32);
    for c in key.text.chars() {
        let (face, cell, idx) = if let Some(idx) = main.glyph_index(c) {
            (main, main_cell, idx)
        } else if let Some(other) = backup
            .zip(alternate)
            .and_then(|(f, m)| Some((f, m, f.glyph_index(c)?)))
        {
            other
        } else {
            (main, main_cell, ttf_parser::GlyphId(0))
        };
        let scale = cell.scale();
        let width = (face
            .glyph_hor_advance(idx)
            .map_or(size, |n| cell.advance(n))
            + bold as f32
            + horizontal)
            .max(1.);
        let baseline = cell.baseline;
        let (x, y) = if key.vertical {
            (0., cursor)
        } else {
            (cursor, 0.)
        };
        if let Some(b) = face.glyph_bounding_box(idx) {
            let x0 = x + (b.x_min as f32 + slant * b.y_min as f32) * scale;
            let x1 = x + (b.x_max as f32 + slant * b.y_max as f32) * scale;
            left = left.min(glyph_edge(x0.floor())? - 1);
            right = right.max(glyph_edge(x1.ceil())? + 1 + bold);
            top = top.min(glyph_edge((y + baseline - b.y_max as f32 * scale).floor())? - 1);
            bottom = bottom.max(glyph_edge((y + baseline - b.y_min as f32 * scale).ceil())? + 1);
            letters.push((face, idx, x, y + baseline, scale));
        }
        cursor += if key.vertical { size + vertical } else { width };
        cursor += pitch;
        if !cursor.is_finite() || cursor.abs() > 16384. {
            return Err("glyph run width".into());
        }
        cross = if key.vertical { cross.max(width) } else { size };
    }
    let advance = if key.text.is_empty() {
        0.
    } else {
        (cursor - pitch).max(0.)
    };
    let advance = if key.vertical {
        (cross, advance)
    } else {
        (advance, cross)
    };
    left -= edge + (-sx).max(0);
    right += edge + sx.max(0);
    top -= edge + (-sy).max(0);
    bottom += edge + sy.max(0);
    let (w, h) = ((right - left) as u32, (bottom - top) as u32);
    let len = length(w, h)?;
    if len > 32 << 20 {
        return Err("text run surface limit".into());
    }
    let mut raw = Rasterizer::new(w as usize, h as usize);
    for (face, id, x, baseline, scale) in letters {
        let mut pen = Pen {
            out: &mut raw,
            at: point(0., 0.),
            first: point(0., 0.),
            scale,
            slant,
            left: left as f32 - x,
            baseline: baseline - top as f32,
        };
        face.outline_glyph(id, &mut pen);
    }
    let mut mask = vec![0; len / 4];
    raw.for_each_pixel(|i, a| mask[i] = (a.min(1.) * 255.).round() as u8);
    if bold > 0 {
        let n = bold as usize;
        for row in mask.chunks_exact_mut(w as usize) {
            for i in (1..row.len()).rev() {
                row[i] = *row[i.saturating_sub(n)..=i].iter().max().unwrap()
            }
        }
    }
    let mut rgba = blank(len);
    let dest = Arc::get_mut(&mut rgba).unwrap();
    let mut coat = |alpha: &[u8], dx: i32, dy: i32, color: u32| {
        let rgb = [(color >> 16) as u8, (color >> 8) as u8, color as u8];
        for (i, &a) in alpha.iter().enumerate() {
            if a == 0 {
                continue;
            }
            let x = i as i32 % w as i32 + dx;
            let y = i as i32 / w as i32 + dy;
            if x < 0 || x >= w as i32 || y < 0 || y >= h as i32 {
                continue;
            }
            let j = 4 * (y as usize * w as usize + x as usize);
            let pixel = &mut dest[j..j + 4];
            let a = a as u32;
            let keep = (255 - a) * pixel[3] as u32;
            let total = a * 255 + keep;
            for k in 0..3 {
                pixel[k] =
                    ((rgb[k] as u32 * a * 255 + pixel[k] as u32 * keep + total / 2) / total) as u8;
            }
            pixel[3] = ((total + 127) / 255) as u8;
        }
    };
    let outline = (edge > 0)
        .then(|| outline_coverage(&mask, w as usize, edge as usize))
        .transpose()?;
    if let Some((x, y, col)) = key.shadow {
        coat(outline.as_deref().unwrap_or(&mask), x, y, col);
    }
    if let Some(mut outline) = outline {
        for (out, &ink) in outline.iter_mut().zip(&mask) {
            if ink != 0 {
                *out = 255;
            }
        }
        coat(&outline, 0, 0, key.edge);
    }
    coat(&mask, 0, 0, key.color);
    Ok(Raster {
        crop: None,
        image: Arc::new(Bitmap {
            width: w,
            height: h,
            rgba,
        }),
        region: Rect {
            // The expanded surface keeps the undecorated glyph bearing.
            x: (left + edge) as f32,
            y: (top + edge) as f32,
            width: w as f32,
            height: h as f32,
        },
        advance,
    })
}

#[cfg(test)]
#[path = "font_restore_tests.rs"]
mod font_restore_tests;

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn empty_run_never_charges_a_negative_gap() {
        let mount =
            Arc::new(Resources::from_memory([("font/minimal.ttf", fixture_face())]).unwrap());
        let mut fonts = Fonts::new(mount, None);
        fonts.platform = None;
        for vertical in [false, true] {
            let text = Text {
                text: String::new(),
                font: "minimal".into(),
                pitch: -11.,
                vertical,
                ..Text::default()
            };
            let a = fonts.raster(&text).unwrap().advance;
            assert_eq!(if vertical { a.1 } else { a.0 }, 0.);
        }
    }

    #[test]
    fn reject_extreme_ink_bounds_before_padding() {
        for value in [
            f32::NEG_INFINITY,
            f32::NAN,
            f32::INFINITY,
            i32::MAX as f32,
            i32::MIN as f32,
        ] {
            assert!(glyph_edge(value).is_err());
        }
        assert_eq!(glyph_edge(-16000.).unwrap(), -16000);
        assert_eq!(glyph_edge(16000.).unwrap(), 16000);
    }

    // Minimal sfnt with one glyph, no external files or platform fonts.
    pub(super) fn fixture_face() -> Vec<u8> {
        let mut sfnt = vec![0u8; 160];
        sfnt[..6].copy_from_slice(&[0, 1, 0, 0, 0, 3]);
        for (table, tag, at, len) in [
            (12, b"head", 60u32, 54u32),
            (28, b"hhea", 116, 36),
            (44, b"maxp", 152, 6),
        ] {
            sfnt[table..table + 4].copy_from_slice(tag);
            sfnt[table + 8..table + 12].copy_from_slice(&at.to_be_bytes());
            sfnt[table + 12..table + 16].copy_from_slice(&len.to_be_bytes());
        }
        sfnt[78..80].copy_from_slice(&1000u16.to_be_bytes());
        sfnt[120..122].copy_from_slice(&800i16.to_be_bytes());
        sfnt[122..124].copy_from_slice(&(-200i16).to_be_bytes());
        sfnt[152..158].copy_from_slice(&[0, 1, 0, 0, 0, 1]);
        sfnt
    }

    #[test]
    fn evicted_fonts_keep_their_identity_and_cached_runs_need_no_reload() {
        let files = (0..=MAX_FACES).map(|i| (format!("font/f{i:02}.ttf"), fixture_face()));
        let mount = Arc::new(Resources::from_memory(files).unwrap());
        let mut f = Fonts::new(mount, None);
        f.platform = None;
        let mut run = Text {
            text: "x".into(),
            font: "F00".into(),
            ..Text::default()
        };
        let first = f.raster(&run).unwrap();
        let first_id = f.font("font/f00.ttf").unwrap();
        assert_eq!(first_id, f.font("f00.TTF").unwrap());
        for i in 1..=MAX_FACES {
            let id = f.font(&format!("f{i:02}")).unwrap();
            f.face_bytes(id).unwrap();
        }
        assert!(!f.fonts.contains(&first_id));
        let cached = f.raster(&run).unwrap();
        assert!(Arc::ptr_eq(&first.image, &cached.image));
        assert!(!f.fonts.contains(&first_id));
        run.font = format!("f{MAX_FACES:02}");
        assert!(!Arc::ptr_eq(&first.image, &f.raster(&run).unwrap().image));
        run.font = "f00".into();
        run.size += 2.;
        f.raster(&run).unwrap();
        assert!(f.fonts.contains(&first_id));
        assert_eq!(f.fonts.used(), MAX_FACES * fixture_face().len());
        f.clear();
        assert_eq!((f.fonts.used(), f.cache.used()), (0, 0));
        assert_eq!(f.font("f00").unwrap(), first_id);
    }

    #[test]
    fn font_budget_evicts_cold_faces_but_not_a_live_primary() {
        let mut f = Fonts::new(Arc::new(Resources::default()), None);
        // Charge full-size entries without allocating 120 MiB in the test.
        let primary = Arc::new(fixture_face());
        f.fonts
            .insert(FontId::Resource(0), primary.clone(), 40 << 20);
        for i in [1, 2] {
            f.fonts
                .insert(FontId::Resource(i), Arc::new(fixture_face()), 40 << 20);
        }
        assert!(f.make_room(0).is_err());
        assert!(f.make_room(MAX_FONT_BYTES as u64 + 1).is_err());
        assert_eq!(f.fonts.used(), 120 << 20);
        f.make_room(32 << 20).unwrap();
        assert!(f.fonts.contains(&FontId::Resource(0)));
        assert!(!f.fonts.contains(&FontId::Resource(1)));
        assert!(f.fonts.contains(&FontId::Resource(2)));
        assert_eq!(f.fonts.used(), 80 << 20);
        f.fonts
            .insert(FontId::Platform, Arc::new(fixture_face()), 32 << 20);
        assert!(f.fonts.used() <= FONT_BUDGET);
        assert!(Face::parse(&primary, 0).is_ok());
    }

    #[test]
    fn invalid_face_does_not_publish_or_poison_a_valid_alias() {
        let mount =
            Resources::from_memory([("a.ttf", fixture_face()), ("b.ttf", vec![0; 160])]).unwrap();
        let mut f = Fonts::new(Arc::new(mount), None);
        let id = f.font("a").unwrap();
        let live = f.face_bytes(id).unwrap();
        let bad = f.font("b").unwrap();
        assert!(f.face_bytes(bad).is_err());
        assert!(!f.fonts.contains(&bad));
        assert!(Arc::ptr_eq(&live, &f.face_bytes(id).unwrap()));
        assert_eq!(f.fonts.used(), live.len());
    }

    #[test]
    fn cell_height_uses_face_span_and_integer_baseline() {
        let cell = Cell::new(1000, 1160, -288, 50.).unwrap();
        assert_eq!(
            (cell.ppem, cell.baseline, cell.advance(1000)),
            (35, 40., 34.)
        );
        assert_eq!(cell.advance(575), 19.);
        let em = Cell::new(2048, 1536, -512, 18.).unwrap();
        assert_eq!(em.advance(1024), 9.);
        assert!(Cell::new(1000, 300, 300, 25.).is_err());
    }
    #[test]
    fn square_outline_does_not_wrap_rows() {
        let mut mask = [0u8; 12];
        mask[3] = 121;
        mask[8] = 52;
        assert_eq!(
            outline_coverage(&mask, 4, 1).unwrap(),
            [0, 0, 121, 121, 52, 52, 121, 121, 52, 52, 0, 0]
        );
        assert_eq!(outline_coverage(&mask, 4, 5).unwrap(), [121; 12]);
    }
}
