// SPDX-License-Identifier: GPL-3.0-or-later
//! Single-head decoding for bindSurfaceAsync. The VM still owns ordering,
//! error delivery, pins and cancellation. Never speculate across loose files.
use super::{parse_limited, Image, Images};
use selenis_content::ResourceStream;
use std::{
    sync::{
        atomic::{AtomicBool, Ordering},
        mpsc::{sync_channel, Receiver, SyncSender, TryRecvError, TrySendError},
        Arc,
    },
    thread::{Builder, JoinHandle},
};

pub(super) struct Work {
    pub source: ResourceStream,
    pub result: SyncSender<Option<Image>>,
    pub cancelled: Arc<AtomicBool>,
    pub claimed: Option<Arc<AtomicBool>>,
    pub limit: usize,
}
struct Pending {
    request: String,
    key: String,
    result: Receiver<Option<Image>>,
    // A cancelled head can still occupy the bounded mailbox. Retry on a
    // later tick instead of turning its replacement into a synchronous bind.
    unsent: Option<Vec<Work>>,
    ready: Option<Image>,
    cancelled: Arc<AtomicBool>,
}
impl Drop for Pending {
    fn drop(&mut self) {
        self.cancelled.store(true, Ordering::Release);
    }
}
#[derive(Default)]
pub(super) struct Worker {
    pending: Option<Pending>,
    sender: Option<SyncSender<Vec<Work>>>,
    thread: Option<JoinHandle<()>>,
}

pub(super) const SOURCE_LIMIT: usize = 16 << 20;
const PIXEL_LIMIT: usize = 32 << 20;

impl Worker {
    pub(super) fn busy(&self) -> bool {
        self.pending.is_some()
    }
    pub(super) fn offer(&mut self, unsent: &mut Option<Vec<Work>>) -> bool {
        if !self.ensure_worker() {
            return false;
        }
        let Some(batch) = unsent.take() else {
            return true;
        };
        let Some(tx) = &self.sender else {
            return false;
        };
        match tx.try_send(batch) {
            Ok(()) => true,
            Err(TrySendError::Full(batch)) => {
                // An older, cancelled job can still be in the mailbox.
                // Do not wait for it or lose the new request.
                *unsent = Some(batch);
                true
            }
            Err(TrySendError::Disconnected(_)) => false,
        }
    }
    fn ensure_worker(&mut self) -> bool {
        if self.sender.is_some() {
            return true;
        }
        let (tx, rx) = sync_channel::<Vec<Work>>(1);
        let Ok(thread) = Builder::new().name("SelenisImage".into()).spawn(move || {
            while let Ok(group) = rx.recv() {
                for job in group {
                    if job.cancelled.load(Ordering::Acquire)
                        || job
                            .claimed
                            .as_ref()
                            .is_some_and(|a| a.swap(true, Ordering::AcqRel))
                    {
                        continue;
                    }
                    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                        let data = job.source.read_all(SOURCE_LIMIT).ok()?;
                        if job.cancelled.load(Ordering::Acquire) {
                            return None;
                        }
                        parse_limited(&data, job.limit).ok()
                    }))
                    .unwrap_or(None);
                    let _ = job.result.send(result);
                }
            }
        }) else {
            return false;
        };
        self.thread = Some(thread);
        self.sender = Some(tx);
        true
    }
    fn schedule(&mut self, request: &str, key: String, source: ResourceStream) {
        if self
            .pending
            .as_ref()
            .is_some_and(|p| p.key == key && p.request == request)
        {
            return;
        }
        self.cancel();
        if source.len() > SOURCE_LIMIT as u64 {
            return;
        }
        if !self.ensure_worker() {
            return;
        }
        let cancelled = Arc::new(AtomicBool::new(false));
        let (result, ready) = sync_channel(1);
        let job = Work {
            limit: PIXEL_LIMIT,
            claimed: None,
            source,
            result,
            cancelled: cancelled.clone(),
        };
        self.pending = Some(Pending {
            request: request.to_owned(),
            key,
            result: ready,
            unsent: Some(vec![job]),
            ready: None,
            cancelled,
        });
        self.submit();
    }
    fn submit(&mut self) {
        let Some(batch) = self.pending.as_mut().and_then(|p| p.unsent.take()) else {
            return;
        };
        let mut work = Some(batch);
        if !self.offer(&mut work) {
            self.cancel();
        } else if let Some(head) = &mut self.pending {
            head.unsent = work;
        }
    }
    /// Only the matching asynchronous bind may delay queue consumption.
    /// The owning thread still resolves candidates and publishes in script order.
    pub(super) fn poll_pending(&mut self, request: &str) -> bool {
        if self.pending.as_ref().is_none_or(|p| p.request != request) {
            return false;
        }
        self.submit();
        let Some(head) = &mut self.pending else {
            return false;
        };
        if head.ready.is_some() {
            return false;
        }
        match head.result.try_recv() {
            Err(TryRecvError::Empty) => return true,
            Ok(Some(image)) => head.ready = Some(image),
            // A failed bounded preview must not mask a valid larger image
            // or the next suffix. Keep the ordinary resolver's error policy.
            Ok(None) | Err(TryRecvError::Disconnected) => self.cancel(),
        }
        false
    }
    pub(super) fn cancel(&mut self) {
        self.pending = None;
    }
    pub(super) fn take(&mut self, key: &str) -> Option<Image> {
        if self.pending.as_ref()?.key != key {
            return None;
        }
        let mut head = self.pending.take()?;
        if head.unsent.is_some() {
            return None;
        }
        // Explicit first use can demand the image before its async bind
        // finishes. The queue poll above never blocks on this receive.
        head.ready
            .take()
            .or_else(|| head.result.recv().ok().flatten())
    }
}
impl Drop for Worker {
    fn drop(&mut self) {
        self.cancel();
        self.sender.take();
        if let Some(t) = self.thread.take() {
            let _ = t.join();
        }
    }
}
impl Images {
    pub(crate) fn prefetch_pending(&mut self, request: &str) -> bool {
        self.worker.poll_pending(request)
    }
    pub(crate) fn prefetch(&mut self, base: Option<&str>) {
        if let Some(path) = base {
            for suffix in selenis_runtime::SURFACE_SUFFIXES {
                let key = format!("{path}{suffix}");
                if key.len() > 1024 || self.cache.contains(&key) {
                    break;
                }
                if !self.resources.contains(&key) {
                    continue;
                }
                let Some(stream) = self.resources.fixed_stream(&key) else {
                    break;
                };
                self.worker.schedule(path, key, stream);
                return;
            }
        }
        self.worker.cancel();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use selenis_content::Resources;
    #[test]
    fn restore_hint_is_bounded_invisible_and_scoped_to_its_own_job() {
        use std::collections::BTreeSet;
        let pixels: Vec<_> = (0..400 * 400 * 4).map(|v| (v % 251) as u8).collect();
        let large = selenis_content::encode_slot_png(&pixels, 400, 400).unwrap();
        let small = selenis_content::encode_slot_png(&pixels[..4], 1, 1).unwrap();
        let invalid = vec![0u8; 300 << 10];
        let resources = Resources::from_memory([
            ("z.png", large.clone()),
            ("p.png", small),
            ("broken.png", invalid),
        ])
        .unwrap();
        let mut images = Images::new(Arc::new(resources), 16 << 20);
        let keys = BTreeSet::from([
            Arc::from("z.png"),
            Arc::from("p.png"),
            Arc::from("broken.png"),
        ]);
        assert!(images
            .prepare_restore(&BTreeSet::from([Arc::from("p.png")]))
            .is_none());
        images.prefetch(Some("p"));
        assert!(images.prepare_restore(&keys).is_none());
        assert_eq!(images.worker.pending.as_ref().unwrap().key, "p.png");
        images.prefetch(None);
        let first = images.prepare_restore(&keys).unwrap();
        assert!(images.restore.is_some());
        assert_eq!(images.stats(), (0, 0));
        assert_eq!(images.retained_bytes(), 0);
        images.end_restore(&first);
        assert!(first.load(Ordering::Acquire));
        assert!(images.worker.pending.is_none());
        let second = images.prepare_restore(&keys).unwrap();
        images.end_restore(&first);
        assert!(!second.load(Ordering::Acquire));
        let loaded = images.get("z.png", false).unwrap().unwrap();
        assert_eq!(loaded.rgba.as_ref(), pixels);
        assert_eq!(images.stats(), (0, 1));
        assert!(images
            .prepare_restore(&BTreeSet::from([Arc::from("z.png")]))
            .is_none());
        images.prefetch(Some("p"));
        images.end_restore(&second);
        assert_eq!(images.worker.pending.as_ref().unwrap().key, "p.png");
        images.prefetch(None);
        assert!(images.prepare_restore(&keys).is_none());
        let error = images.get("broken.png", false).unwrap_err();
        assert!(error.starts_with("decode broken.png:"));
        assert_eq!(images.stats(), (0, 1));
    }

    #[test]
    fn loose_overrides_are_not_opened_early() {
        let root =
            std::env::temp_dir().join(format!("selenis-restore-loose-{}", std::process::id()));
        std::fs::create_dir(&root).unwrap();
        let file = root.join("a.png");
        std::fs::write(&file, vec![0; 300 << 10]).unwrap();
        let loose = Resources::from_directory(&root, "").unwrap();
        let mut images = Images::new(Arc::new(loose), 1 << 20);
        assert!(images
            .prepare_restore(&[Arc::from("a.png")].into_iter().collect())
            .is_none());
        std::fs::remove_file(file).unwrap();
        std::fs::remove_dir(root).unwrap();
    }

    #[test]
    fn prefetch_never_publishes_a_cancelled_or_invalid_bitmap() {
        let mut data = Vec::new();
        {
            let mut e = png::Encoder::new(&mut data, 3, 1);
            e.set_color(png::ColorType::Grayscale);
            e.write_header()
                .unwrap()
                .write_image_data(&[0, 70, 255])
                .unwrap();
        }
        let resources = Resources::from_memory([
            ("x.png", data.clone()),
            ("broken.png", vec![0u8; 9]),
            ("y.png", data),
        ])
        .unwrap();
        let mut images = Images::new(Arc::new(resources), 1 << 20);
        images.prefetch(Some("x"));
        assert_eq!(images.worker.pending.as_ref().unwrap().key, "x.png");
        assert_eq!(images.stats(), (0, 0));
        images.prefetch(None);
        assert!(images.worker.pending.is_none());
        let base = images.get("x.png", false).unwrap().unwrap();
        images.prefetch(Some("broken"));
        assert!(images.get("broken.png", false).is_err());
        images.prefetch(Some("y.png"));
        assert!(images.get("absent.png", false).unwrap().is_none());
        let result = images.get("y.png", false).unwrap().unwrap();
        assert_eq!(result.rgba, base.rgba);
        assert!(images.worker.pending.is_none());
        images.prefetch(Some("y"));
        assert!(images.worker.pending.is_none());
        images.prefetch(Some("missing"));
        assert_eq!(images.stats(), (0, 2));
    }

    #[test]
    fn a_slow_head_is_polled_until_ready_and_never_published_twice() {
        let (tx, rx) = sync_channel(1);
        let mut worker = Worker {
            pending: Some(Pending {
                request: "picture".into(),
                key: "picture.png".into(),
                result: rx,
                unsent: None,
                ready: None,
                cancelled: Arc::new(AtomicBool::new(false)),
            }),
            sender: None,
            thread: None,
        };
        assert!(!worker.poll_pending("other"));
        assert!(worker.poll_pending("picture"));
        let pixels = Arc::from([1u8, 2, 3, 4]);
        assert!(tx.send(Some(Image::new(1, 1, pixels, false))).is_ok());
        assert!(!worker.poll_pending("picture"));
        assert!(!worker.poll_pending("picture"));
        assert!(worker.take("other.png").is_none());
        assert_eq!(
            &*worker.take("picture.png").unwrap().main.rgba,
            &[1, 2, 3, 4]
        );
        assert!(worker.take("picture.png").is_none());
    }

    #[test]
    fn restore_demand_can_claim_a_job_behind_a_cancelled_bind() {
        use std::collections::BTreeSet;
        let pixels = vec![44u8; 320 * 320 * 4];
        let png = selenis_content::encode_slot_png(&pixels, 320, 320).unwrap();
        let res = Resources::from_memory([("a.png", png.clone()), ("b.png", png)]).unwrap();
        let mut images = Images::new(Arc::new(res), 4 << 20);
        let (tx, rx) = sync_channel(1);
        // Hold the receiver without running a thread, so the queue cannot drain.
        images.worker.sender = Some(tx);
        images.prefetch(Some("a.png"));
        images.prefetch(None);
        let keys = BTreeSet::from([Arc::from("b.png")]);
        let ticket = images.prepare_restore(&keys).unwrap();
        let image = images.get("b.png", false).unwrap().unwrap();
        assert_eq!(image.rgba.as_ref(), pixels);
        assert!(rx.try_recv().unwrap()[0].cancelled.load(Ordering::Acquire));
        assert_eq!(images.stats(), (0, 1));
        images.end_restore(&ticket);
        assert!(ticket.load(Ordering::Acquire));
    }
    #[test]
    fn an_unsent_replacement_does_not_wait_for_a_cancelled_worker() {
        let res =
            Resources::from_memory([("a", vec![1u8]), ("b", vec![2]), ("c", vec![3])]).unwrap();
        let (tx, rx) = sync_channel(1);
        let mut w = Worker {
            sender: Some(tx),
            pending: None,
            thread: None,
        };
        w.schedule("a", "a".into(), res.fixed_stream("a").unwrap());
        w.schedule("b", "b".into(), res.fixed_stream("b").unwrap());
        assert!(w.poll_pending("b"));
        assert!(w.pending.as_ref().unwrap().unsent.is_some());
        assert!(rx.try_recv().unwrap()[0].cancelled.load(Ordering::Acquire));
        assert!(w.poll_pending("b"));
        let pending = rx.try_recv().unwrap().pop().unwrap();
        w.cancel();
        assert!(pending.cancelled.load(Ordering::Acquire));
        assert!(pending.result.send(None).is_err());
        w.schedule("c", "c".into(), res.fixed_stream("c").unwrap());
        drop(rx);
        assert!(!w.poll_pending("c"));
        assert!(w.pending.is_none());
    }
}
