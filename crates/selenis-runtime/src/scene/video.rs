// SPDX-License-Identifier: GPL-3.0-or-later
//! A transition owns its previous pixels, not the lifetime of a decoder.
use super::{Draws, Layer, Scene, Source};
use crate::{Bitmap, Host};
use std::sync::Arc;

impl Scene {
    pub(super) fn freeze_previous(
        &self,
        mut sample: impl FnMut(&str) -> Option<Arc<Bitmap>>,
    ) -> Draws {
        if let Some(origin) = &self.load_origin {
            return origin.draws.clone();
        }
        let mut out = self.frame();
        for i in 0..out.len() {
            let Source::Video(channel) = &out[i].source else {
                continue;
            };
            if let Some(picture) = sample(channel) {
                Arc::make_mut(&mut Arc::make_mut(&mut out)[i]).source = Source::Pixels(picture);
            }
        }
        out
    }

    pub(crate) fn hold_replaced(&mut self, key: &str, old: Arc<Bitmap>) {
        // The newly started decoder may reuse the same channel before [flip].
        // NEXT already owns its new layer. Only detach uses of the old instance.
        let owned = |l: &Layer| matches!(&l.source, Some(Source::Video(v)) if &**v==key);
        if !self.current.values().any(|l| owned(l)) {
            return;
        }
        for layer in Arc::make_mut(&mut self.current)
            .values_mut()
            .filter(|l| owned(l))
        {
            Arc::make_mut(layer).source = Some(Source::Pixels(old.clone()));
        }
        self.dirty = true;
    }

    /// Compatibility with hosts implementing only media/playback. The
    /// Android production host has the real dimensions before onLoad.
    pub(crate) fn resolve_video_sizes(&mut self, host: &dyn Host) {
        if !self.awaiting_extents {
            return;
        }
        self.awaiting_extents = false;
        let update = |node: &mut Arc<Layer>| {
            let Some((x, y)) = node.pending_extent else {
                return;
            };
            let n = Arc::make_mut(node);
            n.pending_extent = None;
            let Some(Source::Video(key)) = &n.source else {
                return;
            };
            let info = host.playback(key);
            if info.width > 0 && info.height > 0 {
                n.width = info.width as f32;
                n.height = info.height as f32;
                if x {
                    n.ax = n.width / 2.;
                }
                if y {
                    n.ay = n.height / 2.;
                }
            }
        };
        let next = Arc::make_mut(&mut self.next);
        for (id, live) in Arc::make_mut(&mut self.current) {
            if live.pending_extent.is_none() {
                continue;
            }
            let shared = next.get_mut(id).filter(|v| Arc::ptr_eq(v, live));
            update(live);
            if let Some(v) = shared {
                *v = live.clone();
            }
        }
        for node in next.values_mut() {
            update(node);
        }
        self.invalidate();
    }
}
