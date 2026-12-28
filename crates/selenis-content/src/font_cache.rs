// SPDX-License-Identifier: GPL-3.0-or-later
//! Bounded mode-0 index used by the native font atlas loader.
//! Records are sequential. Named directory entries are checked, never followed.
use crate::{invalid, require, wire::Reader};
use std::{collections::BTreeSet, io::Result};

pub const MAX_FONT_INDEX: usize = 8 << 20;
pub const MAX_FONT_RECORDS: usize = 16384;
pub const MAX_FONT_ATLASES: usize = 64;
pub const MAX_ATLAS_PIXELS: usize = (128 << 20) / 4;

#[derive(Debug)]
pub struct FontRecord<'a> {
    pub face: &'a [u8],
    pub words: [u32; 8],
    pub atlas: usize,
    pub bearing: [f32; 2],
    pub advance: f32,
    /// x, y, width, height. The input has inclusive right and bottom edges.
    pub crop: [u32; 4],
}

fn directory(bytes: &[u8], size: usize) -> Result<()> {
    let mut cursor = Reader::new(bytes);
    let frames = cursor.count(16384, 8)?;
    let mut remaining = 65536;
    let mut seen = BTreeSet::new();
    for i in 0..frames {
        let position = cursor.u32()? as usize;
        require(
            position < size && (i != 0 || position == 0) && seen.insert(position),
            "invalid font index frame",
        )?;
        let fields = cursor.count(remaining, 8)?;
        remaining -= fields;
        let mut ids = BTreeSet::new();
        for _ in 0..fields {
            let id = cursor.u32()?;
            let offset = cursor.u32()? as usize;
            require(offset < size && ids.insert(id), "invalid font index field")?;
        }
    }
    cursor.finish()
}

fn metric(cursor: &mut Reader<'_>) -> Result<f32> {
    let v = f32::from_bits(cursor.u32()?);
    require(
        v.is_finite() && v.abs() <= 1_000_000.,
        "invalid atlas metric",
    )?;
    Ok(v)
}

fn coordinate(cursor: &mut Reader<'_>) -> Result<u32> {
    let v = metric(cursor)?;
    require(v >= 0. && v.fract() == 0., "invalid atlas coordinate")?;
    Ok(v as u32)
}

pub fn decode_font_cache_index(data: &[u8]) -> Result<Vec<FontRecord<'_>>> {
    require(
        (12..=MAX_FONT_INDEX).contains(&data.len()),
        "font index length",
    )?;
    let end = data.len() - 4;
    let start = Reader::new(&data[end..]).u32()? as usize;
    require(
        (4..=end - 4).contains(&start),
        "font index directory offset",
    )?;
    directory(&data[start..end], start)?;
    let mut cursor = Reader::new(&data[..start]);
    let count = cursor.count(MAX_FONT_RECORDS, 68)?;
    let mut entries = Vec::with_capacity(count);
    for _ in 0..count {
        let face = cursor.blob(4096)?;
        let mut words = [0; 8];
        for word in &mut words {
            *word = cursor.u32()?;
        }
        let atlas = usize::try_from(cursor.i32()?).map_err(|_| invalid("negative font atlas"))?;
        require(atlas < MAX_FONT_ATLASES, "font atlas index limit")?;
        let bearing = [metric(&mut cursor)?, metric(&mut cursor)?];
        let advance = metric(&mut cursor)?;
        let [x, y, r, b] = [
            coordinate(&mut cursor)?,
            coordinate(&mut cursor)?,
            coordinate(&mut cursor)?,
            coordinate(&mut cursor)?,
        ];
        require(r >= x && b >= y, "reversed font crop")?;
        entries.push(FontRecord {
            face,
            words,
            atlas,
            bearing,
            advance,
            crop: [x, y, r - x + 1, b - y + 1],
        });
    }
    cursor.finish()?;
    Ok(entries)
}

#[cfg(test)]
mod tests {
    use super::*;
    fn words(values: &[u32]) -> Vec<u8> {
        values.iter().flat_map(|x| x.to_le_bytes()).collect()
    }
    #[test]
    fn sequential_index_checks_payload_and_directory_before_use() {
        let mut bytes = words(&[1, 0, 14, 1, 1, 0xffffff, 0, 0, 3, 65, 0]);
        bytes.extend(
            [-1.5f32, 1., 4., 1., 0., 3., 1.]
                .into_iter()
                .flat_map(f32::to_le_bytes),
        );
        let offset = bytes.len() as u32;
        bytes.extend(words(&[1, 0, 1, 7, 4, offset]));
        let rec = decode_font_cache_index(&bytes).unwrap();
        assert_eq!(rec[0].bearing, [-1.5, 1.]);
        assert_eq!(rec[0].crop, [1, 0, 3, 2]);
        for len in 0..bytes.len() {
            assert!(decode_font_cache_index(&bytes[..len]).is_err());
        }
        for (pos, n) in [
            (0, 16385),
            (1, 4097),
            (10, u32::MAX),
            (11, f32::NAN.to_bits()),
            (14, 0.5f32.to_bits()),
            (15, (-1f32).to_bits()),
            (16, 0),
            (18, 16385),
            (19, 1),
            (20, 65537),
            (22, offset),
            (23, offset + 1),
        ] {
            let mut bad = bytes.clone();
            bad[pos * 4..pos * 4 + 4].copy_from_slice(&n.to_le_bytes());
            assert!(decode_font_cache_index(&bad).is_err(), "offset {pos}");
        }
        for invalid in [
            &[1, 1, 1, 7, 0][..],
            &[1, 0, 2, 12, 0, 12, 2],
            &[2, 0, 0, 0, 0],
            &[0, 8],
        ] {
            let mut raw = words(&[0]);
            raw.extend(words(invalid));
            raw.extend(words(&[4]));
            assert!(decode_font_cache_index(&raw).is_err());
        }
        assert!(decode_font_cache_index(&words(&[0, 0, 4]))
            .unwrap()
            .is_empty());
    }
}
