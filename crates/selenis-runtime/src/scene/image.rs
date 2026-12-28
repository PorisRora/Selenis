// SPDX-License-Identifier: GPL-3.0-or-later
use super::{canonical, Layer};
use crate::{error, vm::Core, Bitmap, Result, Source, Tag};
use std::sync::Arc;

pub(super) fn dimensions(w: u32, h: u32) -> Result<(u32, u32)> {
    if w == 0 || h == 0 || w > 8192 || h > 8192 || w as u64 * h as u64 > 64 << 20 {
        return Err(format!("invalid image dimensions {w} x {h}"));
    }
    Ok((w, h))
}

pub(super) fn validate(image: &Bitmap) -> Result<()> {
    let (w, h) = dimensions(image.width, image.height)?;
    if image.rgba.len() != (w * h * 4) as usize {
        return Err("inconsistent bitmap size".into());
    }
    Ok(())
}

pub(super) fn png_size(bytes: &[u8]) -> Option<(u32, u32)> {
    if bytes.starts_with(b"\x89PNG\r\n\x1a\n") && bytes.get(12..16)? == b"IHDR" {
        return Some((
            u32::from_be_bytes(bytes.get(16..20)?.try_into().ok()?),
            u32::from_be_bytes(bytes.get(20..24)?.try_into().ok()?),
        ));
    }
    None
}

fn header_size(bytes: &[u8]) -> Option<(u32, u32)> {
    if let Some(size) = png_size(bytes) {
        return Some(size);
    }
    if bytes.starts_with(b"\xff\xd8") {
        let mut rest = &bytes[2..];
        while rest.first() == Some(&0xff) {
            while rest.first() == Some(&0xff) {
                rest = &rest[1..];
            }
            let marker = *rest.first()?;
            rest = &rest[1..];
            if matches!(marker, 0x01 | 0xd0..=0xd8) {
                continue;
            }
            if matches!(marker, 0xda | 0xd9) {
                break;
            }
            let len = u16::from_be_bytes(rest.get(..2)?.try_into().ok()?) as usize;
            if len < 2 || len > rest.len() {
                break;
            }
            if matches!(marker,0xc0..=0xc3|0xc5..=0xc7|0xc9..=0xcb|0xcd..=0xcf) && len >= 7 {
                return Some((
                    u16::from_be_bytes([rest[5], rest[6]]) as u32,
                    u16::from_be_bytes([rest[3], rest[4]]) as u32,
                ));
            }
            rest = &rest[len..];
        }
    }
    None
}

pub(crate) fn image_size(c: &Core, file: &str) -> Result<Option<(u32, u32)>> {
    if let Some((w, h)) = c.host.image_size(file)? {
        return dimensions(w, h).map(Some);
    }
    let Some(bytes) = c.assets.read_bounded(file, 128 << 20).map_err(error)? else {
        return Ok(None);
    };
    let (w, h) = header_size(&bytes).ok_or_else(|| format!("unsupported image {file}"))?;
    dimensions(w, h).map(Some)
}

fn retryable_image_failure(error: &str) -> bool {
    error.starts_with("unsupported image ")
        || (error.starts_with("decode ")
            && !error.contains("budget")
            && !error.contains("too large"))
}

/// The concrete resource key must survive every stage. Looking up the right
/// dimensions but publishing the unsuffixed request would still render black.
pub(crate) struct ResolvedImage {
    pub path: String,
    pub width: u32,
    pub height: u32,
}
pub(crate) fn find_image(c: &Core, request: &str) -> Result<Option<ResolvedImage>> {
    let Some(base) = c.resolve(request)? else {
        return Ok(None);
    };
    surface(c, base)
}
/// 'base' has already been resolved against the alias map. An asynchronous
/// bind must use the alias as it existed when the command was enqueued.
pub(crate) fn surface(c: &Core, mut base: String) -> Result<Option<ResolvedImage>> {
    let original_size = base.len();
    let mut decode_error = None;
    for suffix in crate::SURFACE_SUFFIXES {
        base.truncate(original_size);
        if original_size + suffix.len() > 1024 {
            return Err("image path exceeds limit".into());
        }
        base.push_str(suffix);
        match image_size(c, &base) {
            Ok(Some((width, height))) => {
                return Ok(Some(ResolvedImage {
                    path: base,
                    width,
                    height,
                }))
            }
            Ok(None) => {}
            // The embedding returns decode failures separately from an absent
            // member. Never hide an I/O failure or a violated dimension budget.
            Err(err) if retryable_image_failure(&err) => {
                if decode_error.is_none() {
                    decode_error = Some(err);
                }
            }
            Err(err) => return Err(err),
        }
    }
    if let Some(err) = decode_error {
        Err(err)
    } else {
        Ok(None)
    }
}

pub(super) fn create(c: &Core, t: &Tag) -> Result<Layer> {
    if let Some(layer) = available_image(c, t)? {
        return Ok(layer);
    }
    let raw = t.field("file");
    let Some(key) = c.resolve(raw)? else {
        return Err(format!("lyc alias or file missing: {raw}"));
    };
    Err(format!(
        "lyc image unavailable: {raw} ({key}, exact and PNG/JPEG candidates)"
    ))
}

pub(crate) fn available_image(c: &Core, t: &Tag) -> Result<Option<Layer>> {
    let fallback = t.has("width") && t.has("height") && t.has("color");
    let file = t.field("file");
    let mut layer = None;
    if !file.is_empty() {
        match super::thumbnail::load(c, file) {
            Ok(loaded) => layer = loaded,
            Err(e) if fallback => c.host.log(1, &e),
            Err(e) => return Err(e),
        }
    }
    if layer.is_none() && !file.is_empty() {
        match find_image(c, file) {
            Ok(Some(image)) => {
                layer = Some(Layer::new(
                    Source::Image(image.path.into()),
                    image.width,
                    image.height,
                ))
            }
            Ok(None) => {}
            Err(e) if fallback && retryable_image_failure(&e) => c.host.log(1, &e),
            Err(e) => return Err(e),
        }
    }
    let mut layer = if let Some(layer) = layer {
        layer
    } else {
        if !fallback {
            return Ok(None);
        }
        let (w, h) = dimensions(t.num("width", 0) as u32, t.num("height", 0) as u32)?;
        let color = t.color("color", 0)?;
        let raw = t.field("color");
        let len = raw
            .strip_prefix("0x")
            .or_else(|| raw.strip_prefix("0X"))
            .unwrap_or(raw)
            .len();
        if !matches!(len, 6 | 8) {
            return Err("lyc requires RRGGBB or AARRGGBB".into());
        }
        let mut solid = Layer::new(Source::Solid(color & 0xffffff), w, h);
        if len == 8 {
            solid.source_alpha = (color >> 24) as f32 / 255.;
        }
        solid
    };
    if t.has("mask") {
        let mask = find_image(c, t.field("mask"))?.ok_or("missing mask image")?;
        if layer.width == mask.width as f32 && layer.height == mask.height as f32 {
            layer.mask = Some(mask.path.into());
        }
    }
    Ok(Some(layer))
}

fn pixels(c: &Core, layer: &Layer) -> Result<Arc<Bitmap>> {
    let out = match layer.source.as_ref() {
        Some(Source::Pixels(v) | Source::SavedImage(_, v)) => v.clone(),
        Some(Source::Image(path)) => c
            .host
            .image_pixels(path)?
            .ok_or("no pixels available for layer")?,
        Some(Source::Solid(color)) => {
            let (width, height) = dimensions(layer.width as u32, layer.height as u32)?;
            let pixel = [
                (color >> 16) as u8,
                (color >> 8) as u8,
                *color as u8,
                (layer.source_alpha * 255.) as u8,
            ];
            Arc::new(Bitmap {
                width,
                height,
                rgba: pixel.repeat((width * height) as usize).into(),
            })
        }
        _ => return Err("lyedit requires an ordinary surface".into()),
    };
    validate(&out)?;
    Ok(out)
}

fn blend(dst: &mut [u8], w: u32, h: u32, front: &Bitmap, left: i32, top: i32) {
    for y in 0..front.height {
        let dy = i64::from(y) + i64::from(top);
        if dy < 0 || dy >= i64::from(h) {
            continue;
        }
        for x in 0..front.width {
            let dx = i64::from(x) + i64::from(left);
            if dx < 0 || dx >= i64::from(w) {
                continue;
            }
            let idx = ((dy as u32 * w + dx as u32) * 4) as usize;
            let off = ((y * front.width + x) * 4) as usize;
            let src = &front.rgba[off..off + 4];
            let d = &mut dst[idx..idx + 4];
            let a = u32::from(src[3]);
            let old = (255 - a) * u32::from(d[3]);
            let den = a * 255 + old;
            if den == 0 {
                continue;
            }
            for k in 0..3 {
                d[k] =
                    ((a * 255 * u32::from(src[k]) + old * u32::from(d[k]) + den / 2) / den) as u8;
            }
            d[3] = ((den + 127) / 255) as u8;
        }
    }
}

pub(super) fn pixel_edit(c: &mut Core, t: &Tag) -> Result<()> {
    let id = canonical(t.field("id"))?;
    let Some(old) = c.game.scene.next.get(&id) else {
        return Ok(());
    };
    let image = pixels(c, old)?;
    let mut rgba = image.rgba.to_vec();
    let mode = t.field("mode");
    if mode == "blend" {
        let path = find_image(c, t.field("file"))?
            .ok_or("lyedit source missing")?
            .path;
        let src = c
            .host
            .image_pixels(&path)?
            .ok_or("lyedit source unavailable")?;
        validate(&src)?;
        blend(
            &mut rgba,
            image.width,
            image.height,
            &src,
            t.num("left", 0),
            t.num("top", 0),
        );
    } else {
        let [a, r, g, b] = t.color("color", 0)?.to_be_bytes();
        let color = [r, g, b, a];
        for p in rgba.as_chunks_mut::<4>().0 {
            match mode {
                "negative" => {
                    for v in &mut p[..3] {
                        *v = !*v;
                    }
                }
                "gray" | "sepia" => {
                    let luma = (p[2] as f32).mul_add(
                        f32::from_bits(0x3dea7371),
                        (p[0] as f32).mul_add(
                            f32::from_bits(0x3e990afe),
                            p[1] as f32 * f32::from_bits(0x3f162c23),
                        ),
                    );
                    if mode == "gray" {
                        p[..3].fill(luma as u8);
                    } else {
                        for (v, k) in p[..3].iter_mut().zip([240., 200., 145.]) {
                            *v = ((luma * k) as u32 >> 8) as u8;
                        }
                    }
                }
                "add" => {
                    for k in 0..4 {
                        p[k] = p[k].saturating_add(color[k]);
                    }
                }
                "multiply" => {
                    for k in 0..3 {
                        p[k] = ((p[k] as u16 * color[k] as u16) >> 8) as u8;
                    }
                }
                _ => return Err(format!("invalid lyedit mode {mode}")),
            }
        }
    }
    let mut layer = old.as_ref().clone();
    layer.source_alpha = 1.;
    layer.source = Some(Source::Pixels(Arc::new(Bitmap {
        width: image.width,
        height: image.height,
        rgba: rgba.into(),
    })));
    c.game.scene.next_mutate(&id, Arc::new(layer));
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn partial_alpha_and_negative_origin() {
        let mut base = [0, 0, 255, 255];
        let overlay = Bitmap {
            width: 2,
            height: 1,
            rgba: vec![0, 255, 0, 255, 255, 0, 0, 128].into(),
        };
        blend(&mut base, 1, 1, &overlay, -1, 0);
        assert_eq!(base, [128, 0, 127, 255]);
    }
}
