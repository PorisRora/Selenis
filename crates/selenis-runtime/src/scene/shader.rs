// SPDX-License-Identifier: GPL-3.0-or-later
//! Store shader identity independently from the uniform and sampler lists.
//! Late registration is allowed. Executable programs and GL objects belong
//! to the renderer and cannot be put in a save or retained in a script.
use super::{canonical, image::find_image, Layer};
use crate::{error, vm::Core, Result, Source, Tag};
use std::{collections::BTreeSet, sync::Arc};

fn fields(raw: &str, limit: usize) -> Result<Vec<&str>> {
    if raw.is_empty() {
        return Ok(Vec::new());
    }
    let mut names = Vec::new();
    for name in raw.split(',').map(str::trim) {
        if names.len() >= limit
            || name.len() > 1024
            || matches!(name, "id" | "shader" | "shaderconstant" | "shadertexture")
            || !name
                .as_bytes()
                .first()
                .is_some_and(|b| b.is_ascii_alphabetic() || *b == b'_')
            || !name.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_')
        {
            return Err("invalid shader field list".into());
        }
        names.push(name);
    }
    Ok(names)
}
fn values(raw: &str) -> Result<Vec<f32>> {
    let mut data = Vec::new();
    for token in raw.split(',').map(str::trim) {
        if token.len() > 128 || data.len() >= 256 {
            return Err("shader uniform array too large".into());
        }
        let n = token.parse::<f32>().map_err(error)?;
        if !n.is_finite() {
            return Err("nonfinite shader uniform".into());
        }
        data.push(n);
    }
    Ok(data)
}
pub(super) fn register(c: &mut Core, t: &Tag) -> Result<()> {
    let id = t.field("id");
    if id.is_empty() || id.len() > 1024 || id.contains('\0') {
        return Err("invalid shader id".into());
    }
    if c.game.scene.shaders.len() >= 256 && !c.game.scene.shaders.contains_key(id) {
        return Err("shader registry full".into());
    }
    let key = c
        .resolve(t.field("file"))?
        .ok_or("shader source path missing")?;
    let source = c
        .assets
        .read(&key)
        .map_err(error)?
        .ok_or_else(|| format!("shader not found: {key}"))?;
    if source.is_empty() || source.len() > 256 << 10 || source.contains(&0) {
        return Err(format!("invalid shader source: {key}"));
    }
    let cache = &mut c.game.scene.shaders;
    if cache.get(id).is_none_or(|v| v.as_ref() != key) {
        cache.insert(id.to_owned(), key.into());
        c.game.scene.dirty = true;
    }
    Ok(())
}
pub(super) fn properties(c: &Core, layer: &mut Layer, t: &Tag) -> Result<()> {
    if !t.has("shaderconstant") && !t.has("shadertexture") {
        return Ok(());
    }
    if let Some(raw) = t.fields.get("shaderconstant") {
        let mut constants = Vec::new();
        let mut total = 0;
        for name in fields(raw, 64)? {
            let v = values(t.field(name))?;
            total += v.len();
            if total > 1024 {
                return Err("too many shader constant values".into());
            }
            constants.push((name.to_owned(), v));
        }
        layer.shader_parameters = (!constants.is_empty()).then(|| constants.into());
    }
    if let Some(raw) = t.fields.get("shadertexture") {
        let mut textures = Vec::new();
        let mut size = 0u64;
        let mut unique = BTreeSet::new();
        for name in fields(raw, 8)? {
            let requested = t.field(name);
            if requested.is_empty() {
                continue;
            }
            let bound = canonical(requested)
                .ok()
                .and_then(|key| c.game.scene.next.get(&key));
            let (path, w, h): (Arc<str>, u32, u32) = if let Some(node) = bound {
                let Some(Source::Image(path)) = &node.source else {
                    c.host.log(1, "shader sampler needs an image-backed layer");
                    continue;
                };
                (path.clone(), node.width as u32, node.height as u32)
            } else {
                let Some(image) = find_image(c, requested)? else {
                    continue;
                };
                (image.path.into(), image.width, image.height)
            };
            if unique.insert(path.clone()) {
                size += w as u64 * h as u64 * 4;
                if size > 64 << 20 {
                    return Err("shader sample set exceeds 64 MiB".into());
                }
            }
            textures.push((name.to_owned(), path));
        }
        layer.shader_textures = (!textures.is_empty()).then(|| textures.into());
    }
    if let (Some(constants), Some(textures)) = (&layer.shader_parameters, &layer.shader_textures) {
        if constants
            .iter()
            .any(|(k, _)| textures.iter().any(|(s, _)| s == k))
        {
            return Err("shader constant and sampler share a name".into());
        }
    }
    Ok(())
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn order_and_bounds() {
        assert_eq!(
            fields("amount, weights , amount", 3).unwrap(),
            ["amount", "weights", "amount"]
        );
        assert_eq!(values("1,-2.5,1e+1").unwrap(), [1., -2.5, 10.]);
        assert!(fields("valid,0bad", 2).is_err());
        assert!(values("nan").is_err());
        assert!(values("1,").is_err());
    }
}
