// SPDX-License-Identifier: GPL-3.0-or-later
//! Save images are mutable documents, never immutable package cache keys.
use super::{image, Core, Layer, Result, Source};
use crate::{error, Bitmap, Host};
use selenis_content::SaveStore;
use std::{
    cell::RefCell,
    collections::BTreeMap,
    sync::{Arc, Weak},
};

const MAX_LIVE: usize = 64 << 20;
const MAX_FILE: usize = 64 << 20;

// A slot can be replaced outside the player, including by a shared store.
// Match the exact bytes just read. Never infer identity from a filename or
// a timestamp. Only encoded evidence is held strongly, not the pixel buffer.
const MAX_EVIDENCE: usize = 2 << 20;

struct Live {
    pixels: Weak<Bitmap>,
    encoded: Option<Vec<u8>>,
}

/// Charge still-displayed surfaces, including old frames held by a transition.
/// Weak entries cannot keep a slot alive after its last frame is gone.
#[derive(Default)]
pub(crate) struct Thumbnails(RefCell<Vec<Live>>);

impl Thumbnails {
    fn read(&self, store: &SaveStore, host: &dyn Host, key: &str) -> Result<Option<Arc<Bitmap>>> {
        if !is_png(key) || selenis_content::save_key(key).map_err(error)? != key {
            return Err("invalid saved PNG key".into());
        }
        let Some(data) = store.read_bounded(key, MAX_FILE).map_err(error)? else {
            return Ok(None);
        };
        let (width, height) = image::png_size(&data).ok_or("invalid saved PNG header")?;
        image::dimensions(width, height)?;
        let size = width as usize * height as usize * 4;
        let mut live = self.0.borrow_mut();
        let mut used = 0usize;
        let mut encoded = 0usize;
        let mut hit = None;
        live.retain(|entry| {
            if let Some(image) = entry.pixels.upgrade() {
                used = used.saturating_add(image.rgba.len());
                if let Some(prior) = &entry.encoded {
                    encoded += prior.capacity();
                    if hit.is_none() && *prior == data {
                        hit = Some(image);
                    }
                }
                true
            } else {
                false
            }
        });
        if hit.is_some() {
            return Ok(hit);
        }
        if live.len() >= 8192 || used.saturating_add(size) > MAX_LIVE {
            return Err("live save image budget exceeded".into());
        }
        drop(live);
        let pixels = host.decode_saved_png(&data)?;
        image::validate(&pixels)?;
        if (pixels.width, pixels.height) != (width, height) {
            return Err("inconsistent saved image dimensions".into());
        }
        self.0.borrow_mut().push(Live {
            pixels: Arc::downgrade(&pixels),
            encoded: (data.capacity() <= MAX_EVIDENCE.saturating_sub(encoded)).then_some(data),
        });
        Ok(Some(pixels))
    }
}

fn is_png(path: &str) -> bool {
    path.rsplit_once('.')
        .is_some_and(|(_, ext)| ext.eq_ignore_ascii_case("png"))
}

/// Only a path routed into the selected save root may name a saved surface.
/// The scene retains pixels by value of the successful load. A later lyc
/// rereads the slot after an overwrite, never the previous bitmap by name.
pub(super) fn load(c: &Core, request: &str) -> Result<Option<Layer>> {
    let Some(store) = c.saves.as_deref() else {
        return Ok(None);
    };
    let Some(key) = c.paths.save_image_key(request).map_err(error)? else {
        return Ok(None);
    };
    let suffixes: &[&str] = if is_png(&key) {
        &[""]
    } else {
        &[".png", ".PNG"]
    };
    for suffix in suffixes {
        let file = format!("{key}{suffix}");
        if let Some(image) = c.thumbnails.read(store, &*c.host, &file)? {
            let (w, h) = (image.width, image.height);
            return Ok(Some(Layer::new(
                Source::SavedImage(file.into(), image),
                w,
                h,
            )));
        }
    }
    Ok(None)
}

/// Only the relative filename enters the BOWS supplement. CURRENT, NEXT
/// and transition snapshots share a single decode per key on readback.
pub(crate) struct Restore<'a> {
    pub store: Option<&'a SaveStore>,
    pub host: &'a dyn Host,
    pub thumbnails: &'a Thumbnails,
    pub loaded: BTreeMap<Arc<str>, Arc<Bitmap>>,
}
impl Restore<'_> {
    pub fn bind(&mut self, key: &Arc<str>, pixels: &mut Arc<Bitmap>) -> Result<()> {
        if let Some(found) = self.loaded.get(key) {
            *pixels = found.clone();
            return Ok(());
        }
        if self.loaded.len() >= 8192 {
            return Err("too many saved image keys".into());
        }
        let store = self.store.ok_or("save storage unavailable")?;
        if let Some(snapshot) = self.thumbnails.read(store, self.host, key)? {
            *pixels = snapshot;
        } else {
            // A deleted thumbnail must not make an unrelated story unreadable.
            self.host.log(1, "saved screenshot no longer exists");
        }
        self.loaded.insert(key.clone(), pixels.clone());
        Ok(())
    }
}
