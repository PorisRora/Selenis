// SPDX-License-Identifier: GPL-3.0-or-later
//! Retain complete, immutable scene outputs, but submit the window every tick.
//! Dynamic sources are sampled on each game frame. GL names never enter saves.
mod coverage;
mod device;
mod hlsl;
mod layer;

use crate::{
    host::{Capture, EngineHost},
    image,
    paint::{Item, Scene, SourceData},
    session::Viewport,
};
use device::{Device, Quad, Shader, Texture};
use glow::{self as gl, HasContext, NativeFramebuffer as Fbo, NativeTexture as Tex};
use selenis_runtime::{Bitmap, Frame, Host, Result};
use std::{
    cell::RefCell,
    collections::HashMap,
    rc::{Rc, Weak},
    sync::{
        atomic::{AtomicU64, Ordering},
        Arc,
    },
};

static NEXT: AtomicU64 = AtomicU64::new(1);
thread_local! {static TARGETS:RefCell<HashMap<u64,Weak<Target>>>=RefCell::default();}
/// A thread-local snapshot token. Contains no GL context or raw pointers.
#[derive(Clone, Copy)]
pub(crate) struct ReadTarget(u64);
impl ReadTarget {
    pub fn read(self) -> Result<Arc<Bitmap>> {
        let target = TARGETS
            .with(|r| r.borrow().get(&self.0).and_then(Weak::upgrade))
            .ok_or("snapshot no longer available")?;
        target.read()
    }
}
struct Target {
    key: u64,
    texture: Texture,
    fbo: Fbo,
}
impl Target {
    fn new(device: &Rc<Device>, w: u32, h: u32) -> Result<Rc<Self>> {
        let texture = Texture::new(device, w, h, None)?;
        let g = &device.gl;
        let key = NEXT
            .try_update(Ordering::Relaxed, Ordering::Relaxed, |x| x.checked_add(1))
            .map_err(|_| "snapshot key exhausted")?;
        let t = Rc::new(Self {
            key,
            texture,
            fbo: unsafe { g.create_framebuffer()? },
        });
        unsafe {
            g.bind_framebuffer(gl::FRAMEBUFFER, Some(t.fbo));
            g.framebuffer_texture_2d(
                gl::FRAMEBUFFER,
                gl::COLOR_ATTACHMENT0,
                gl::TEXTURE_2D,
                Some(t.texture.raw),
                0,
            );
            if g.check_framebuffer_status(gl::FRAMEBUFFER) != gl::FRAMEBUFFER_COMPLETE {
                return Err("incomplete scene target".into());
            }
        }
        TARGETS.with(|r| r.borrow_mut().insert(key, Rc::downgrade(&t)));
        Ok(t)
    }
    fn begin(&self) {
        self.clear(1.);
    }
    fn bind(&self) {
        let g = &self.texture.dev.gl;
        unsafe {
            g.bind_framebuffer(gl::FRAMEBUFFER, Some(self.fbo));
            g.viewport(0, 0, self.texture.w as i32, self.texture.h as i32);
            g.disable(gl::SCISSOR_TEST);
        }
    }
    fn clear(&self, alpha: f32) {
        self.bind();
        let g = &self.texture.dev.gl;
        unsafe {
            g.clear_color(0., 0., 0., alpha);
            g.clear(gl::COLOR_BUFFER_BIT);
        }
    }
    fn read(&self) -> Result<Arc<Bitmap>> {
        let Texture { ref dev, w, h, .. } = self.texture;
        if !dev.current() {
            return Err("snapshot has no active context".into());
        }
        let g = &dev.gl;
        let len = image::length(w, h)?;
        let mut pixels = image::blank(len);
        let slice = Arc::get_mut(&mut pixels).unwrap();
        // SAFETY: normalize resets pack buffers, row length and alignment.
        // Snapshot reads occur only on explicit requests, never at presentation.
        dev.normalize();
        unsafe {
            let before = g.get_parameter_framebuffer(gl::FRAMEBUFFER_BINDING);
            g.bind_framebuffer(gl::FRAMEBUFFER, Some(self.fbo));
            g.read_pixels(
                0,
                0,
                w as i32,
                h as i32,
                gl::RGBA,
                gl::UNSIGNED_BYTE,
                gl::PixelPackData::Slice(Some(slice)),
            );
            g.bind_framebuffer(gl::FRAMEBUFFER, before);
        }
        dev.check("capture scene")?;
        let stride = w as usize * 4;
        for i in 0..h as usize / 2 {
            let (a, b) = slice.split_at_mut((h as usize - 1 - i) * stride);
            a[i * stride..][..stride].swap_with_slice(&mut b[..stride]);
        }
        Ok(Arc::new(Bitmap {
            width: w,
            height: h,
            rgba: pixels,
        }))
    }
}
impl Drop for Target {
    fn drop(&mut self) {
        let _ = TARGETS.try_with(|registry| registry.borrow_mut().remove(&self.key));
        if self.texture.dev.current() {
            unsafe { self.texture.dev.gl.delete_framebuffer(self.fbo) }
        }
    }
}

#[derive(Default, Debug, Clone, Copy)]
pub struct Stats {
    pub scene_passes: u64,
    pub swaps: u64,
    pub actor_passes: u64,
    pub image_uploads: u64,
    pub uploaded_bytes: u64,
    pub visible_draws: u64,
}
struct Cached {
    owner: std::sync::Weak<Bitmap>,
    texture: Texture,
    seen: u64,
    bytes: usize,
}
struct Painter {
    device: Rc<Device>,
    shader: Shader,
    programs: layer::Layers,
    textures: HashMap<(usize, bool), Cached>,
    last_video: Option<usize>,
    groups: Vec<Rc<Target>>,
    group_limit_logged: bool,
    bytes: usize,
    actors: HashMap<u64, Option<(Tex, [u32; 2])>>,
    serial: u64,
    batch: u64,
    stats: Stats,
}
impl Painter {
    fn video_texture(&mut self, b: &Arc<Bitmap>) -> Result<Tex> {
        let address = Arc::as_ptr(b) as usize;
        // A dead owner cannot be sampled again. The weak owner in the cache
        // keeps the address unique, even if the decoder recycles its pixels.
        if let Some(previous) = self.last_video.replace(address) {
            let key = (previous, false);
            if previous != address
                && !self.textures.contains_key(&(address, false))
                && self.textures.get(&key).is_some_and(|old| {
                    old.seen != self.batch
                        && old.owner.strong_count() == 0
                        && (old.texture.w, old.texture.h) == (b.width, b.height)
                })
            {
                let mut old = self.textures.remove(&key).unwrap();
                if let Err(error) = old.texture.replace(b) {
                    self.bytes -= old.bytes;
                    self.last_video = None;
                    return Err(error);
                }
                old.owner = Arc::downgrade(b);
                old.seen = self.batch;
                self.stats.image_uploads += 1;
                self.stats.uploaded_bytes += old.bytes as u64;
                let raw = old.texture.raw;
                self.textures.insert((address, false), old);
                return Ok(raw);
            }
        }
        self.texture_view(b, false)
    }
    fn texture_view(&mut self, b: &Arc<Bitmap>, point_alias: bool) -> Result<Tex> {
        let key = (Arc::as_ptr(b) as usize, point_alias);
        if let Some(t) = self.textures.get_mut(&key) {
            // The weak owner keeps the allocation identity unique until eviction.
            t.seen = self.batch;
            return Ok(t.texture.raw);
        }
        let bytes = b.rgba.len();
        while self.bytes + bytes > 384 << 20 || self.textures.len() >= 8192 {
            let Some(old) = self
                .textures
                .iter()
                .filter(|(_, t)| t.seen != self.batch)
                .min_by_key(|(_, t)| t.seen)
                .map(|(k, _)| *k)
            else {
                return Err("texture inputs for one draw exceed cache capacity".into());
            };
            let e = self.textures.remove(&old).unwrap();
            self.bytes -= e.bytes;
        }
        let t = Texture::upload(&self.device, b)?;
        let raw = t.raw;
        self.bytes += bytes;
        self.textures.insert(
            key,
            Cached {
                owner: Arc::downgrade(b),
                texture: t,
                seen: self.batch,
                bytes,
            },
        );
        self.stats.image_uploads += 1;
        self.stats.uploaded_bytes += bytes as u64;
        Ok(raw)
    }
    fn sources(&mut self, host: &EngineHost, items: &[Item]) -> Result<()> {
        for item in items {
            if let SourceData::Actor(id) = item.data {
                if self.actors.contains_key(&id) {
                    continue;
                }
                // SAFETY: the session bound the device's EGL context. No frame
                // crosses a tick or a call that releases an actor.
                let image = unsafe { host.actors()?.texture(id) }?
                    .and_then(|(n, size)| std::num::NonZeroU32::new(n).map(|id| (Tex(id), size)));
                self.actors.insert(id, image);
                self.stats.actor_passes += 1;
            }
        }
        Ok(())
    }
    fn overlay(&mut self, host: &EngineHost, items: &[Item], target: &Target) -> Result<()> {
        self.sources(host, items)?;
        self.shader.begin(true);
        target.begin();
        self.paint_range(host, items, target, 0)?;
        self.stats.scene_passes += 1;
        self.device.check("render layer scene")
    }
    // Siblings reuse the same attachment after their parent's draw. These
    // textures are never published as screenshots or transition endpoints.
    fn reserve_groups(&mut self, levels: usize, parent: &Target) -> Result<bool> {
        let (w, h) = (parent.texture.w, parent.texture.h);
        let bytes = u64::from(w) * u64::from(h) * 4;
        if levels > 16 || (levels > 1 && bytes * levels as u64 > (128 << 20)) {
            return Ok(false);
        }
        while self.groups.len() < levels {
            match Target::new(&self.device, w, h) {
                Ok(target) => self.groups.push(target),
                Err(e) if e.contains("0x0507") => return Err(e),
                Err(e) if e.contains("0x0505") || e == "incomplete scene target" => {
                    // An optional isolated group ran out of attachment memory.
                    // Re-establish the parent without clearing its contents.
                    self.shader.begin(true);
                    parent.bind();
                    return Ok(false);
                }
                Err(e) => return Err(e),
            }
        }
        Ok(true)
    }
    fn paint_range(
        &mut self,
        host: &EngineHost,
        items: &[Item],
        target: &Target,
        depth: usize,
    ) -> Result<()> {
        let (w, h) = (target.texture.w, target.texture.h);
        let mut pos = 0;
        let mut inherited: Vec<(usize, [f32; 4])> = Vec::new();
        while pos < items.len() {
            while inherited.last().is_some_and(|(end, _)| *end == pos) {
                inherited.pop();
            }
            let item = &items[pos];
            pos += 1;
            let d = &item.cmd;
            let [r, g, b] = item.rgb;
            let mut tint = [r, g, b, d.opacity];
            if let Some((_, parent)) = inherited.last() {
                for (channel, gain) in tint.iter_mut().zip(parent) {
                    *channel *= gain;
                }
            }
            let group = if let SourceData::Group(count) = item.data {
                if count == 0 {
                    continue;
                }
                let end = pos
                    .checked_add(count)
                    .filter(|end| *end <= inherited.last().map_or(items.len(), |(stop, _)| *stop))
                    .ok_or("invalid group command span")?;
                let levels = depth + 1 + usize::from(d.shader.is_some());
                if !self.reserve_groups(levels, target)? {
                    // Preserve the old per-child projection when a deeply
                    // nested group exceeds the intermediate surface budget.
                    if !self.group_limit_logged {
                        host.log(
                            1,
                            "intermediate surface limit, applying inherited layer opacity",
                        );
                        self.group_limit_logged = true;
                    }
                    inherited.push((end, tint));
                    continue;
                }
                let group = self.groups[depth].clone();
                group.clear(0.);
                self.paint_range(host, &items[pos..end], &group, depth + 1)?;
                pos = end;
                // Mounted programs sample straight RGBA. Only this case
                // needs a conversion pass. Ordinary groups do it inline.
                let surface = if d.shader.is_some() {
                    let straight = self.groups[depth + 1].clone();
                    self.shader.begin(false);
                    straight.clear(0.);
                    self.shader.unpremultiply(group.texture.raw, h);
                    straight
                } else {
                    group
                };
                self.shader.begin(true);
                target.bind();
                Some(surface)
            } else {
                None
            };
            // Names selected for this draw (including its masks) must not be
            // evicted while later samplers are being uploaded.
            self.batch = self.batch.wrapping_add(1);
            let split = if d.shader.is_some() {
                self.programs.prepare(&self.device, host, item)?
            } else {
                [false; 10]
            };
            let mask = item
                .mask
                .as_ref()
                .map(|m| self.texture_view(m, split[1]))
                .transpose()?;
            let (image, flipped, uv) = match &item.data {
                SourceData::Solid => (None, false, item.uv(1, 1)),
                SourceData::Bitmap(p) => (
                    Some(self.texture_view(p, split[0])?),
                    false,
                    item.uv(p.width, p.height),
                ),
                SourceData::Group(_) => {
                    let texture = group
                        .as_ref()
                        .ok_or("missing intermediate surface")?
                        .texture
                        .raw;
                    (Some(texture), true, item.uv(w, h))
                }
                SourceData::Actor(id) => {
                    let Some((name, [tw, th])) = self.actors[id] else {
                        continue;
                    };
                    (Some(name), true, item.uv(tw, th))
                }
                SourceData::Video(key) => {
                    let Some(p) = host.media.video(key) else {
                        continue;
                    };
                    (
                        Some(self.video_texture(&p)?),
                        false,
                        item.uv(p.width, p.height),
                    )
                }
            };
            let corners = if group.is_some() {
                [
                    (0., 0.),
                    (0., h as f32),
                    (w as f32, 0.),
                    (w as f32, h as f32),
                ]
            } else {
                item.quad()
            };
            let q = Quad {
                xy: std::array::from_fn(|i| {
                    let (x, y) = corners[i];
                    (2. * x / w as f32 - 1., 1. - 2. * y / h as f32)
                }),
                uv,
                image,
                flipped,
                limits: item.glyph_limits(),
                premultiplied: group.is_some() && d.shader.is_none(),
                transparent_target: depth > 0,
                tint,
                negative: d.negative,
                gray: d.grayscale,
                blend: d.blend,
                clip: d.clip,
                mask,
                range: [d.mask_step as f32 / 255., d.mask_vague as f32 / 255.],
                from: None,
                opacity: 1.,
            };
            let mut custom = false;
            if d.shader.is_some() {
                let mut user = [None; 8];
                if let Some(images) = &item.samplers {
                    for ((slot, image), &alias) in
                        user.iter_mut().zip(images.iter()).zip(&split[2..])
                    {
                        *slot = Some(self.texture_view(image, alias)?);
                    }
                }
                custom = self.programs.draw(&self.device, d, &q, &user, [w, h])?;
            }
            if custom {
                self.shader.begin(true)
            } else {
                self.shader.draw(&q, h)
            }
            self.stats.visible_draws += 1;
        }
        Ok(())
    }
    fn end(&mut self) {
        self.textures.retain(|_, c| {
            if c.owner.strong_count() == 0 {
                self.bytes -= c.bytes;
                false
            } else {
                true
            }
        });
    }
}
/// Reusable surfaces are selected by exclusive Rc ownership. Never overwrite
/// a target still held by the last presented frame or by a transition.
struct Pool {
    slots: Vec<Rc<Target>>,
    width: u32,
    height: u32,
}
impl Pool {
    fn acquire(&mut self, dev: &Rc<Device>) -> Result<Rc<Target>> {
        if let Some(t) = self.slots.iter().find(|s| Rc::strong_count(*s) == 1) {
            return Ok(t.clone());
        }
        if self.slots.len() >= 6 {
            return Err("too many simultaneously live scene targets".into());
        }
        let t = Target::new(dev, self.width, self.height)?;
        self.slots.push(t.clone());
        Ok(t)
    }
}
#[derive(Default)]
struct Snapshot {
    scene: Scene,
    coverage: coverage::Coverage,
    first: usize,
    dynamic: bool,
    result: Option<Rc<Target>>,
}
impl Snapshot {
    fn resolve(
        &mut self,
        painter: &mut Painter,
        pool: &mut Pool,
        host: &EngineHost,
        layers: &Arc<[Arc<selenis_runtime::Draw>]>,
        frozen: bool,
    ) -> Result<Rc<Target>> {
        let changed = self.scene.update(host, layers, frozen)?;
        if changed {
            self.first = self
                .coverage
                .start(&self.scene.items, pool.width, pool.height);
            self.dynamic = self.scene.items[self.first..]
                .iter()
                .any(|item| matches!(item.data, SourceData::Actor(_) | SourceData::Video(_)));
        }
        if !changed && (frozen || !self.dynamic) {
            if let Some(t) = &self.result {
                return Ok(t.clone());
            }
        }
        self.result = None;
        let t = pool.acquire(&painter.device)?;
        painter.overlay(host, &self.scene.items[self.first..], &t)?;
        self.result = Some(t.clone());
        Ok(t)
    }
}
pub struct Renderer {
    painter: Painter,
    pool: Pool,
    front: Option<Rc<Target>>,
    pending: Option<Rc<Target>>,
    current: Snapshot,
    old: Snapshot,
}
impl Renderer {
    /// # Safety
    /// A live, application-owned EGL context must be current. Keep it current
    /// throughout a frame and during release of all related graphics objects.
    pub unsafe fn attach(width: u32, height: u32) -> Result<Self> {
        image::length(width, height)?;
        let dev = Device::attach()?;
        dev.normalize();
        let painter = Painter {
            shader: Shader::new(dev.clone())?,
            device: dev,
            programs: Default::default(),
            textures: HashMap::new(),
            last_video: None,
            groups: Vec::new(),
            group_limit_logged: false,
            actors: HashMap::new(),
            serial: 0,
            batch: 0,
            bytes: 0,
            stats: Stats::default(),
        };
        Ok(Self {
            painter,
            pool: Pool {
                slots: Vec::new(),
                width,
                height,
            },
            front: None,
            pending: None,
            current: Snapshot::default(),
            old: Snapshot::default(),
        })
    }
    pub fn stats(&self) -> Stats {
        self.painter.stats
    }
    pub fn identity(&self) -> String {
        if !self.painter.device.current() {
            return "detached".into();
        }
        unsafe { self.painter.device.gl.get_parameter_string(gl::RENDERER) }
    }
    pub fn version(&self) -> u32 {
        self.painter.device.gl.version().major
    }
    pub fn trim(&mut self) {
        self.painter.textures.clear();
        self.painter.last_video = None;
        self.painter.groups.clear();
        self.painter.bytes = 0;
        self.pool.slots.retain(|s| Rc::strong_count(s) > 1);
    }
    pub fn draw(&mut self, host: &EngineHost, frame: &Frame, viewport: Viewport) -> Result<()> {
        self.pending = None;
        let p = &mut self.painter;
        if !p.device.current() {
            return Err("render thread lost EGL context".into());
        }
        if self.pool.width != frame.width || self.pool.height != frame.height {
            return Err("changed stage dimensions".into());
        }
        p.serial = p.serial.wrapping_add(1);
        p.batch = p.batch.wrapping_add(1);
        p.actors.clear();
        let output = if let Some(bitmap) = host.media.video("video") {
            let tex = p.video_texture(&bitmap)?;
            let dst = self.pool.acquire(&p.device)?;
            p.shader.begin(false);
            dst.begin();
            let mut quad = Quad::screen(tex, false);
            let fit = Viewport::new(
                [bitmap.width, bitmap.height],
                [frame.width as i32, frame.height as i32],
                false,
            )?;
            let left = fit.left as f32 * 2. / frame.width as f32 - 1.;
            let top = 1. - fit.top as f32 * 2. / frame.height as f32;
            quad.xy = [(left, top), (left, -top), (-left, top)];
            p.shader.draw(&quad, frame.height);
            dst
        } else {
            let flat = self
                .current
                .resolve(p, &mut self.pool, host, &frame.layers, false)?;
            if let Some(t) = &frame.transition {
                let old = self
                    .old
                    .resolve(p, &mut self.pool, host, &t.previous, true)?;
                let mut quad = Quad::screen(flat.texture.raw, true);
                quad.from = Some(old.texture.raw);
                quad.opacity = t.progress;
                if let Some(rule) = &t.rule {
                    let mask = host.image(rule, true)?;
                    p.batch = p.batch.wrapping_add(1);
                    quad.mask = Some(p.texture_view(&mask, false)?);
                    let margin = t.vague.max(0) as f32 / 255.;
                    quad.range = [t.progress * (1. + 2. * margin) - margin, margin];
                }
                let dest = self.pool.acquire(&p.device)?;
                p.shader.begin(false);
                dest.begin();
                p.shader.draw(&quad, frame.height);
                dest
            } else {
                if self.old.result.is_some() {
                    self.old = Snapshot::default()
                }
                flat
            }
        };
        p.shader
            .screen(viewport, &Quad::screen(output.texture.raw, true));
        self.pending = Some(output);
        if p.serial.is_multiple_of(16) || p.bytes > 320 << 20 {
            p.end()
        }
        p.device.check("window submission")
    }
    /// Call only after EGL confirms a successful swap. If presentation fails
    /// the last snapshot remains the source of takess.
    pub fn commit(&mut self, host: &EngineHost) -> Result<()> {
        let t = self.pending.take().ok_or("no pending frame")?;
        host.publish(Capture::Gl(ReadTarget(t.key)))?;
        self.front = Some(t);
        self.painter.stats.swaps += 1;
        Ok(())
    }
}

#[cfg(all(test, target_os = "linux", feature = "gles"))]
#[allow(dead_code)]
#[path = "../../../Serica-Rust/tools/reference/gles_egl.rs"]
pub(crate) mod test_egl;

#[cfg(all(test, target_os = "linux", feature = "gles"))]
#[test]
#[ignore = "requires a surfaceless EGL context"]
fn only_retired_video_textures_are_refreshed() {
    let _egl = test_egl::Offscreen::open(None).unwrap();
    let mut renderer = unsafe { Renderer::attach(2, 2) }.unwrap();
    let p = &mut renderer.painter;
    let image = |value| {
        Arc::new(Bitmap {
            width: 2,
            height: 2,
            rgba: Arc::from([value; 16]),
        })
    };
    let held = image(1);
    let first = p.video_texture(&held).unwrap();
    p.batch += 1;
    let second = p.video_texture(&image(2)).unwrap();
    assert_ne!(first, second);
    p.batch += 1;
    let last = image(77);
    assert_eq!(p.video_texture(&last).unwrap(), second);
    assert_eq!(p.video_texture(&last).unwrap(), second);
    assert_eq!(p.bytes, 32);
    assert_eq!(p.stats.image_uploads, 3);
    drop(held);
    p.end();
    assert_eq!(p.bytes, 16);
    // Verify the pixel replacement, not just the GL name.
    let gl = &p.device.gl;
    unsafe {
        let f = gl.create_framebuffer().unwrap();
        gl.bind_framebuffer(gl::FRAMEBUFFER, Some(f));
        gl.framebuffer_texture_2d(
            gl::FRAMEBUFFER,
            gl::COLOR_ATTACHMENT0,
            gl::TEXTURE_2D,
            Some(second),
            0,
        );
        let mut rgba = [0; 16];
        gl.read_pixels(
            0,
            0,
            2,
            2,
            gl::RGBA,
            gl::UNSIGNED_BYTE,
            gl::PixelPackData::Slice(Some(&mut rgba)),
        );
        gl.bind_framebuffer(gl::FRAMEBUFFER, None);
        gl.delete_framebuffer(f);
        assert_eq!(rgba, [77; 16]);
    }
}
