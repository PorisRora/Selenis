// SPDX-License-Identifier: GPL-3.0-or-later
//! Private launcher bridge. The embeddable player does not load or resolve a
//! launcher class; it keeps its existing 14-method JNI interface.
use jni::{
    objects::{JByteArray, JClass},
    JNIEnv,
};
use std::{
    panic::{catch_unwind, AssertUnwindSafe},
    path::PathBuf,
};

fn bytes(env: &mut JNIEnv<'_>, field: &JByteArray<'_>, max: usize) -> Result<Vec<u8>, String> {
    if field.is_null() || env.get_array_length(field).map_err(|e| e.to_string())? as usize > max {
        return Err("invalid save transfer argument".to_owned());
    }
    env.convert_byte_array(field).map_err(|e| e.to_string())
}
fn path(env: &mut JNIEnv<'_>, field: &JByteArray<'_>) -> Result<PathBuf, String> {
    String::from_utf8(bytes(env, field, 8192)?)
        .map(PathBuf::from)
        .map_err(|e| e.to_string())
}

#[no_mangle]
pub extern "system" fn Java_org_selenis_player_SaveManager_nativeCommitImport(
    mut env: JNIEnv<'_>,
    _class: JClass<'_>,
    dest: JByteArray<'_>,
    staged: JByteArray<'_>,
    members: JByteArray<'_>,
) {
    let reason = match catch_unwind(AssertUnwindSafe(|| -> Result<(), String> {
        let store = path(&mut env, &dest)?;
        let stage = path(&mut env, &staged)?;
        let plan = bytes(&mut env, &members, 32 << 20)?;
        selenis_content::import_isolated_saves(&store, &stage, &plan).map_err(|e| e.to_string())
    })) {
        Ok(Ok(())) => return,
        Ok(Err(reason)) => reason,
        Err(_) => "unexpected save transfer failure".into(),
    };
    if matches!(env.exception_check(), Ok(false)) {
        let _ = env.throw_new("java/io/IOException", reason);
    }
}
