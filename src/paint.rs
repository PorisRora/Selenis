// SPDX-License-Identifier: GPL-3.0-or-later
//! The CPU reference renderer and GLES use one resolved scene. Geometry is in
//! logical top-left pixels, images use straight alpha, and snapshots are immutable.
use crate::{
    host::{Capture, EngineHost},
    image::{blank, length},
};
use selenis_runtime::{Bitmap, Blend, Draw, Frame, Rect, Result, Source, Transition};
use std::sync::Arc;

#[derive(Clone)]
pub(crate) enum SourceData {
    Group(usize),
    Solid,
    Bitmap(Arc<Bitmap>),
    Actor(u64),
    Video(Arc<str>),
}
#[derive(Clone)]
pub(crate) struct Item {
    pub cmd: Arc<Draw>,
    pub data: SourceData,
    pub mask: Option<Arc<Bitmap>>,
    #[cfg(any(target_os = "android", feature = "gles"))]
    pub samplers: Option<Arc<[Arc<Bitmap>]>>,
    pub bounds: Rect,
    pub crop: Option<Rect>,
    pub rgb: [f32; 3],
}
pub(crate) fn rgb(c: u32) -> [f32; 3] {
    [
        (c >> 16 & 255) as f32 / 255.,
        (c >> 8 & 255) as f32 / 255.,
        (c & 255) as f32 / 255.,
    ]
}
fn resolve(host: &EngineHost, d: &Arc<Draw>) -> Result<Item> {
    let mut bounds = d.bounds;
    let mut crop = d.crop;
    let mut tint = rgb(d.tint);
    let data = match &d.source {
        Source::Solid(color) => {
            for (k, x) in rgb(*color).iter().enumerate() {
                tint[k] *= *x
            }
            SourceData::Solid
        }
        Source::Image(key) => SourceData::Bitmap(host.image(key, false)?),
        Source::Text(t) => {
            let glyph = host.text(t)?;
            bounds = glyph.region;
            crop = glyph.crop.or(crop);
            SourceData::Bitmap(glyph.image)
        }
        Source::Emote(id) => SourceData::Actor(*id),
        Source::Video(key) => SourceData::Video(key.clone()),
        Source::Group(count) => SourceData::Group(*count),
        Source::Pixels(image) | Source::SavedImage(_, image) => {
            validate(image)?;
            SourceData::Bitmap(image.clone())
        }
    };
    let mask = d
        .mask
        .as_deref()
        .map(|key| host.image(key, true))
        .transpose()?;
    if d.shader.is_some()
        && d.shader_textures
            .as_ref()
            .is_some_and(|textures| textures.len() > 8)
    {
        return Err("too many auxiliary image samplers".into());
    }
    // The software consumer validates the same resources without retaining
    // an auxiliary texture array which only GLES can sample.
    #[cfg(not(any(target_os = "android", feature = "gles")))]
    if let (Some(_), Some(bindings)) = (&d.shader, &d.shader_textures) {
        for (_, key) in bindings.iter() {
            host.image(key, false)?;
        }
    }
    #[cfg(any(target_os = "android", feature = "gles"))]
    let samplers = if let (Some(_), Some(bindings)) = (&d.shader, &d.shader_textures) {
        let images = bindings
            .iter()
            .map(|(_, key)| host.image(key, false))
            .collect::<Result<Vec<_>>>()?;
        Some(images.into())
    } else {
        None
    };
    let a = d.transform;
    if ![
        a.a,
        a.b,
        a.c,
        a.d,
        a.tx,
        a.ty,
        bounds.x,
        bounds.y,
        bounds.width,
        bounds.height,
        d.opacity,
    ]
    .iter()
    .all(|v| v.is_finite())
    {
        return Err("nonfinite drawing command".into());
    }
    Ok(Item {
        cmd: d.clone(),
        crop,
        data,
        mask,
        #[cfg(any(target_os = "android", feature = "gles"))]
        samplers,
        bounds,
        rgb: tint,
    })
}
pub(crate) fn validate(b: &Bitmap) -> Result<()> {
    if b.rgba.len() != length(b.width, b.height)? {
        return Err("pixel buffer size mismatch".into());
    }
    Ok(())
}
#[derive(Default)]
pub(crate) struct Scene {
    pub layers: Arc<[Arc<Draw>]>,
    pub items: Vec<Item>,
    pub dynamic: bool,
    has_text: bool,
    atlas_epoch: u64,
}
impl Scene {
    pub fn update(
        &mut self,
        host: &EngineHost,
        layers: &Arc<[Arc<Draw>]>,
        frozen: bool,
    ) -> Result<bool> {
        let epoch = host.atlas_epoch();
        let new_atlas = self.has_text && epoch != self.atlas_epoch;
        if (frozen || !new_atlas) && Arc::ptr_eq(layers, &self.layers) {
            return Ok(false);
        }
        let mut items = Vec::with_capacity(layers.len());
        let mut dynamic = false;
        let mut has_text = false;
        let delta = self.items.len() as isize - layers.len() as isize;
        for (i, d) in layers.iter().enumerate() {
            let text = matches!(d.source, Source::Text(_));
            has_text |= text;
            let same = |old: &&Item| (!new_atlas || !text) && Arc::ptr_eq(&old.cmd, d);
            let aligned = self.items.get(i).filter(same).or_else(|| {
                if delta == 0 {
                    return None;
                }
                self.items.get(i.checked_add_signed(delta)?).filter(same)
            });
            let item = match aligned {
                Some(old) => old.clone(),
                None => resolve(host, d)?,
            };
            dynamic |= matches!(item.data, SourceData::Actor(_) | SourceData::Video(_));
            items.push(item)
        }
        self.layers = layers.clone();
        self.items = items;
        self.dynamic = dynamic;
        self.atlas_epoch = epoch;
        self.has_text = has_text;
        Ok(true)
    }
}
/// Round both axes outwards before converting to the GLES bottom-left origin.
pub(crate) fn clip_edges(rect: Rect) -> [i32; 4] {
    if rect.width <= 0. || rect.height <= 0. {
        return [0; 4];
    }
    [
        rect.x.floor() as i32,
        rect.y.floor() as i32,
        (rect.x + rect.width).ceil() as i32,
        (rect.y + rect.height).ceil() as i32,
    ]
}

impl Item {
    /// Do not allow bilinear filtering to mix neighbouring atlas glyphs.
    /// Keep the original UV mapping at interior samples and at 1:1 scale.
    pub fn glyph_limits(&self) -> Option<[f32; 4]> {
        let (Source::Text(_), SourceData::Bitmap(image), Some(r)) =
            (&self.cmd.source, &self.data, self.crop)
        else {
            return None;
        };
        let (w, h) = (image.width as f32, image.height as f32);
        Some([
            (r.x + 0.5) / w,
            (r.y + 0.5) / h,
            (r.x + r.width.max(1.) - 0.5) / w,
            (r.y + r.height.max(1.) - 0.5) / h,
        ])
    }
    pub fn uv(&self, width: u32, height: u32) -> Rect {
        let Some(r) = self.crop else {
            return Rect {
                x: 0.,
                y: 0.,
                width: 1.,
                height: 1.,
            };
        };
        Rect {
            x: r.x / width as f32,
            y: r.y / height as f32,
            width: r.width / width as f32,
            height: r.height / height as f32,
        }
    }
    pub fn quad(&self) -> [(f32, f32); 4] {
        let Rect {
            x,
            y,
            width: w,
            height: h,
        } = self.bounds;
        let t = self.cmd.transform;
        [
            t.point(x, y),
            t.point(x, y + h),
            t.point(x + w, y),
            t.point(x + w, y + h),
        ]
    }
    fn area(&self, w: u32, h: u32) -> [i32; 4] {
        let q = self.quad();
        let [mut l, mut t] = [w as f32, h as f32];
        let (mut r, mut b) = (0f32, 0f32);
        for (x, y) in q {
            l = l.min(x);
            r = r.max(x);
            t = t.min(y);
            b = b.max(y)
        }
        if let Some(c) = self.cmd.clip {
            let [x0, y0, x1, y1] = clip_edges(c);
            l = l.max(x0 as f32);
            t = t.max(y0 as f32);
            r = r.min(x1 as f32);
            b = b.min(y1 as f32);
        }
        [
            l.floor().max(0.) as i32,
            t.floor().max(0.) as i32,
            r.ceil().min(w as f32) as i32,
            b.ceil().min(h as f32) as i32,
        ]
    }
}
#[inline]
fn sample(b: &Bitmap, u: f32, v: f32) -> [f32; 4] {
    let (w, h) = (b.width as usize, b.height as usize);
    let x = (u * w as f32 - 0.5).clamp(0., (w - 1) as f32);
    let y = (v * h as f32 - 0.5).clamp(0., (h - 1) as f32);
    let (l, t) = (x as usize, y as usize);
    let (r, bottom) = ((l + 1).min(w - 1), (t + 1).min(h - 1));
    let (f, g) = (x - l as f32, y - t as f32);
    let channel = |a: usize, y: usize, c: usize| b.rgba[(y * w + a) * 4 + c] as f32;
    std::array::from_fn(|i| {
        let m = channel(l, t, i);
        let n = channel(l, bottom, i);
        let a = m + (channel(r, t, i) - m) * f;
        let b = n + (channel(r, bottom, i) - n) * f;
        (a + (b - a) * g) / 255.
    })
}
#[inline]
fn unit(v: f32) -> u8 {
    (v.clamp(0., 1.) * 255.).round() as u8
}
fn ratio(value: f32, step: f32, vague: i32) -> f32 {
    if vague < 0 {
        return value;
    }
    if vague == 0 {
        return if value <= step { 1. } else { 0. };
    }
    let v = vague as f32 / 255.;
    ((step + v - value) / (2. * v)).clamp(0., 1.)
}
fn compose(p: &mut [u8], mut src: [f32; 4], item: &Item) {
    let d = &item.cmd;
    let alpha = (src[3] * d.opacity).clamp(0., 1.);
    if alpha == 0. {
        return;
    }
    if let Blend::ColorKey(c) = d.blend {
        if unit(src[0]) == ((c >> 16) & 255) as u8
            && unit(src[1]) == (c >> 8) as u8
            && unit(src[2]) == c as u8
        {
            return;
        }
    }
    if d.negative {
        for c in &mut src[..3] {
            *c = 1. - *c
        }
    }
    if d.grayscale {
        let v = src[0] * 0.298912 + src[1] * 0.586611 + src[2] * 0.114478;
        src[..3].fill(v)
    }
    for i in 0..3 {
        let s = src[i] * item.rgb[i];
        let dest = p[i] as f32 / 255.;
        p[i] = unit(match d.blend {
            Blend::Normal | Blend::ColorKey(_) => dest + (s - dest) * alpha,
            Blend::Add => dest + s * alpha,
            Blend::Multiply => dest * (1. - alpha + s * alpha),
            Blend::Screen => dest + (1. - dest) * s * alpha,
        });
    }
    // A transparent intermediate target accumulates premultiplied RGB.
    // The root is opaque, so its alpha and the original RGB path stay fixed.
    if p[3] != 255 {
        p[3] = unit(alpha + (1. - alpha) * f32::from(p[3]) / 255.);
    }
}
fn draw(
    pixels: &mut [u8],
    w: u32,
    h: u32,
    item: &Item,
    image: Option<&Bitmap>,
    work: &mut u64,
) -> Result<()> {
    let t = item.cmd.transform;
    let det = t.a * t.d - t.b * t.c;
    let bounds = item.bounds;
    if det == 0. || bounds.width <= 0. || bounds.height <= 0. {
        return Ok(());
    }
    let [l, top, r, bottom] = item.area(w, h);
    if r <= l || bottom <= top {
        return Ok(());
    }
    *work = work
        .checked_sub((r - l) as u64 * (bottom - top) as u64)
        .ok_or("CPU scene work limit")?;
    let uv = image.map(|b| item.uv(b.width, b.height)).unwrap_or(Rect {
        x: 0.,
        y: 0.,
        width: 1.,
        height: 1.,
    });
    let glyph = item.glyph_limits();
    for y in top..bottom {
        let dy = y as f32 + 0.5 - t.ty;
        for x in l..r {
            let dx = x as f32 + 0.5 - t.tx;
            let u = ((t.d * dx - t.c * dy) / det - bounds.x) / bounds.width;
            let v = ((t.a * dy - t.b * dx) / det - bounds.y) / bounds.height;
            if !(0.0..1.0).contains(&u) || !(0.0..1.0).contains(&v) {
                continue;
            }
            let (u, v) = (uv.x + u * uv.width, uv.y + v * uv.height);
            let (tu, tv) = glyph.map_or((u, v), |[l, t, r, b]| (u.clamp(l, r), v.clamp(t, b)));
            let mut value = image.map_or([1.; 4], |b| sample(b, tu, tv));
            if let Some(mask) = &item.mask {
                value[3] *= ratio(
                    sample(mask, u, v)[3],
                    item.cmd.mask_step as f32 / 255.,
                    item.cmd.mask_vague,
                );
            }
            let start = (y as usize * w as usize + x as usize) * 4;
            compose(&mut pixels[start..start + 4], value, item)
        }
    }
    Ok(())
}
// Children already carry their world transform and clip. Group surfaces
// have stage coordinates, so their final pass never resamples the source.
struct Layers<'a> {
    host: &'a EngineHost,
    width: u32,
    height: u32,
    work: u64,
}

impl Layers<'_> {
    fn composite(&mut self, dest: &mut [u8], src: &[u8], item: &Item) -> Result<()> {
        self.work = self
            .work
            .checked_sub((src.len() / 4) as u64)
            .ok_or("CPU scene work limit")?;
        for (i, cell) in src.as_chunks::<4>().0.iter().enumerate() {
            if cell[3] == 0 {
                continue;
            }
            let a = f32::from(cell[3]);
            let mut value = [
                cell[0] as f32 / a,
                cell[1] as f32 / a,
                cell[2] as f32 / a,
                a / 255.,
            ];
            if let Some(mask) = &item.mask {
                let x = (i % self.width as usize) as f32 + 0.5;
                let y = (i / self.width as usize) as f32 + 0.5;
                value[3] *= ratio(
                    sample(mask, x / self.width as f32, y / self.height as f32)[3],
                    item.cmd.mask_step as f32 / 255.,
                    item.cmd.mask_vague,
                );
            }
            compose(&mut dest[4 * i..4 * i + 4], value, item);
        }
        Ok(())
    }

    fn render(
        &mut self,
        pixels: &mut [u8],
        mut items: &[Item],
        depth: usize,
        inherited: Option<(f32, [f32; 3])>,
    ) -> Result<()> {
        while let Some((next, rest)) = items.split_first() {
            items = rest;
            let mut fallback;
            let item = if let Some((opacity, tint)) = inherited {
                fallback = next.clone();
                Arc::make_mut(&mut fallback.cmd).opacity *= opacity;
                for (color, scale) in fallback.rgb.iter_mut().zip(tint) {
                    *color *= scale;
                }
                &fallback
            } else {
                next
            };
            let image = match &item.data {
                SourceData::Group(0) => continue,
                SourceData::Group(count) => {
                    if depth >= 64 {
                        return Err("intermediate group exceeds layer depth".into());
                    }
                    let (children, tail) = rest
                        .split_at_checked(*count)
                        .ok_or("invalid intermediate group length")?;
                    items = tail;
                    let mut group = Vec::new();
                    if depth >= 16
                        || (depth > 0 && pixels.len() > (128 << 20) / (depth + 1))
                        || group.try_reserve_exact(pixels.len()).is_err()
                    {
                        // Keep the original per-draw composition on small devices.
                        self.render(
                            pixels,
                            children,
                            depth + 1,
                            Some((item.cmd.opacity, item.rgb)),
                        )?;
                    } else {
                        group.resize(pixels.len(), 0);
                        self.render(&mut group, children, depth + 1, None)?;
                        self.composite(pixels, &group, item)?;
                    }
                    continue;
                }
                SourceData::Solid => None,
                SourceData::Bitmap(b) => Some(b.clone()),
                SourceData::Video(key) => {
                    let Some(b) = self.host.media.video(key) else {
                        continue;
                    };
                    Some(b)
                }
                SourceData::Actor(id) => {
                    let Some(b) = self.host.actors()?.image(*id)? else {
                        continue;
                    };
                    Some(b)
                }
            };
            draw(
                pixels,
                self.width,
                self.height,
                item,
                image.as_deref(),
                &mut self.work,
            )?;
        }
        Ok(())
    }
}

fn paint_layers(host: &EngineHost, w: u32, h: u32, items: &[Item]) -> Result<Arc<Bitmap>> {
    let mut out = blank(length(w, h)?);
    let pixels = Arc::get_mut(&mut out).unwrap();
    for alpha in pixels.iter_mut().skip(3).step_by(4) {
        *alpha = 255
    }
    Layers {
        host,
        width: w,
        height: h,
        work: 256u64 << 20,
    }
    .render(pixels, items, 0, None)?;
    Ok(Arc::new(Bitmap {
        width: w,
        height: h,
        rgba: out,
    }))
}
fn transition(
    host: &EngineHost,
    to: &Bitmap,
    from: &Bitmap,
    t: &Transition,
) -> Result<Arc<Bitmap>> {
    let (w, h) = (to.width, to.height);
    if (from.width, from.height) != (w, h) {
        return Err("transition surface size mismatch".into());
    }
    let rule = t
        .rule
        .as_deref()
        .map(|name| host.image(name, true))
        .transpose()?;
    let mut rgba = blank(length(w, h)?);
    for (i, p) in Arc::get_mut(&mut rgba)
        .unwrap()
        .as_chunks_mut::<4>()
        .0
        .iter_mut()
        .enumerate()
    {
        let alpha = rule
            .as_ref()
            .map_or(t.progress, |m| {
                let u = ((i % w as usize) as f32 + 0.5) / w as f32;
                let v = ((i / w as usize) as f32 + 0.5) / h as f32;
                let margin = t.vague.max(0) as f32 / 255.;
                ratio(
                    sample(m, u, v)[3],
                    t.progress * (1. + 2. * margin) - margin,
                    t.vague.max(0),
                )
            })
            .clamp(0., 1.);
        for (k, value) in p.iter_mut().enumerate() {
            let before = from.rgba[i * 4 + k] as f32;
            let after = to.rgba[i * 4 + k] as f32;
            *value = (before + alpha * (after - before)).round() as u8;
        }
    }
    Ok(Arc::new(Bitmap {
        width: w,
        height: h,
        rgba,
    }))
}
#[derive(Default)]
pub struct Software {
    current: Scene,
    previous: Scene,
    last: Option<Arc<Bitmap>>,
    frozen: Option<Arc<Bitmap>>,
}
impl Software {
    pub fn draw(&mut self, host: &EngineHost, frame: &Frame) -> Result<Arc<Bitmap>> {
        let changed = self.current.update(host, &frame.layers, false)?;
        if changed
            || self.current.dynamic
            || self
                .last
                .as_ref()
                .is_none_or(|f| f.width != frame.width || f.height != frame.height)
        {
            self.last = None;
            self.last = Some(paint_layers(
                host,
                frame.width,
                frame.height,
                &self.current.items,
            )?);
        }
        let flat = self.last.as_ref().unwrap();
        let out = if let Some(t) = &frame.transition {
            if self.previous.update(host, &t.previous, true)?
                || self
                    .frozen
                    .as_ref()
                    .is_none_or(|old| old.width != frame.width || old.height != frame.height)
            {
                self.frozen = None;
                self.frozen = Some(paint_layers(
                    host,
                    frame.width,
                    frame.height,
                    &self.previous.items,
                )?);
            }
            transition(host, flat, self.frozen.as_ref().unwrap(), t)?
        } else {
            if self.frozen.take().is_some() {
                self.previous = Scene::default()
            }
            flat.clone()
        };
        let out = host.media.video("video").unwrap_or(out);
        host.publish(Capture::Software(out.clone()))?;
        Ok(out)
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    use selenis_content::Resources;
    use selenis_runtime::{Affine, Host};
    fn panel(color: u32) -> Arc<Draw> {
        Arc::new(Draw {
            id: "layer".into(),
            source: Source::Solid(color),
            transform: Affine::default(),
            bounds: Rect {
                x: 0.,
                y: 0.,
                width: 2.,
                height: 2.,
            },
            crop: None,
            clip: None,
            opacity: 1.,
            tint: 0xffffff,
            blend: Blend::Normal,
            grayscale: false,
            negative: false,
            mask: None,
            mask_step: 0,
            mask_vague: -1,
            shader: None,
            shader_id: None,
            shader_parameters: None,
            shader_textures: None,
        })
    }
    #[test]
    fn old_frame_is_stable_and_transition_is_continuous() {
        let resources = Resources::from_memory([("file", vec![0])]).unwrap();
        let host = EngineHost::new(Arc::new(resources), Default::default());
        let mut sw = Software::default();
        let layers: Arc<[_]> = vec![panel(0xff0000)].into();
        let mut f = Frame {
            width: 2,
            height: 2,
            layers: layers.clone(),
            transition: None,
            number: 1,
            revision: 0,
            time_ms: 0,
        };
        let before = sw.draw(&host, &f).unwrap();
        assert_eq!(&before.rgba[..4], &[255, 0, 0, 255]);
        let same = sw.draw(&host, &f).unwrap();
        assert!(Arc::ptr_eq(&before, &same));
        f.layers = vec![panel(0x0000ff)].into();
        f.transition = Some(Transition {
            previous: layers,
            progress: 0.5,
            rule: None,
            vague: 0,
        });
        let middle = sw.draw(&host, &f).unwrap();
        assert_eq!(&middle.rgba[..4], &[128, 0, 128, 255]);
        assert_eq!(&before.rgba[..4], &[255, 0, 0, 255]);
        // Reusing the same previous layers must not reuse a smaller surface
        // or keep its old row stride when the pixel count happens to match.
        for (w, h) in [(5, 2), (2, 5), (2, 2)] {
            f.width = w;
            f.height = h;
            let resized = sw.draw(&host, &f).unwrap();
            let fresh = Software::default().draw(&host, &f).unwrap();
            assert_eq!(resized.rgba, fresh.rgba);
            let frozen = sw.frozen.as_ref().unwrap();
            assert_eq!((frozen.width, frozen.height), (w, h));
        }
        f.transition = None;
        let after = sw.draw(&host, &f).unwrap();
        assert_eq!(
            &host.screenshot().unwrap().unwrap().rgba[..4],
            &[0, 0, 255, 255]
        );
        assert_eq!(&after.rgba[..4], &[0, 0, 255, 255]);
    }
}
