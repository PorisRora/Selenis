// SPDX-License-Identifier: GPL-3.0-or-later
//! Prove that a suffix replaces every pixel before acquiring actor textures.
//! Only the GLES paint list is shortened. The full published layer list stays
//! live for scripts, input, timing, storage and the other transition endpoint.
use crate::paint::{Item, SourceData};
use selenis_runtime::{Bitmap, Blend, Rect, Source};
use std::sync::{Arc, Weak};

const MAX_GAPS: usize = 32;
const ALPHA_CACHE: usize = 16;
#[derive(Default)]
pub(super) struct Coverage {
    opacity: Vec<(Weak<Bitmap>, bool)>,
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Area {
    left: i32,
    top: i32,
    right: i32,
    bottom: i32,
}

impl Area {
    fn subtract(self, b: Self, rest: &mut Vec<Self>) {
        let left = self.left.max(b.left);
        let top = self.top.max(b.top);
        let right = self.right.min(b.right);
        let bottom = self.bottom.min(b.bottom);
        if left >= right || top >= bottom {
            rest.push(self);
            return;
        }
        if self.top < top {
            rest.push(Self {
                bottom: top,
                ..self
            });
        }
        if self.bottom > bottom {
            rest.push(Self {
                top: bottom,
                ..self
            });
        }
        if self.left < left {
            rest.push(Self {
                top,
                bottom,
                right: left,
                ..self
            });
        }
        if self.right > right {
            rest.push(Self {
                top,
                bottom,
                left: right,
                ..self
            });
        }
    }
}

fn footprint(item: &Item, w: i32, h: i32) -> Option<Area> {
    let d = &item.cmd;
    let t = d.transform;
    if d.blend != Blend::Normal
        || d.opacity != 1.0
        || d.shader.is_some()
        || d.shader_id.is_some()
        || d.mask.is_some()
        || item.mask.is_some()
        || !matches!(
            d.source,
            Source::Solid(_) | Source::Image(_) | Source::Pixels(_) | Source::SavedImage(_, _)
        )
        || t.b != 0.0
        || t.c != 0.0
        || t.a == 0.
        || t.d == 0.
    {
        return None;
    }
    // Keep only whole logical pixels strictly inside the projected edges.
    // The bound leaves ample room to the nearest centre even on ES2.
    let q = item.quad();
    if !q
        .iter()
        .all(|&(x, y)| x.abs() <= 32768. && y.abs() <= 32768.)
    {
        return None;
    }
    let (x0, y0) = q[0];
    let (x1, y1) = q[3];
    let mut a = Area {
        left: (x0.min(x1).ceil() as i32).max(0),
        top: (y0.min(y1).ceil() as i32).max(0),
        right: (x0.max(x1).floor() as i32).min(w),
        bottom: (y0.max(y1).floor() as i32).min(h),
    };
    if let Some(Rect {
        x,
        y,
        width,
        height,
    }) = d.clip
    {
        // Restrict to integral stage clips: device::Shader and the CPU
        // reference round fractional scissor origins differently.
        if ![x, y, width, height]
            .iter()
            .all(|v| v.abs() <= 32768. && v.fract() == 0.)
        {
            return None;
        }
        a.left = a.left.max(x as i32);
        a.top = a.top.max(y as i32);
        a.right = a.right.min((x + width) as i32);
        a.bottom = a.bottom.min((y + height) as i32);
    }
    (a.right > a.left && a.bottom > a.top).then_some(a)
}
impl Coverage {
    fn opaque(&mut self, data: &SourceData, budget: &mut usize) -> bool {
        let image = match data {
            SourceData::Solid => return true,
            SourceData::Bitmap(image) => image,
            _ => return false,
        };
        if let Some((_, opaque)) = self
            .opacity
            .iter()
            .find(|(owner, _)| std::ptr::eq(owner.as_ptr(), Arc::as_ptr(image)))
        {
            return *opaque;
        }
        if image.rgba.len() > *budget {
            return false;
        }
        *budget -= image.rgba.len();
        let opaque =
            !image.rgba.is_empty() && image.rgba.as_chunks::<4>().0.iter().all(|p| p[3] == 255);
        if self.opacity.len() == ALPHA_CACHE {
            self.opacity.retain(|(w, _)| w.strong_count() != 0);
            if self.opacity.len() == ALPHA_CACHE {
                self.opacity.remove(0);
            }
        }
        self.opacity.push((Arc::downgrade(image), opaque));
        opaque
    }

    pub fn start(&mut self, items: &[Item], width: u32, height: u32) -> usize {
        let Some(first) = items
            .iter()
            .position(|i| matches!(i.data, SourceData::Actor(_)))
        else {
            return 0;
        };
        // Custom effects may inspect previous surfaces. Never elide their
        // producers or their validation merely because the final pass is opaque.
        if items.iter().any(|i| {
            matches!(i.data, SourceData::Group(_))
                || i.cmd.shader.is_some()
                || i.cmd.shader_id.is_some()
        }) {
            return 0;
        }
        let (w, h) = (width as i32, height as i32);
        let mut budget = 24 << 20;
        let full = Area {
            left: 0,
            top: 0,
            right: w,
            bottom: h,
        };
        // A visible-list video is also a timing cue. Do not discard its
        // first display request under an opaque panel. NEXT is never scanned.
        let preserve_video = |start: usize| {
            items[..start]
                .iter()
                .position(|item| matches!(item.data, SourceData::Video(_)))
                .unwrap_or(start)
        };
        // Check stage-sized sheets first; changing labels need no alpha scan.
        let candidates = || {
            items
                .iter()
                .enumerate()
                .skip(first + 1)
                .rev()
                .filter_map(|(i, item)| footprint(item, w, h).map(|a| (i, a, &item.data)))
        };
        for (i, a, data) in candidates() {
            if a == full && self.opaque(data, &mut budget) {
                return preserve_video(i);
            }
        }
        let mut holes = vec![full];
        let mut rest = Vec::new();
        for (i, a, data) in candidates().take(128) {
            if a == full || !self.opaque(data, &mut budget) {
                continue;
            }
            rest.clear();
            for hole in &holes {
                hole.subtract(a, &mut rest);
                if rest.len() > MAX_GAPS {
                    return 0;
                }
            }
            if rest.is_empty() {
                return preserve_video(i);
            }
            std::mem::swap(&mut rest, &mut holes);
        }
        0
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use selenis_runtime::{Affine, Draw};
    fn panel(width: u32, top: f32) -> Item {
        let bounds = Rect {
            x: 0.,
            y: 0.,
            width: width as f32,
            height: 4.,
        };
        let cmd = Draw {
            id: "sheet".into(),
            source: Source::Solid(0),
            bounds,
            transform: Affine {
                tx: top,
                ..Default::default()
            },
            crop: None,
            clip: None,
            opacity: 1.,
            tint: 0xffffff,
            negative: false,
            grayscale: false,
            blend: Blend::Normal,
            mask: None,
            mask_step: 0,
            mask_vague: -1,
            shader: None,
            shader_id: None,
            shader_parameters: Default::default(),
            shader_textures: Default::default(),
        };
        Item {
            cmd: Arc::new(cmd),
            crop: None,
            data: SourceData::Solid,
            mask: None,
            samplers: None,
            bounds,
            rgb: [1.; 3],
        }
    }
    fn actor() -> Item {
        let mut a = panel(8, 0.);
        Arc::make_mut(&mut a.cmd).source = Source::Emote(1);
        a.data = SourceData::Actor(1);
        a
    }
    #[test]
    fn hidden_video_still_receives_first_display_before_the_menu() {
        let video = || {
            let mut item = panel(8, 0.);
            Arc::make_mut(&mut item.cmd).source = Source::Video("video:2".into());
            item.data = SourceData::Video("video:2".into());
            item
        };
        let mut c = Coverage::default();
        assert_eq!(c.start(&[actor(), video(), panel(8, 0.)], 8, 4), 1);
        assert_eq!(
            c.start(&[video(), actor(), panel(4, 0.), panel(4, 4.)], 8, 4),
            0
        );
    }
    #[test]
    fn a_child_cannot_occlude_the_stage_outside_its_group() {
        let mut group = panel(8, 0.);
        let d = Arc::make_mut(&mut group.cmd);
        d.source = Source::Group(1);
        d.opacity = 0.5;
        group.data = SourceData::Group(1);
        assert_eq!(
            Coverage::default().start(&[actor(), group, panel(8, 0.)], 8, 4),
            0
        );
    }
    #[test]
    fn disjoint_sheets_and_single_pixel_gaps() {
        let mut c = Coverage::default();
        assert_eq!(c.start(&[actor(), panel(4, 0.), panel(4, 4.)], 8, 4), 1);
        assert_eq!(c.start(&[actor(), panel(4, 0.), panel(4, 4.01)], 8, 4), 0);
        let mut s = panel(8, 0.);
        Arc::make_mut(&mut s.cmd).clip = Some(Rect {
            x: 0.,
            y: 0.,
            width: 7.,
            height: 4.,
        });
        assert_eq!(c.start(&[actor(), s], 8, 4), 0);
        assert_eq!(c.start(&[actor(), panel(8, 0.), actor()], 8, 4), 1);
    }
    #[test]
    fn opacity_is_bound_to_exact_bitmap_and_compositing() {
        let mut c = Coverage::default();
        for (alpha, want) in [(255, 1), (254, 0), (255, 1)] {
            let mut v = vec![255; 8 * 4 * 4];
            v[7] = alpha;
            let mut s = panel(8, 0.);
            s.data = SourceData::Bitmap(Arc::new(Bitmap {
                width: 8,
                height: 4,
                rgba: v.into(),
            }));
            Arc::make_mut(&mut s.cmd).source = Source::Image("menu".into());
            assert_eq!(c.start(&[actor(), s], 8, 4), want);
        }
        for j in 0..7 {
            let mut s = panel(8, 0.);
            let d = Arc::make_mut(&mut s.cmd);
            match j {
                0 => d.opacity = 0.9999,
                1 => d.mask = Some("mask".into()),
                2 => d.blend = Blend::Multiply,
                3 => d.blend = Blend::ColorKey(0),
                4 => d.transform.b = 0.01,
                5 => d.shader_id = Some("blur".into()),
                _ => d.blend = Blend::Add,
            }
            assert_eq!(c.start(&[actor(), s], 8, 4), 0);
        }
    }
}
