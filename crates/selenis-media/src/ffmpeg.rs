// SPDX-License-Identifier: GPL-3.0-or-later
//! The only Rust FFI boundary for media. Native objects and buffers are
//! released on this serial producer before its resource callback is dropped.
use super::*;
use std::{
    ffi::{c_char, c_int, c_void},
    io::{Read, Seek, SeekFrom},
    panic::{catch_unwind, AssertUnwindSafe},
    ptr::{self, NonNull},
    slice,
};

pub(super) struct Ffmpeg;

#[repr(C)]
#[derive(Default)]
struct Info {
    width: c_int,
    height: c_int,
    audio: c_int,
    duration_us: i64,
}
#[repr(C)]
struct Unit {
    bytes: *const u8,
    length: usize,
    pts_us: i64,
    duration_us: i64,
}
type ReadCallback = unsafe extern "C" fn(*mut c_void, *mut u8, c_int) -> c_int;
type SeekCallback = unsafe extern "C" fn(*mut c_void, i64, c_int) -> i64;
unsafe extern "C" {
    fn sel_av_open(
        opaque: *mut c_void,
        read: ReadCallback,
        seek: SeekCallback,
        role: c_int,
        info: *mut Info,
        out: *mut *mut c_void,
    ) -> c_int;
    fn sel_av_next(decoder: *mut c_void, output: *mut Unit, audio: c_int) -> c_int;
    fn sel_av_audio_cursor(
        decoder: *mut c_void,
        opaque: *mut c_void,
        read: ReadCallback,
        seek: SeekCallback,
    ) -> c_int;
    fn sel_av_close(decoder: *mut c_void);
    fn sel_av_error(code: c_int, dst: *mut c_char, size: usize) -> c_int;
}
struct Reader {
    stream: ResourceStream,
    failed: bool,
}

const EOF: c_int = -541478725; // FFmpeg AVERROR_EOF
const IO_ERROR: c_int = -5;
const INVALID: i64 = -22;
unsafe extern "C" fn read(opaque: *mut c_void, dst: *mut u8, size: c_int) -> c_int {
    if opaque.is_null() || dst.is_null() || size <= 0 {
        return IO_ERROR;
    }
    // SAFETY: Native owns no Rust state. AVIO uses the pinned box only for a
    // synchronous call while the producer holds exclusive access to this session.
    let input = unsafe { &mut *opaque.cast::<Reader>() };
    let result = catch_unwind(AssertUnwindSafe(|| {
        // AVIO can seek back into its buffer after a short read or an EOF
        // probe. Bytes past the actual read still belong to that cache.
        let remaining = input.stream.len() - input.stream.stream_position()?;
        let n = remaining
            .min(size as u64)
            .min(selenis_content::STREAM_CHUNK as u64) as usize;
        if n == 0 {
            return Ok(0);
        }
        // SAFETY: AVIO supplies size writable bytes, potentially uninitialized.
        // ResourceStream fills the requested in-bounds prefix or returns an
        // error. Initialize only that prefix before handing it to Read::read.
        let data = unsafe {
            dst.write_bytes(0, n);
            slice::from_raw_parts_mut(dst, n)
        };
        input.stream.read(data)
    }));
    match result {
        Ok(Ok(0)) => EOF,
        Ok(Ok(n)) => n as c_int,
        _ => {
            input.failed = true;
            IO_ERROR
        }
    }
}
unsafe extern "C" fn seek(opaque: *mut c_void, offset: i64, whence: c_int) -> i64 {
    if opaque.is_null() {
        return INVALID;
    }
    // SAFETY: same single-owner callback contract as read.
    let input = unsafe { &mut *opaque.cast::<Reader>() };
    match catch_unwind(AssertUnwindSafe(|| {
        if whence & 0x10000 != 0 {
            return input.stream.len() as i64;
        }
        let pos = match whence & !0x20000 {
            0 if offset >= 0 => SeekFrom::Start(offset as u64),
            1 => SeekFrom::Current(offset),
            2 => SeekFrom::End(offset),
            _ => return INVALID,
        };
        input.stream.seek(pos).map_or(INVALID, |n| n as i64)
    })) {
        Ok(pos) => pos,
        Err(_) => {
            input.failed = true;
            i64::from(IO_ERROR)
        }
    }
}
fn failure(code: c_int) -> String {
    let mut bytes = [0u8; 192];
    // SAFETY: the bridge receives a writable byte extent, never a Rust string.
    let rc = unsafe { sel_av_error(code, bytes.as_mut_ptr().cast(), bytes.len()) };
    if rc < 0 {
        return format!("FFmpeg error {code}");
    }
    let end = bytes.iter().position(|&b| b == 0).unwrap_or(bytes.len());
    format!("FFmpeg {code}: {}", String::from_utf8_lossy(&bytes[..end]))
}
struct Session {
    handle: NonNull<c_void>,
    input: Box<Reader>,
    cursor: Option<Box<Reader>>,
    info: VideoMetadata,
}
// SAFETY: Session exclusively owns the FFmpeg state and heap-stable reader.
// The worker becomes its sole owner after setup. Callbacks are synchronous and
// the decoder has no thread-local output device or platform surface.
unsafe impl Send for Session {}
impl Drop for Session {
    fn drop(&mut self) {
        // SAFETY: successful open transferred exactly one owned handle to us.
        unsafe {
            sel_av_close(self.handle.as_ptr());
        }
    }
}
impl VideoSource for Ffmpeg {
    fn open(&self, stream: ResourceStream, role: VideoRole) -> Result<Box<dyn VideoDecoder>> {
        if stream.is_empty() {
            return Err("empty video stream".into());
        }
        let mut input = Box::new(Reader {
            stream,
            failed: false,
        });
        let mut raw = Info::default();
        let mut ptr = ptr::null_mut();
        let kind = match role {
            VideoRole::Fullscreen => 0,
            VideoRole::Layer => 1,
            VideoRole::Alpha => 2,
        };
        // SAFETY: the Box's allocation remains stable until native close.
        // All native failure paths free the partially initialized context.
        let rc = unsafe {
            sel_av_open(
                ptr::from_mut(&mut *input).cast(),
                read,
                seek,
                kind,
                &mut raw,
                &mut ptr,
            )
        };
        if rc < 0 {
            return Err(failure(rc));
        }
        let handle = NonNull::new(ptr).ok_or("FFmpeg returned no decoder")?;
        let info = VideoMetadata {
            width: raw.width as u32,
            height: raw.height as u32,
            duration_us: (raw.duration_us > 0).then_some(raw.duration_us as u64),
            has_audio: raw.audio != 0,
        };
        let session = Session {
            handle,
            cursor: None,
            input,
            info,
        };
        if session.input.failed {
            return Err("failed to read video header".into());
        }
        session.info.pixels()?;
        Ok(Box::new(session))
    }
}
impl VideoDecoder for Session {
    fn metadata(&self) -> VideoMetadata {
        self.info
    }
    fn next(&mut self) -> Result<VideoUnit> {
        let info = self.info;
        self.next_view()?.into_owned(info)
    }
    fn next_view(&mut self) -> Result<VideoView<'_>> {
        self.read_unit(false)?
            .ok_or_else(|| "unexpected audio lookahead result".into())
    }
    fn supports_audio_pull(&self) -> bool {
        true
    }
    fn next_audio(&mut self) -> Result<AudioPull> {
        let info = self.info;
        Ok(match self.read_unit(true)? {
            None => AudioPull::Drained,
            Some(view) => AudioPull::Unit(view.into_owned(info)?),
        })
    }
}
impl Session {
    fn read_unit(&mut self, audio: bool) -> Result<Option<VideoView<'_>>> {
        let mut unit = Unit {
            bytes: ptr::null(),
            length: 0,
            pts_us: 0,
            duration_us: 0,
        };
        // SAFETY: handle is live and uniquely held until Drop. All borrowed
        // output bytes are copied or converted before another native call.
        let kind = unsafe { sel_av_next(self.handle.as_ptr(), &mut unit, c_int::from(audio)) };
        if self.input.failed || self.cursor.as_ref().is_some_and(|c| c.failed) {
            return Err("mounted video read failed".into());
        }
        if kind < 0 {
            return Err(failure(kind));
        }
        if kind == 0 {
            return Ok(Some(VideoView::Owned(VideoUnit::End)));
        }
        if kind == 5 {
            return Ok(None);
        }
        if kind == 6 {
            if !audio || self.cursor.is_some() {
                return Err("unexpected packet reservation failure".into());
            }
            let mut stream = self.input.stream.clone();
            stream.seek(SeekFrom::Start(0)).map_err(|e| e.to_string())?;
            let mut cursor = Box::new(Reader {
                stream,
                failed: false,
            });
            // SAFETY: a second positional cursor has its own heap-stable callback
            // state. The worker owns both readers until sel_av_close returns.
            let rc = unsafe {
                sel_av_audio_cursor(
                    self.handle.as_ptr(),
                    ptr::from_mut(&mut *cursor).cast(),
                    read,
                    seek,
                )
            };
            if rc < 0 {
                return Err(failure(rc));
            }
            self.cursor = Some(cursor);
            return self.read_unit(true);
        }
        if unit.bytes.is_null()
            || unit.length == 0
            || unit.length > 64 << 20
            || unit.duration_us < 0
        {
            return Err("invalid native video output extent".into());
        }
        // SAFETY: on success the C bridge owns a live allocation with this
        // initialized length and keeps it stable until next or close.
        let bytes = unsafe { slice::from_raw_parts(unit.bytes, unit.length) };
        let pts_us = unit.pts_us;
        let duration_us = unit.duration_us as u64;
        match kind {
            1 if bytes.len() == self.info.pixels()? * 4 => Ok(VideoView::Rgba {
                pts_us,
                duration_us,
                bytes,
            }),
            2 => Ok(VideoView::Yuv420 {
                pts_us,
                duration_us,
                planes: bytes,
            }),
            3 if bytes.len() == self.info.pixels()? => Ok(VideoView::Luma {
                pts_us,
                duration_us,
                coverage: bytes,
            }),
            4 if bytes.len() <= 65536 * 4 && bytes.len() % 4 == 0 => {
                let stereo = bytes
                    .as_chunks::<2>()
                    .0
                    .iter()
                    .copied()
                    .map(i16::from_ne_bytes)
                    .collect();
                Ok(VideoView::Owned(VideoUnit::Audio { pts_us, stereo }))
            }
            _ => Err("unknown native video output type or extent".into()),
        }
        .map(Some)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn avio_preserves_cached_bytes_after_short_reads_and_eof_probes() {
        let resources = Resources::from_memory([("body", b"abc".to_vec())]).unwrap();
        let mut reader = Reader {
            stream: resources.open("body").unwrap().unwrap(),
            failed: false,
        };
        let opaque = ptr::from_mut(&mut reader).cast();
        let mut buf = *b"previous";
        let size = buf.len() as c_int;
        // SAFETY: mock AVIO receives the live reader and its writable array
        // only for the duration of each synchronous callback.
        unsafe {
            assert_eq!(read(opaque, buf.as_mut_ptr(), size), 3);
            assert_eq!(&buf, b"abcvious");
            assert_eq!(seek(opaque, 0, 0x10000), 3);
            assert_eq!(read(opaque, buf.as_mut_ptr(), size), EOF);
            assert_eq!(&buf, b"abcvious");
            assert_eq!(seek(opaque, -2, 2), 1);
            assert_eq!(read(opaque, buf.as_mut_ptr(), size), 2);
            assert_eq!(&buf, b"bccvious");
            assert_eq!(seek(opaque, 4, 0), INVALID);
            assert_eq!(read(opaque, buf.as_mut_ptr(), size), EOF);
            assert_eq!(&buf, b"bccvious");
        }
        assert!(!reader.failed);
    }
}
