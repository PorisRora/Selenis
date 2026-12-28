// SPDX-License-Identifier: GPL-3.0-or-later
use crate::{invalid, lossless_text, require};
use std::{collections::BTreeMap, io::Result};

/// Exact spelling first. Mount checks and drawing must resolve the same images.
pub const SURFACE_SUFFIXES: [&str; 7] = ["", ".png", ".PNG", ".jpg", ".jpeg", ".JPG", ".JPEG"];

const SIGNATURE: &[u8] = b"\x89PNG\r\n\x1a\n";
const MAX_PNG: usize = 8 << 20;
fn crc(data: &[u8]) -> u32 {
    let mut checksum = flate2::Crc::new();
    checksum.update(data);
    checksum.sum()
}
fn be32(bytes: &[u8]) -> Result<u32> {
    Ok(u32::from_be_bytes(
        bytes.try_into().map_err(|_| invalid("invalid PNG word"))?,
    ))
}
/// Inspect tEXt only. Bytes inside the image payload and compressed text are
/// never inflated. A CRC error in any chunk invalidates the complete result.
pub fn read_png_comments(bytes: &[u8]) -> Result<BTreeMap<String, String>> {
    require(
        bytes.starts_with(SIGNATURE) && bytes.len() <= MAX_PNG,
        "invalid PNG signature or extent",
    )?;
    let mut out = BTreeMap::new();
    let mut remaining = &bytes[SIGNATURE.len()..];
    let mut image = false;
    let (mut count, mut text_len) = (0, 0);
    for i in 0..4096 {
        require(remaining.len() >= 12, "missing PNG chunk")?;
        let len = be32(&remaining[..4])? as usize;
        require(len <= remaining.len() - 12, "truncated PNG chunk")?;
        let kind = &remaining[4..8];
        let data = &remaining[8..len + 8];
        require(
            crc(&remaining[4..len + 8]) == be32(&remaining[len + 8..len + 12])?,
            "PNG CRC mismatch",
        )?;
        remaining = &remaining[len + 12..];
        require(
            (i == 0) == (kind == b"IHDR"),
            "PNG requires a single leading IHDR",
        )?;
        match kind {
            b"IHDR" => {
                require(
                    len == 13
                        && be32(&data[..4])? > 0
                        && be32(&data[4..8])? > 0
                        && data[10] == 0
                        && data[11] == 0
                        && data[12] <= 1,
                    "invalid PNG image header",
                )?;
                require(
                    match data[9] {
                        0 => matches!(data[8], 1 | 2 | 4 | 8 | 16),
                        2 | 4 | 6 => matches!(data[8], 8 | 16),
                        3 => matches!(data[8], 1 | 2 | 4 | 8),
                        _ => false,
                    },
                    "invalid PNG color type or depth",
                )?;
            }
            b"IDAT" => image = true,
            b"tEXt" => {
                count += 1;
                text_len += len;
                require(
                    count <= 128 && text_len <= 64 << 10,
                    "too many PNG comments",
                )?;
                let split = data
                    .iter()
                    .position(|&v| v == 0)
                    .ok_or_else(|| invalid("missing PNG comment separator"))?;
                require(
                    (1..=79).contains(&split) && len - split - 1 <= 16 << 10,
                    "invalid PNG comment length",
                )?;
                out.insert(
                    lossless_text(&data[..split]),
                    lossless_text(crate::c_prefix(&data[split + 1..])),
                );
            }
            b"IEND" => {
                require(image && remaining.is_empty() && len == 0, "invalid PNG end")?;
                return Ok(out);
            }
            _ => {}
        }
    }
    Err(invalid("PNG chunk count exceeded"))
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum AlphaMode {
    Associated,
    Straight,
    Rgbx,
}
fn size(width: u32, height: u32) -> Result<usize> {
    require(
        (1..=8192).contains(&width)
            && (1..=8192).contains(&height)
            && u64::from(width) * u64::from(height) <= 16 << 20,
        "invalid frame dimensions",
    )?;
    Ok(width as usize * height as usize * 4)
}
fn check(rgba: &[u8], width: u32, height: u32, alpha: AlphaMode) -> Result<()> {
    require(rgba.len() == size(width, height)?, "invalid RGBA storage")?;
    if alpha == AlphaMode::Associated {
        require(
            rgba.as_chunks::<4>()
                .0
                .iter()
                .all(|p| p[3] == 0 || p[..3].iter().all(|&c| c <= p[3])),
            "source color is not associated with alpha",
        )?;
    }
    Ok(())
}
fn straight(pixel: &[u8], mode: AlphaMode) -> [u8; 4] {
    let alpha = if mode == AlphaMode::Rgbx {
        255
    } else {
        pixel[3]
    };
    if alpha == 0 {
        return [0; 4];
    }
    let component = |v: u8| {
        if mode == AlphaMode::Associated && alpha != 255 {
            ((u32::from(v) * 255 + u32::from(alpha) / 2) / u32::from(alpha)) as u8
        } else {
            v
        }
    };
    [
        component(pixel[0]),
        component(pixel[1]),
        component(pixel[2]),
        alpha,
    ]
}
pub fn slot_thumbnail(
    rgba: &[u8],
    src_width: u32,
    src_height: u32,
    width: u32,
    height: u32,
    alpha: AlphaMode,
) -> Result<Vec<u8>> {
    check(rgba, src_width, src_height, alpha)?;
    let mut out = Vec::with_capacity(size(width, height)?);
    let src = |at: u32, to: u32, from: u32| (2 * at + 1) * from / (2 * to);
    for y in 0..height {
        let row = src(y, height, src_height) * src_width;
        for x in 0..width {
            let offset = (row + src(x, width, src_width)) as usize * 4;
            out.extend_from_slice(&straight(&rgba[offset..offset + 4], alpha));
        }
    }
    Ok(out)
}

/// Use integer bilinear weights only when every tap of the original
/// center-sampling formula is exactly representable in 1/256 units. Both
/// passes then fit in u32 and the single final rounding matches the f64 path.
fn exact_thumbnail(
    pixels: &[u8],
    (sw, sh): (u32, u32),
    (w, h): (u32, u32),
    mode: AlphaMode,
    capacity: usize,
) -> Vec<u8> {
    fn axis(i: u32, src: u32, out: u32) -> (usize, usize, u32) {
        let scaled = ((2 * i + 1) * (128 * src / out))
            .saturating_sub(128)
            .min((src - 1) * 256);
        let base = scaled >> 8;
        (
            base as usize,
            (base + 1).min(src - 1) as usize,
            scaled & 255,
        )
    }
    let cols: Vec<_> = (0..w).map(|x| axis(x, sw, w)).collect();
    let src = pixels.as_chunks::<4>().0;
    let mut dst = Vec::with_capacity(capacity);
    for row in 0..h {
        let (a, b, fy) = axis(row, sh, h);
        let start = a * sw as usize;
        let stop = b * sw as usize;
        let upper = &src[start..start + sw as usize];
        let lower = &src[stop..stop + sw as usize];
        for &(left, right, fx) in &cols {
            let ul = straight(&upper[left], mode);
            let ur = straight(&upper[right], mode);
            let bl = straight(&lower[left], mode);
            let br = straight(&lower[right], mode);
            let mut rgba = [0; 4];
            for i in 0..4 {
                let p = u32::from(ul[i]) * (256 - fx) + u32::from(ur[i]) * fx;
                let q = u32::from(bl[i]) * (256 - fx) + u32::from(br[i]) * fx;
                rgba[i] = ((p * (256 - fy) + q * fy + 32768) >> 16) as u8;
            }
            dst.extend_from_slice(&rgba);
        }
    }
    dst
}

/// Bilinear pixel-center sampling after unassociation. Negative anchors
/// request transparent padding, matching the host capture convention.
pub fn screenshot_image(
    rgba: &[u8],
    source: (u32, u32),
    anchor: (f32, f32),
    output: (u32, u32),
    alpha: AlphaMode,
) -> Result<Vec<u8>> {
    let (sw, sh) = source;
    let (w, h) = output;
    let (ax, ay) = anchor;
    check(rgba, sw, sh, alpha)?;
    let capacity = size(w, h)?;
    if (ax, ay) == (0., 0.) && (128 * sw).is_multiple_of(w) && (128 * sh).is_multiple_of(h) {
        return Ok(exact_thumbnail(rgba, source, output, alpha, capacity));
    }
    floating_thumbnail(rgba, source, anchor, output, alpha, capacity)
}

fn floating_thumbnail(
    rgba: &[u8],
    (sw, sh): (u32, u32),
    (ax, ay): (f32, f32),
    (w, h): (u32, u32),
    alpha: AlphaMode,
    capacity: usize,
) -> Result<Vec<u8>> {
    let rw = (-2f32).mul_add(ax, sw as f32);
    let rh = (-2f32).mul_add(ay, sh as f32);
    require(
        (1.0..=8192.).contains(&rw) && (1.0..=8192.).contains(&rh),
        "invalid capture region",
    )?;
    let padded = ax < 0. || ay < 0.;
    let tap = |i: u32, dst: u32, origin: f32, extent: f32, src: u32| {
        let (start, span, bound) = if padded {
            (0., extent.ceil(), extent.ceil() as i32)
        } else {
            (origin, extent, src as i32)
        };
        let center =
            f64::from(start) + (f64::from(i) + 0.5) * f64::from(span) / f64::from(dst) - 0.5;
        let at = center.floor() as i32;
        let offset = if padded { origin.floor() as i32 } else { 0 };
        (
            at.clamp(0, bound - 1) + offset,
            (at + 1).clamp(0, bound - 1) + offset,
            center - center.floor(),
        )
    };
    let fetch = |x: i32, y: i32| {
        if x < 0 || y < 0 || x >= sw as i32 || y >= sh as i32 {
            return [0; 4];
        }
        let start = (y as usize * sw as usize + x as usize) * 4;
        straight(&rgba[start..start + 4], alpha)
    };
    let mut out = Vec::with_capacity(capacity);
    let columns: Vec<_> = (0..w).map(|x| tap(x, w, ax, rw, sw)).collect();
    for y in 0..h {
        let (y0, y1, fy) = tap(y, h, ay, rh, sh);
        for &(x0, x1, fx) in &columns {
            let (tl, tr, bl, br) = (fetch(x0, y0), fetch(x1, y0), fetch(x0, y1), fetch(x1, y1));
            for c in 0..4 {
                let top = f64::from(tl[c]) * (1. - fx) + f64::from(tr[c]) * fx;
                let bottom = f64::from(bl[c]) * (1. - fx) + f64::from(br[c]) * fx;
                out.push((top * (1. - fy) + bottom * fy).round() as u8);
            }
        }
    }
    Ok(out)
}
fn chunk_end(out: &mut Vec<u8>, begin: usize) {
    let sum = crc(&out[begin..]);
    out.extend_from_slice(&sum.to_be_bytes());
}
/// Deterministic RGBA8 PNG, filter 0 and RFC1951 stored blocks. Rows feed
/// the final IDAT directly, with no second full-frame allocation.
pub fn encode_slot_png(rgba: &[u8], width: u32, height: u32) -> Result<Vec<u8>> {
    encode_slot_png_bounded(rgba, width, height, MAX_PNG)
}
pub fn encode_slot_png_bounded(
    rgba: &[u8],
    width: u32,
    height: u32,
    limit: usize,
) -> Result<Vec<u8>> {
    check(rgba, width, height, AlphaMode::Straight)?;
    let row = width as usize * 4 + 1;
    let raw = row * height as usize;
    let zlib_len = raw + raw.div_ceil(65535) * 5 + 6;
    require(zlib_len + 57 <= limit, "slot PNG exceeds output limit")?;
    let mut out = Vec::with_capacity(zlib_len + 57);
    out.extend_from_slice(SIGNATURE);
    out.extend_from_slice(&13u32.to_be_bytes());
    let start = out.len();
    out.extend_from_slice(b"IHDR");
    out.extend_from_slice(&width.to_be_bytes());
    out.extend_from_slice(&height.to_be_bytes());
    out.extend_from_slice(&[8, 6, 0, 0, 0]);
    chunk_end(&mut out, start);
    out.extend_from_slice(&(zlib_len as u32).to_be_bytes());
    let start = out.len();
    out.extend_from_slice(b"IDAT\x78\x01");
    let (mut a, mut b) = (1u32, 0u32);
    let mut at = 0;
    while at < raw {
        let end = (at + 65535).min(raw);
        let len = (end - at) as u16;
        out.push(u8::from(end == raw));
        out.extend_from_slice(&len.to_le_bytes());
        out.extend_from_slice(&(!len).to_le_bytes());
        let block = out.len();
        while at < end {
            let x = at % row;
            if x == 0 {
                out.push(0);
                at += 1;
            } else {
                let n = (end - at).min(row - x);
                let i = at - at / row - 1;
                out.extend_from_slice(&rgba[i..i + n]);
                at += n;
            }
        }
        for group in out[block..].chunks(5552) {
            for &v in group {
                a += u32::from(v);
                b += a;
            }
            a %= 65521;
            b %= 65521;
        }
    }
    out.extend_from_slice(&((b << 16) | a).to_be_bytes());
    chunk_end(&mut out, start);
    out.extend_from_slice(&0u32.to_be_bytes());
    let start = out.len();
    out.extend_from_slice(b"IEND");
    chunk_end(&mut out, start);
    Ok(out)
}

#[cfg(test)]
mod resampling {
    use super::*;
    #[test]
    fn dyadic_weights_and_cropped_edges_match_straight_bilinear() {
        for (sw, sh, w, h) in [
            (1, 1, 4, 8),
            (2, 4, 1, 1),
            (16, 4, 8, 8),
            (3, 5, 8, 16),
            (24, 12, 4, 3),
            (48, 27, 12, 8),
            (128, 96, 32, 24),
            (17, 13, 16, 32),
            (131, 73, 40, 13),
        ] {
            let mut data: Vec<u8> = (0..4 * sw * sh)
                .map(|i| ((i * 17 + i / 11) % 256) as u8)
                .collect();
            data[3] = 0;
            for mode in [AlphaMode::Straight, AlphaMode::Rgbx, AlphaMode::Associated] {
                if mode == AlphaMode::Associated {
                    for p in data.as_chunks_mut::<4>().0 {
                        let a = p[3];
                        for c in &mut p[..3] {
                            *c = (*c).min(a);
                        }
                    }
                }
                for offset in [(0., 0.), (-0.25, -1.), (0.5, 0.)] {
                    if offset.0 > 0. && sw == 1 {
                        continue;
                    }
                    let old = floating_thumbnail(
                        &data,
                        (sw, sh),
                        offset,
                        (w, h),
                        mode,
                        size(w, h).unwrap(),
                    )
                    .unwrap();
                    let got = screenshot_image(&data, (sw, sh), offset, (w, h), mode).unwrap();
                    assert_eq!(got, old, "{sw}x{sh} to {w}x{h} at {offset:?}, {mode:?}");
                }
            }
        }
    }
}
