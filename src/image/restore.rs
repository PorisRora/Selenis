// SPDX-License-Identifier: GPL-3.0-or-later
//! A restore can mention several large, independent tiles. The same image
//! worker as bindSurfaceAsync gets a bounded set of *immutable* hints. A hint
//! is neither a lookup result nor a pin. Only the VM's normal get() can publish it.
use super::prefetch::{Work, SOURCE_LIMIT};
use super::{length, Image, Images};
use selenis_content::ResourceStream;
use std::{
    collections::{BTreeMap, BTreeSet},
    sync::{
        atomic::{AtomicBool, Ordering},
        mpsc::{sync_channel, Receiver},
        Arc,
    },
};

const HEAD: usize = 4096;
const SURFACE: usize = 64 << 20;
const WINDOW: usize = 96 << 20;
const BATCH: usize = 8;

struct Entry {
    claimed: Arc<AtomicBool>,
    rx: Receiver<Option<Image>>,
}
pub(super) struct Restore {
    cancelled: Arc<AtomicBool>,
    jobs: BTreeMap<Arc<str>, Entry>,
    unsent: Option<Vec<Work>>,
}
impl Drop for Restore {
    fn drop(&mut self) {
        self.cancelled.store(true, Ordering::Release);
    }
}
impl Restore {
    pub(super) fn demand(
        &mut self,
        key: &str,
        worker: &mut super::prefetch::Worker,
    ) -> Option<Image> {
        if self.unsent.is_some() && !worker.busy() {
            worker.offer(&mut self.unsent);
        }
        let entry = self.jobs.remove(key)?;
        // Whoever claims the work first decodes it. Synchronous use never
        // waits behind another tile and never races a second decoder.
        if !entry.claimed.swap(true, Ordering::AcqRel) {
            return None;
        }
        entry.rx.recv().ok().flatten()
    }
}

// This is only a reservation estimate. Every job runs the ordinary decoder
// with this exact byte ceiling. Truncated or unusual headers use normal demand.
fn extent(bytes: &[u8]) -> Option<usize> {
    if bytes.starts_with(b"\x89PNG\r\n\x1a\n\0\0\0\rIHDR") {
        let word = |n| Some(u32::from_be_bytes(bytes.get(n..n + 4)?.try_into().ok()?));
        return length(word(16)?, word(20)?).ok();
    }
    let mut src = bytes.strip_prefix(&[0xff, 0xd8])?;
    let word = |s: &[u8]| Some(u16::from_be_bytes(s.get(..2)?.try_into().ok()?));
    while let Some((&0xff, rest)) = src.split_first() {
        let (&marker, segment) = rest.split_first()?;
        if marker == 0xff {
            src = rest;
            continue;
        }
        // Sequential JPEG only. A progressive decode could require a large
        // coefficient store in addition to the output allocation.
        if marker == 0xc0 && word(segment)? >= 8 && *segment.get(2)? == 8 {
            return length(
                word(segment.get(5..)?)?.into(),
                word(segment.get(3..)?)?.into(),
            )
            .ok();
        }
        if !matches!(marker, 0xe0..=0xef | 0xc4 | 0xdb | 0xdd | 0xfe) {
            return None;
        }
        let count = usize::from(word(segment)?);
        if count < 2 {
            return None;
        }
        src = segment.get(count..)?;
    }
    None
}

struct Candidate {
    key: Arc<str>,
    source: ResourceStream,
    pixels: usize,
}
impl Candidate {
    fn bytes(&self) -> usize {
        self.pixels + self.source.len() as usize
    }
}

impl Images {
    pub(crate) fn prepare_restore(&mut self, keys: &BTreeSet<Arc<str>>) -> Option<Arc<AtomicBool>> {
        if self.worker.busy() || self.restore.is_some() || keys.len() > 4096 {
            return None;
        }
        let mut budget = self.cache.headroom().min(WINDOW);
        if budget < 512 << 10 {
            return None;
        }
        let mut input: Vec<_> = keys
            .iter()
            .filter(|k| k.len() <= 1024 && !self.cache.contains(k.as_ref()))
            .filter_map(|k| Some((k, self.resources.fixed_stream(k)?)))
            .filter(|(_, s)| (64 << 10..=SOURCE_LIMIT as u64).contains(&s.len()))
            .collect();
        // At most 64 KiB of advisory reads, regardless of archive contents.
        input.sort_by_key(|(_, s)| std::cmp::Reverse(s.len()));
        let mut candidates = Vec::new();
        let mut header = [0u8; HEAD];
        for (key, source) in input.into_iter().take(16) {
            if source.read_at(0, &mut header).ok() != Some(HEAD) {
                continue;
            }
            let Some(pixels) = extent(&header) else {
                continue;
            };
            if !(256 << 10..=SURFACE).contains(&pixels) {
                continue;
            }
            let candidate = Candidate {
                key: Arc::clone(key),
                source,
                pixels,
            };
            if candidate.bytes() <= budget {
                candidates.push(candidate);
            }
        }
        candidates.sort_by(|a, b| b.pixels.cmp(&a.pixels).then_with(|| a.key.cmp(&b.key)));
        // For similarly sized tiles, leave the earliest resource for the VM
        // and start its neighbour. Both can then decode in parallel.
        if candidates.len() > 1
            && candidates[0].key < candidates[1].key
            && candidates[1].pixels >= candidates[0].pixels / 2
        {
            candidates.swap(0, 1);
        }
        let cancelled = Arc::new(AtomicBool::new(false));
        let mut jobs = Vec::new();
        let mut ticket = Restore {
            cancelled: cancelled.clone(),
            jobs: BTreeMap::new(),
            unsent: None,
        };
        for candidate in candidates {
            if candidate.bytes() > budget {
                continue;
            }
            budget -= candidate.bytes();
            let (result, rx) = sync_channel(1);
            let claimed = Arc::new(AtomicBool::new(false));
            ticket.jobs.insert(
                candidate.key,
                Entry {
                    claimed: claimed.clone(),
                    rx,
                },
            );
            jobs.push(Work {
                source: candidate.source,
                result,
                cancelled: cancelled.clone(),
                limit: candidate.pixels,
                claimed: Some(claimed),
            });
            if jobs.len() == BATCH {
                break;
            }
        }
        if jobs.is_empty() {
            return None;
        }
        ticket.unsent = Some(jobs);
        if !self.worker.offer(&mut ticket.unsent) {
            return None;
        }
        self.restore = Some(ticket);
        Some(cancelled)
    }
    pub(crate) fn end_restore(&mut self, ticket: &Arc<AtomicBool>) {
        if self
            .restore
            .as_ref()
            .is_some_and(|p| Arc::ptr_eq(&p.cancelled, ticket))
        {
            self.restore = None;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use selenis_content::Resources;
    #[test]
    fn dimensions_are_a_bound_not_permission_to_publish() {
        let mut jpeg = vec![
            255, 216, 255, 225, 0, 4, 2, 3, 255, 192, 0, 17, 8, 16, 0, 16, 0,
        ];
        assert_eq!(extent(&jpeg), Some(64 << 20));
        jpeg[15] = 14;
        assert_eq!(extent(&jpeg), Some(56 << 20));
        jpeg[9] = 194;
        assert_eq!(extent(&jpeg), None);
        jpeg[9] = 192;
        jpeg[5] = 1;
        assert_eq!(extent(&jpeg), None);
        for n in 0..jpeg.len() {
            assert_eq!(extent(&jpeg[..n]), None);
        }
    }

    #[test]
    fn demand_can_overtake_or_adopt_a_claimed_tile_without_reordering_publication() {
        let pixels: Vec<_> = (0..320 * 320 * 4)
            .map(|i| (i * 39 + i / 37) as u8)
            .collect();
        let png = selenis_content::encode_slot_png(&pixels, 320, 320).unwrap();
        let keys = BTreeSet::from([Arc::<str>::from("one.png"), Arc::from("two.png")]);
        let resources =
            Arc::new(Resources::from_memory([("one.png", png.clone()), ("two.png", png)]).unwrap());
        let mut images = Images::new(resources.clone(), 4 << 20);
        let ticket = images.prepare_restore(&keys).unwrap();
        assert_eq!(images.restore.as_ref().unwrap().jobs.len(), 2);
        assert_eq!(images.retained_bytes(), 0);
        for key in ["two.png", "one.png"] {
            let a = images.get(key, false).unwrap().unwrap();
            assert_eq!(&*a.rgba, pixels);
            assert!(Arc::ptr_eq(&a, &images.get(key, false).unwrap().unwrap()));
        }
        assert_eq!(images.stats(), (2, 2));
        images.end_restore(&ticket);
        assert!(ticket.load(Ordering::Acquire));
        let mut tiny = Images::new(resources, 128 << 10);
        assert!(tiny.prepare_restore(&keys).is_none());
    }
    #[test]
    fn failed_hint_keeps_synchronous_error_and_clear_retires_ticket() {
        let mut bogus = vec![0u8; 128 << 10];
        bogus[..24].copy_from_slice(b"\x89PNG\r\n\x1a\n\0\0\0\rIHDR\0\0\x04\0\0\0\x04\0");
        let res = Arc::new(Resources::from_memory([("x.png", bogus)]).unwrap());
        let mut images = Images::new(res, 8 << 20);
        let expected = images.get("x.png", false).unwrap_err();
        let ticket = images
            .prepare_restore(&BTreeSet::from([Arc::from("x.png")]))
            .unwrap();
        assert_eq!(images.get("x.png", false).unwrap_err(), expected);
        images.clear();
        assert!(ticket.load(Ordering::Acquire));
        assert_eq!(images.retained_bytes(), 0);
    }
}
