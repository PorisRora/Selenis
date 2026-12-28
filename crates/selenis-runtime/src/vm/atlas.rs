// SPDX-License-Identifier: GPL-3.0-or-later
//! Per-runtime restored glyphs. The index is independent of the TTF raster cache.
use super::{edit, read, Core, Runtime};
use crate::{error, Bitmap, Rect, Result, Text};
use selenis_content::{
    decode_font_cache_index, MAX_ATLAS_PIXELS, MAX_FONT_ATLASES, MAX_FONT_INDEX, MAX_FONT_RECORDS,
};
use std::{
    collections::{BTreeMap, BTreeSet},
    sync::Arc,
};

#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct FontCacheStats {
    pub glyphs: usize,
    pub atlases: usize,
    pub rgba_bytes: usize,
}
#[derive(Clone)]
pub struct RestoredGlyph {
    pub bitmap: Arc<Bitmap>,
    pub crop: Rect,
    pub bearing: [f32; 2],
    pub advance: f32,
}

type Glyphs = BTreeMap<String, BTreeMap<[u32; 8], RestoredGlyph>>;

#[derive(Default)]
pub struct FontAtlas {
    faces: Glyphs,
    stats: FontCacheStats,
}
impl FontAtlas {
    /// The font name and all eight properties identify a single character.
    /// A shaped run, an unsupported transform or a miss uses normal font lookup.
    pub fn find(&self, t: &Text) -> Option<&RestoredGlyph> {
        let face = self.faces.get(&t.font)?;
        let mut chars = t.text.chars();
        let c = chars.next()?;
        let (sx, sy, shade) = t.shadow.unwrap_or_default();
        if c == '\0'
            || chars.next().is_some()
            || sx != sy
            || [t.size, sx, t.outline]
                .iter()
                .any(|v| !(0.0..=1_000_000.0).contains(v) || v.fract() != 0.)
        {
            return None;
        }
        let flags = u32::from(t.bold) | (u32::from(t.italic) << 1);
        face.get(&[
            t.size as u32,
            sx as u32,
            t.outline as u32,
            t.color,
            shade,
            t.outline_color,
            flags,
            c as u32,
        ])
    }

    fn validate(faces: Glyphs) -> Result<Self> {
        let mut stats = FontCacheStats::default();
        let mut live = BTreeSet::new();
        for glyph in faces.values().flat_map(|m| m.values()) {
            stats.glyphs += 1;
            if stats.glyphs > MAX_FONT_RECORDS {
                return Err("font-cache glyph budget".into());
            }
            if live.insert(Arc::as_ptr(&glyph.bitmap)) {
                stats.atlases += 1;
                stats.rgba_bytes += glyph.bitmap.rgba.len();
                if stats.atlases > MAX_FONT_ATLASES || stats.rgba_bytes > 4 * MAX_ATLAS_PIXELS {
                    return Err("font-cache live atlas budget".into());
                }
            }
        }
        Ok(Self { faces, stats })
    }
}

fn dimensions(png: &[u8], remaining: usize) -> Result<(u32, u32, usize)> {
    if png.len() < 24 || !png.starts_with(b"\x89PNG\r\n\x1a\n\0\0\0\rIHDR") {
        return Err("invalid font atlas PNG".into());
    }
    let w = u32::from_be_bytes([png[16], png[17], png[18], png[19]]);
    let h = u32::from_be_bytes([png[20], png[21], png[22], png[23]]);
    if !(1..=8192).contains(&w) || !(1..=8192).contains(&h) || w as usize * h as usize > remaining {
        return Err("font-cache atlas pixel budget".into());
    }
    Ok((w, h, w as usize * h as usize))
}

impl Core {
    pub(crate) fn restore_fonts(&mut self, prefix: &str) -> Result<FontCacheStats> {
        if prefix.len() > 1024 || prefix.contains('\0') {
            return Err("invalid font cache prefix".into());
        }
        let name = self
            .resolve(&format!("{prefix}index.dat"))?
            .ok_or("no font-cache alias")?;
        let key = name
            .strip_suffix("index.dat")
            .ok_or("invalid font cache index key")?;
        let bytes = self
            .assets
            .read_bounded(&name, MAX_FONT_INDEX)
            .map_err(error)?
            .ok_or("font-cache index missing")?;
        let index = decode_font_cache_index(&bytes).map_err(error)?;
        // Resolve aliases once, then open consecutive atlases on the same mount.
        let mut bitmaps = Vec::new();
        let mut left = MAX_ATLAS_PIXELS;
        for i in 0..=MAX_FONT_ATLASES {
            let Some(stream) = self.assets.open(&format!("{key}{i}.png")).map_err(error)? else {
                break;
            };
            if i == MAX_FONT_ATLASES {
                return Err("font-cache atlas count limit".into());
            }
            let encoded = stream.read_all(128 << 20).map_err(error)?;
            let (width, height, pixels) = dimensions(&encoded, left)?;
            let bmp = self.host.decode_saved_png(&encoded)?;
            if (bmp.width, bmp.height) != (width, height) || bmp.rgba.len() != pixels * 4 {
                return Err("font-cache atlas extent mismatch".into());
            }
            left -= pixels;
            bitmaps.push(bmp);
        }

        let mut faces = self
            .font_atlas
            .as_ref()
            .map(|a| a.faces.clone())
            .unwrap_or_default();
        for row in index {
            let bitmap = bitmaps.get(row.atlas).ok_or("missing font atlas")?;
            let [x, y, w, h] = row.crop;
            if x + w > bitmap.width || y + h > bitmap.height {
                return Err("font crop outside atlas".into());
            }
            if row.face.contains(&0) {
                return Err("NUL in font cache face".into());
            }
            let face = self.charset.decode(row.face).map_err(error)?;
            let glyph = RestoredGlyph {
                bitmap: bitmap.clone(),
                crop: Rect {
                    x: x as f32,
                    y: y as f32,
                    width: w as f32,
                    height: h as f32,
                },
                bearing: row.bearing,
                advance: row.advance,
            };
            faces.entry(face).or_default().insert(row.words, glyph);
        }
        let book = Arc::new(FontAtlas::validate(faces)?);
        let stats = book.stats;
        self.host.install_font_atlas(Some(book.clone()))?;
        self.font_atlas = Some(book);
        Ok(stats)
    }
}

impl Runtime {
    /// Restore an atlas set from the same read-only aliases used by the script.
    pub fn restore_font_cache(&mut self, prefix: &str) -> Result<FontCacheStats> {
        edit(&self.lua, |c| c.restore_fonts(prefix))
    }
    pub fn font_cache_stats(&self) -> FontCacheStats {
        read(&self.lua, |c| {
            c.font_atlas
                .as_ref()
                .map_or_else(FontCacheStats::default, |v| v.stats)
        })
    }
}
