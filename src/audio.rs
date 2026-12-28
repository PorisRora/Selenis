// SPDX-License-Identifier: GPL-3.0-or-later
//! Media time has one owner at a time: device writes when a stream is live,
//! otherwise the same mixer consumes elapsed virtual time without an output.
pub use selenis_media::{MediaHost, SAMPLE_RATE};

// An intentional stop can be followed by an immediate foreground frame.
// A worker that already failed cleared its flag and must keep its backoff.
#[cfg(any(target_os = "android", test))]
fn request_stop(live: &std::sync::atomic::AtomicBool, retry: &mut Option<std::time::Instant>) {
    if live.swap(false, std::sync::atomic::Ordering::AcqRel) {
        *retry = None;
    }
}

#[cfg(target_os = "android")]
pub(crate) mod device {
    use super::*;
    use selenis_media::MixStatus;
    use std::{
        ffi::c_void,
        ptr,
        sync::{
            atomic::{AtomicBool, Ordering},
            Arc,
        },
        thread::{self, JoinHandle},
        time::{Duration, Instant},
    };
    type Raw = *mut c_void;
    const PCM_I16: i32 = 1;
    const LOW_LATENCY: i32 = 12;
    const NONE: i32 = 10;

    #[link(name = "aaudio")]
    unsafe extern "C" {
        fn AAudio_createStreamBuilder(builder: *mut Raw) -> i32;
        fn AAudioStreamBuilder_delete(builder: Raw) -> i32;
        fn AAudioStreamBuilder_setFormat(builder: Raw, format: i32);
        fn AAudioStreamBuilder_setChannelCount(builder: Raw, channels: i32);
        fn AAudioStreamBuilder_setSampleRate(builder: Raw, rate: i32);
        fn AAudioStreamBuilder_setPerformanceMode(builder: Raw, mode: i32);
        fn AAudioStreamBuilder_openStream(builder: Raw, stream: *mut Raw) -> i32;
        fn AAudioStream_getSampleRate(stream: Raw) -> i32;
        fn AAudioStream_getChannelCount(stream: Raw) -> i32;
        fn AAudioStream_getFormat(stream: Raw) -> i32;
        fn AAudioStream_requestStart(stream: Raw) -> i32;
        fn AAudioStream_requestStop(stream: Raw) -> i32;
        fn AAudioStream_getXRunCount(stream: Raw) -> i32;
        fn AAudioStream_close(stream: Raw) -> i32;
        fn AAudioStream_write(
            stream: Raw,
            buffer: *const c_void,
            frames: i32,
            timeout_ns: i64,
        ) -> i32;
    }
    struct Stream(Raw);
    impl Stream {
        // Builder and stream are created, used and closed on one worker.
        fn open(mode: i32) -> Option<Self> {
            unsafe {
                let mut builder = ptr::null_mut();
                if AAudio_createStreamBuilder(&mut builder) != 0 || builder.is_null() {
                    return None;
                }
                AAudioStreamBuilder_setFormat(builder, PCM_I16);
                AAudioStreamBuilder_setSampleRate(builder, SAMPLE_RATE as i32);
                AAudioStreamBuilder_setChannelCount(builder, 2);
                AAudioStreamBuilder_setPerformanceMode(builder, mode);
                let mut raw = ptr::null_mut();
                let status = AAudioStreamBuilder_openStream(builder, &mut raw);
                AAudioStreamBuilder_delete(builder);
                if status != 0 || raw.is_null() {
                    return None;
                }
                let stream = Self(raw);
                if AAudioStream_getFormat(raw) != PCM_I16
                    || AAudioStream_getSampleRate(raw) != SAMPLE_RATE as i32
                    || AAudioStream_getChannelCount(raw) != 2
                    || AAudioStream_requestStart(raw) != 0
                {
                    return None;
                }
                Some(stream)
            }
        }
        fn pump(&self, mixer: &MediaHost, active: &AtomicBool) {
            let mut samples = [0i16; 960];
            let mut zeros = 0;
            let (mut blocks, mut recovered, mut missed, mut starved) = (0u64, 0u64, 0u64, 0u64);
            let mut peak_lock_wait_us = 0;
            let mut failure = None;
            // SAFETY: this worker owns the live stream until pump returns.
            let before = unsafe { AAudioStream_getXRunCount(self.0) };
            'output: while active.load(Ordering::Acquire) {
                let (status, waited) = mixer.mix_for_writer(&mut samples);
                if let Some(delay) = waited {
                    recovered += 1;
                    peak_lock_wait_us = peak_lock_wait_us.max(delay.as_micros());
                }
                match status {
                    MixStatus::Busy | MixStatus::Poisoned => {
                        missed += 1;
                        break;
                    }
                    MixStatus::Ready => {}
                    MixStatus::Starved => starved += 1,
                }
                blocks += 1;
                let mut tail = samples.as_slice();
                while !tail.is_empty() && active.load(Ordering::Acquire) {
                    // SAFETY: exactly two i16 channels per frame. On return the
                    // device no longer borrows the input. Never hold a lock here.
                    let n = unsafe {
                        AAudioStream_write(
                            self.0,
                            tail.as_ptr().cast(),
                            (tail.len() / 2) as i32,
                            50_000_000,
                        )
                    };
                    if n < 0 || n as usize > tail.len() / 2 {
                        failure = Some(n);
                        break 'output;
                    }
                    if n == 0 {
                        zeros += 1;
                        if zeros == 4 {
                            failure = Some(0);
                            break 'output;
                        }
                        continue;
                    }
                    tail = &tail[n as usize * 2..];
                    zeros = 0;
                }
            }
            // SAFETY: the worker still owns the open stream. Log once, off the write path.
            let after = unsafe { AAudioStream_getXRunCount(self.0) };
            let xruns = (before >= 0 && after >= before).then(|| after - before);
            let warn =
                failure.is_some() || missed != 0 || starved != 0 || xruns.is_some_and(|x| x > 0);
            crate::android::log(if warn { 5 } else { 4 }, &format!(
                "audio blocks={blocks} recovered={recovered} missed={missed} starved={starved} xruns={xruns:?} write_error={failure:?} peak_lock_wait_us={peak_lock_wait_us}"
            ));
        }
    }
    impl Drop for Stream {
        fn drop(&mut self) {
            unsafe {
                AAudioStream_requestStop(self.0);
                AAudioStream_close(self.0);
            }
        }
    }
    struct Worker {
        flag: Arc<AtomicBool>,
        thread: JoinHandle<()>,
    }
    struct Live {
        media: Arc<MediaHost>,
        flag: Arc<AtomicBool>,
    }
    impl Drop for Live {
        fn drop(&mut self) {
            self.flag.store(false, Ordering::Release);
            self.media.set_output_active(false)
        }
    }
    pub(crate) struct Device {
        media: Arc<MediaHost>,
        running: Option<Worker>,
        retry: Option<Instant>,
    }
    impl Device {
        pub fn new(media: Arc<MediaHost>) -> Self {
            Self {
                media,
                running: None,
                retry: None,
            }
        }
        pub fn active(&self) -> bool {
            self.running
                .as_ref()
                .is_some_and(|w| w.flag.load(Ordering::Acquire))
        }
        pub fn stop(&mut self) {
            if let Some(w) = self.running.take() {
                request_stop(&w.flag, &mut self.retry);
                if w.thread.join().is_err() {
                    super::warn("output worker ended unexpectedly")
                }
            }
        }
        pub fn ensure(&mut self) {
            if self.active() {
                return;
            }
            self.stop();
            if self.retry.is_some_and(|t| t > Instant::now()) {
                return;
            }
            self.retry = Some(Instant::now() + Duration::from_secs(1));
            let media = self.media.clone();
            let flag = Arc::new(AtomicBool::new(true));
            let active = flag.clone();
            // Reserve audio time while opening. Without this, the first
            // samples could be discarded by the headless clock before open.
            // Live releases the reservation on failure or disconnection.
            self.media.set_output_active(true);
            let worker = thread::Builder::new()
                .name("SelenisAudio".into())
                .spawn(move || {
                    let _live = Live {
                        media: media.clone(),
                        flag: active.clone(),
                    };
                    let Some(stream) = Stream::open(LOW_LATENCY).or_else(|| Stream::open(NONE))
                    else {
                        super::warn("no 48 kHz stereo PCM16 stream available");
                        return;
                    };
                    stream.pump(&media, &active)
                });
            match worker {
                Ok(thread) => {
                    self.running = Some(Worker { flag, thread });
                }
                Err(_) => {
                    self.media.set_output_active(false);
                    super::warn("could not start audio worker")
                }
            }
        }
    }
    impl Drop for Device {
        fn drop(&mut self) {
            self.stop()
        }
    }
}
#[cfg(target_os = "android")]
fn warn(reason: &str) {
    crate::android::log(5, reason)
}

#[cfg(test)]
mod tests {
    use super::request_stop;
    use std::{
        sync::atomic::{AtomicBool, Ordering},
        time::{Duration, Instant},
    };

    #[test]
    fn pause_allows_immediate_reopen_but_reaping_a_dead_worker_does_not() {
        let flag = AtomicBool::new(true);
        let until = Instant::now() + Duration::from_secs(1);
        let mut retry = Some(until);
        request_stop(&flag, &mut retry);
        assert!(!flag.load(Ordering::Acquire));
        assert_eq!(retry, None);

        let mut failed = Some(until);
        request_stop(&flag, &mut failed);
        assert_eq!(failed, Some(until));
    }
}
