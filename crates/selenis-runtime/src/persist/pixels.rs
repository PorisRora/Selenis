// SPDX-License-Identifier: GPL-3.0-or-later
//! Edited surfaces are immutable. A BOWS file can hold the bytes once and
//! reference them from CURRENT, NEXT, film keys and frozen transition draws.
//! SR01 remains the format for ordinary saves. Readers unaware of SR02 can
//! replay section 26 without seeing a synthetic pixel reference in SR01.
use super::{checksum, error, BowSaveArchive, Result, Supplement, MAX_BOW, SUPPLEMENT};
use crate::Bitmap;
use std::{collections::BTreeMap, sync::Arc};

pub(super) const PIXEL_STATE: u32 = u32::from_le_bytes(*b"SR02");
const MAX_IMAGES: usize = 8192;

// Keep the existing JSON array of decimal bytes. Batching the numbers avoids
// two virtual writes and a general-purpose integer formatter per state byte.
struct ByteArray<'a>(&'a [u8]);
impl serde::Serialize for ByteArray<'_> {
    fn serialize<S: serde::Serializer>(&self, s: S) -> std::result::Result<S::Ok, S::Error> {
        s.serialize_bytes(self.0)
    }
}
pub(super) fn actor_arrays<S: serde::Serializer>(
    states: &BTreeMap<u64, Vec<u8>>,
    s: S,
) -> std::result::Result<S::Ok, S::Error> {
    s.collect_map(states.iter().map(|(&id, v)| (id, ByteArray(v))))
}
struct StateFormatter;
impl serde_json::ser::Formatter for StateFormatter {
    fn write_byte_array<W: std::io::Write + ?Sized>(
        &mut self,
        w: &mut W,
        bytes: &[u8],
    ) -> std::io::Result<()> {
        const DIGITS: [([u8; 4], usize); 256] = {
            let mut table = [([0; 4], 0); 256];
            let mut i = 0;
            while i < 256 {
                let n = i as u8;
                table[i] = (
                    [b'0' + n / 100, b'0' + (n / 10) % 10, b'0' + (n % 10), b','],
                    if n >= 100 {
                        0
                    } else if n >= 10 {
                        1
                    } else {
                        2
                    },
                );
                i += 1;
            }
            table
        };
        w.write_all(b"[")?;
        let mut chunk = [0u8; 2048];
        for (i, part) in bytes.chunks(512).enumerate() {
            let mut pos = 0;
            for &n in part {
                let (digits, first) = DIGITS[n as usize];
                chunk[pos..pos + 4 - first].copy_from_slice(&digits[first..]);
                pos += 4 - first;
            }
            if (i + 1) * 512 >= bytes.len() {
                pos -= 1;
            }
            w.write_all(&chunk[..pos])?;
        }
        w.write_all(b"]")
    }
}

pub(super) fn encode(mut extra: Supplement<super::SaveGame<'_>>) -> Result<(u32, Vec<u8>)> {
    let mut ids = BTreeMap::new();
    let mut surfaces: Vec<Arc<Bitmap>> = Vec::new();
    let mut bytes = 16;
    if extra.game.scene.has_edited_pixels() {
        extra.game.scene.to_mut().visit_pixels(|image| {
            let ptr = Arc::as_ptr(image);
            let index = match ids.get(&ptr) {
                Some(&id) => id,
                None => {
                    if surfaces.len() == MAX_IMAGES || image.rgba.len() + 8 > MAX_BOW - bytes {
                        return Err("edited surfaces exceed BOW budget".into());
                    }
                    bytes += 8 + image.rgba.len();
                    let index = surfaces.len() as u32;
                    surfaces.push(image.clone());
                    ids.insert(ptr, index);
                    index
                }
            };
            // This reserved shape never reaches a live scene or the native sections.
            *image = Arc::new(Bitmap {
                width: 0,
                height: index,
                rgba: Arc::from([]),
            });
            Ok(())
        })?;
    }
    let hint = extra
        .actor_states
        .values()
        .map(Vec::len)
        .sum::<usize>()
        .saturating_mul(3);
    // CURRENT and NEXT are written independently even if some of their
    // immutable nodes coincide. Reserve for both without cloning either tree.
    let estimate = hint
        .saturating_add(extra.game.scene.snapshot_reserve())
        .saturating_add(4096)
        .min(2 << 20);
    let mut payload = Vec::with_capacity(estimate);
    if !surfaces.is_empty() {
        payload.reserve(bytes);
        payload.extend_from_slice(&extra.native_stamp.to_le_bytes());
        payload.extend_from_slice(&(surfaces.len() as u32).to_le_bytes());
        for image in &surfaces {
            payload.extend_from_slice(&image.width.to_le_bytes());
            payload.extend_from_slice(&image.height.to_le_bytes());
            payload.extend_from_slice(&image.rgba);
        }
    }
    // The JSON tail is self-delimiting. Cap writes before allocating more
    // than the archive can contain, including actor state and trace data.
    struct Limit<'a>(&'a mut Vec<u8>);
    impl std::io::Write for Limit<'_> {
        fn write(&mut self, bytes: &[u8]) -> std::io::Result<usize> {
            if bytes.len() > MAX_BOW - self.0.len() {
                return Err(std::io::Error::other("runtime state exceeds BOW budget"));
            }
            self.0.extend_from_slice(bytes);
            Ok(bytes.len())
        }
        fn flush(&mut self) -> std::io::Result<()> {
            Ok(())
        }
    }
    let mut json = serde_json::Serializer::with_formatter(Limit(&mut payload), StateFormatter);
    serde::Serialize::serialize(&extra, &mut json).map_err(error)?;
    Ok((
        if surfaces.is_empty() {
            SUPPLEMENT
        } else {
            PIXEL_STATE
        },
        payload,
    ))
}

fn take<const N: usize>(input: &mut &[u8]) -> Result<[u8; N]> {
    let Some((head, remaining)) = input.split_first_chunk::<N>() else {
        return Err("truncated surface table".into());
    };
    *input = remaining;
    Ok(*head)
}

fn decode_state(input: &[u8]) -> Result<Supplement> {
    // Borrow the NEXT span only inside this call. No archive bytes or Lua
    // references escape into the live runtime.
    let state: Supplement<super::Game<crate::scene::SavedScene<'_>>> =
        serde_json::from_slice(input).map_err(error)?;
    let game = state
        .game
        .try_map_scene(|wire| wire.restore(input, &state.shared, &state.shared_listeners))?;
    Ok(Supplement {
        game,
        clock: state.clock,
        native_stamp: state.native_stamp,
        shared: state.shared,
        shared_listeners: state.shared_listeners,
        actor_states: state.actor_states,
        actor_clocks: state.actor_clocks,
        save_aliases: state.save_aliases,
    })
}

pub(super) fn decode(a: &BowSaveArchive) -> Result<Option<Supplement>> {
    if let Some(sec) = a.find_section(SUPPLEMENT) {
        let extra = decode_state(&sec.payload)?;
        return Ok((extra.native_stamp == checksum(a)).then_some(extra));
    }
    let Some(sec) = a.find_section(PIXEL_STATE) else {
        return Ok(None);
    };
    let mut input = sec.payload.as_slice();
    let stamp = u64::from_le_bytes(take(&mut input)?);
    if stamp != checksum(a) {
        return Ok(None);
    }
    let count = u32::from_le_bytes(take(&mut input)?) as usize;
    if !(1..=MAX_IMAGES).contains(&count) {
        return Err("invalid surface count".into());
    }
    let mut images = Vec::with_capacity(count);
    for _ in 0..count {
        let width = u32::from_le_bytes(take(&mut input)?);
        let height = u32::from_le_bytes(take(&mut input)?);
        if !(1..=8192).contains(&width) || !(1..=8192).contains(&height) {
            return Err("invalid surface extent".into());
        }
        let (plane, tail) = input
            .split_at_checked((width * height * 4) as usize)
            .ok_or("truncated edited pixels")?;
        images.push(Arc::new(Bitmap {
            width,
            height,
            rgba: Arc::from(plane),
        }));
        input = tail;
    }
    let mut extra = decode_state(input)?;
    if extra.native_stamp != stamp {
        return Err("inconsistent surface stamp".into());
    }
    extra.game.scene.visit_pixels(|image| {
        if image.width != 0 || !image.rgba.is_empty() {
            return Err("unexpected inline surface".into());
        }
        *image = images
            .get(image.height as usize)
            .ok_or("unknown surface index")?
            .clone();
        Ok(())
    })?;
    Ok(Some(extra))
}

#[cfg(test)]
mod byte_tests {
    use super::*;
    #[test]
    fn identical_decimal_state_bytes_across_all_chunk_boundaries() {
        for n in [0, 1, 255, 256, 511, 512, 513, 1024, 4099] {
            let bytes: Vec<u8> = (0..n).map(|n| n as u8).collect();
            let mut out = Vec::new();
            let mut enc = serde_json::Serializer::with_formatter(&mut out, StateFormatter);
            serde::Serialize::serialize(&ByteArray(&bytes), &mut enc).unwrap();
            assert_eq!(out, serde_json::to_vec(&bytes).unwrap());
            assert_eq!(bytes, serde_json::from_slice::<Vec<u8>>(&out).unwrap());
        }
    }
}
