// SPDX-License-Identifier: GPL-3.0-or-later
//! Android's full-screen MediaDataSource is accessed on platform threads.
//! Keep immutable stream ownership independent from the session registry.
use super::{err, guard};
use crate::{
    movie_state::{clip, Controls, Movies},
    runtime::Result,
};
use jni::{
    objects::{JByteArray, JClass, JObject, JValue},
    sys::{jboolean, jint, jlong},
    JNIEnv,
};
const VIEW: &str = "com/tyranor/runtime/selenis/FullscreenMovie";

impl Movies {
    pub fn sync(
        &self,
        env: &mut JNIEnv<'_>,
        activity: &JObject<'_>,
        old: &mut (i64, bool),
        foreground: bool,
        closing: bool,
    ) -> Result<()> {
        // Java posts to the main looper. Never hold a stream or registry
        // lock across that call. Both messages refer to a single clip token.
        let (id, gain, run, control) = self.presentation(foreground, closing)?;
        if *old != (id, run) && (id != 0 || old.0 != 0) {
            env.call_static_method(
                VIEW,
                "update",
                "(Landroid/app/Activity;JIZZ)V",
                &[
                    JValue::Object(activity),
                    JValue::Long(id),
                    JValue::Int(gain),
                    JValue::Bool(0),
                    JValue::Bool(run as u8),
                ],
            )
            .map_err(err)?;
            *old = (id, run);
        }
        if id != 0 && control != Controls::default() {
            let (left, right, duration) = control.channels.unwrap_or((-1, -1, 0));
            env.call_static_method(
                VIEW,
                "control",
                "(Landroid/app/Activity;JIIIJ)V",
                &[
                    JValue::Object(activity),
                    JValue::Long(id),
                    JValue::Int(left),
                    JValue::Int(right),
                    JValue::Int(duration),
                    JValue::Long(control.seek.unwrap_or(-1)),
                ],
            )
            .map_err(err)?;
        }
        Ok(())
    }
}

#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_FullscreenMovie_sourceSize(
    mut env: JNIEnv<'_>,
    _: JClass<'_>,
    token: jlong,
) -> jlong {
    guard(&mut env, -1, |_| {
        Ok(clip(token).map_or(-1, |c| c.source.len() as i64))
    })
}
#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_FullscreenMovie_sourceRead(
    mut env: JNIEnv<'_>,
    _: JClass<'_>,
    token: jlong,
    position: jlong,
    dst: JByteArray<'_>,
    offset: jint,
    count: jint,
) -> jint {
    guard(&mut env, -1, |env| {
        if position < 0 || offset < 0 || count < 0 || dst.is_null() {
            return Ok(-1);
        }
        if offset
            .checked_add(count)
            .is_none_or(|n| n > env.get_array_length(&dst).unwrap_or(0))
        {
            return Ok(-1);
        }
        if count == 0 {
            return Ok(0);
        }
        let Some(c) = clip(token) else { return Ok(-1) };
        if position as u64 >= c.source.len() {
            return Ok(-1);
        }
        let mut buf = vec![0; (count as usize).min(65536)];
        let n = match c.source.read_at(position as u64, &mut buf) {
            Ok(0) => return Ok(-1),
            Ok(n) => n,
            Err(e) => {
                env.throw_new("java/io/IOException", e.to_string())
                    .map_err(err)?;
                return Ok(-1);
            }
        };
        // SAFETY: jbyte and u8 use the same alignment, size and bit patterns.
        let bytes = unsafe { std::slice::from_raw_parts(buf.as_ptr().cast::<i8>(), n) };
        env.set_byte_array_region(&dst, offset, bytes)
            .map_err(err)?;
        Ok(n as i32)
    })
}
#[no_mangle]
pub extern "system" fn Java_com_tyranor_runtime_selenis_FullscreenMovie_nativeEvent(
    mut env: JNIEnv<'_>,
    _: JClass<'_>,
    token: jlong,
    event: jint,
    w: jint,
    h: jint,
    _audio: jboolean,
    duration: jlong,
    position: jlong,
) {
    guard(&mut env, (), |_| {
        let Some(c) = clip(token) else { return Ok(()) };
        let mut status = c.status.lock().map_err(err)?;
        if !status.playing && !status.paused {
            return Ok(());
        }
        if duration >= 0 {
            status.duration_ms = duration as u64
        }
        if position >= 0 {
            status.position_ms = position as u64
        }
        match event {
            1 => {
                status.width = w.max(0) as u32;
                status.height = h.max(0) as u32;
            }
            2 | 3 => {
                status.playing = false;
                status.paused = false;
                if event == 3 {
                    super::log(5, "system movie decoder error")
                }
            }
            4 | 5 => {
                status.playing = event == 5;
                status.paused = event == 4;
            }
            _ => {}
        }
        Ok(())
    })
}
