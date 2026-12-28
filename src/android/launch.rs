// SPDX-License-Identifier: GPL-3.0-or-later
//! JNI byte arrays are UTF-8. Provider code comes only from the Android host
//! and its native library directory, never from a mounted game.
use super::{err, log};
use crate::{
    host::{HostOptions, Motion},
    model::Provider,
    runtime::Result,
    session::Session,
};
use jni::{
    objects::{JByteArray, JClass, JIntArray, JObject, JObjectArray, JString, JValue},
    JNIEnv,
};
use selenis_content::{detect_pc_touch_compat, PackagedGame, SaveDataPath, SaveStore};
use std::{
    collections::HashSet,
    ffi::CStr,
    fs::File,
    os::fd::FromRawFd,
    path::{Path, PathBuf},
    sync::{Arc, Mutex},
};

pub fn string(env: &JNIEnv<'_>, raw: &JByteArray<'_>, max: usize) -> Result<String> {
    if raw.is_null() {
        return Ok(String::new());
    }
    if env.get_array_length(raw).map_err(err)? as usize > max {
        return Err("JNI string limit".into());
    }
    let v = env.convert_byte_array(raw).map_err(err)?;
    if v.contains(&0) {
        return Err("embedded NUL in text".into());
    }
    String::from_utf8(v).map_err(err)
}
fn documents(
    env: &mut JNIEnv<'_>,
    names: &JObjectArray<'_>,
    fds: &JIntArray<'_>,
) -> Result<Vec<(String, File)>> {
    if names.is_null() && fds.is_null() {
        return Ok(vec![]);
    }
    if names.is_null() || fds.is_null() {
        return Err("incomplete document mount".into());
    }
    let count = env.get_array_length(names).map_err(err)?;
    if !(0..=128).contains(&count) || env.get_array_length(fds).map_err(err)? != count {
        return Err("invalid document count".into());
    }
    let mut values = vec![-1; count as usize];
    env.get_int_array_region(fds, 0, &mut values).map_err(err)?;
    let mut keys = HashSet::with_capacity(values.len());
    let mut result = Vec::with_capacity(values.len());
    for (i, fd) in values.into_iter().enumerate() {
        let name = env.get_object_array_element(names, i as i32).map_err(err)?;
        let name = env.auto_local(JByteArray::from(name));
        let key = string(env, &name, 1024)?;
        if fd < 0
            || matches!(key.as_str(), "" | "." | "..")
            || key.contains(['/', '\\'])
            || !keys.insert(key.clone())
        {
            return Err("bad document descriptor or pack name".into());
        }
        // SAFETY: duplicate while the caller's FD is live. File owns only the
        // duplicate. ResourceStream uses positioned reads, never seek+read.
        let dup = unsafe { libc::fcntl(fd, libc::F_DUPFD_CLOEXEC, 0) };
        if dup < 0 {
            return Err(std::io::Error::last_os_error().to_string());
        }
        result.push((key, unsafe { File::from_raw_fd(dup) }));
    }
    Ok(result)
}
pub fn mount(
    env: &mut JNIEnv<'_>,
    root: &JByteArray<'_>,
    names: &JObjectArray<'_>,
    fds: &JIntArray<'_>,
) -> Result<PackagedGame> {
    let path = string(env, root, 8192)?;
    let game = (!path.is_empty()).then_some(Path::new(&path));
    if game.is_some_and(|p| !p.is_absolute()) {
        return Err("expected absolute game directory".into());
    }
    let handles = documents(env, names, fds)?;
    PackagedGame::mount(game, "ANDROID", &[], handles).map_err(err)
}

struct Binding {
    path: Option<String>,
    loaded: Option<(PathBuf, Arc<Provider>)>,
}
static BINDING: Mutex<Binding> = Mutex::new(Binding {
    path: None,
    loaded: None,
});
fn configure(path: Option<String>) -> bool {
    if path
        .as_ref()
        .is_some_and(|p| !p.is_empty() && !Path::new(p).is_absolute())
    {
        return false;
    }
    let Ok(mut b) = BINDING.lock() else {
        return false;
    };
    if b.path == path {
        return true;
    }
    if let Some((loaded, _)) = &b.loaded {
        let Some(value) = path.filter(|x| !x.is_empty()) else {
            return false;
        };
        let requested = Path::new(&value);
        return loaded == requested
            || matches!((loaded.canonicalize(),requested.canonicalize()),(Ok(a),Ok(b))if a==b);
    }
    b.path = path;
    true
}
/// The Java method serializes direct JNI callers with managed launches.
/// Return value 2 denotes the guarded synchronous native submission.
pub fn set_path(env: &mut JNIEnv<'_>, class: &JClass<'_>, bytes: &JByteArray<'_>) -> Result<bool> {
    const METHOD: &str = "routeDirectNativeSericaPath";
    match env.get_static_method_id(class, METHOD, "([B)I") {
        Ok(_) => {
            let reply = env.call_static_method(class, METHOD, "([B)I", &[JValue::Object(bytes)]);
            match reply.and_then(|v| v.i()) {
                Ok(1) => return Ok(true),
                Ok(2) => (),
                Ok(_) => return Ok(false),
                Err(_) => {
                    env.exception_clear().map_err(err)?;
                    return Ok(false);
                }
            }
        }
        Err(_) => {
            let pending = env.exception_occurred().map_err(err)?;
            if pending.is_null() {
                return Ok(false);
            }
            env.exception_clear().map_err(err)?;
            if !env
                .is_instance_of(&pending, "java/lang/NoSuchMethodError")
                .map_err(err)?
            {
                return Ok(false);
            }
        }
    }
    let path = if bytes.is_null() {
        None
    } else {
        let Ok(path) = string(env, bytes, 4096) else {
            return Ok(false);
        };
        Some(path)
    };
    Ok(configure(path))
}
fn sibling() -> Option<PathBuf> {
    // SAFETY: dladdr fills all fields on success. Copy the path while this
    // function (and thus the containing library) is still loaded.
    unsafe {
        let mut info = std::mem::MaybeUninit::<libc::Dl_info>::zeroed();
        if libc::dladdr(
            sibling as *const () as *const libc::c_void,
            info.as_mut_ptr(),
        ) == 0
        {
            return None;
        }
        let path = info.assume_init().dli_fname;
        if path.is_null() {
            return None;
        }
        let path = Path::new(CStr::from_ptr(path).to_str().ok()?);
        if !path.is_absolute() {
            return None;
        }
        Some(path.parent()?.join("libserica.so"))
    }
}
fn motion(game: &PackagedGame, allow: bool) -> Result<Motion> {
    if !allow {
        return Ok(Motion::Disabled);
    }
    let mut binding = BINDING.lock().map_err(err)?;
    if binding.path.as_deref() == Some("") {
        return Ok(Motion::Disabled);
    }
    if game.resources.first_supported_psb().map_err(err)?.is_none() {
        return Ok(Motion::Deferred);
    }
    if let Some((_, lib)) = &binding.loaded {
        return Ok(Motion::Enabled(lib.clone()));
    }
    let candidates = match &binding.path {
        Some(path) => vec![PathBuf::from(path)],
        None => sibling()
            .into_iter()
            .chain([PathBuf::from("libserica.so")])
            .collect(),
    };
    for path in candidates {
        // SAFETY: path comes from a managed host binding or the native
        // linker namespace, never script or game data.
        if let Ok(lib) = unsafe { Provider::load(&path) } {
            // Do not lock this process to a provider that cannot supply
            // textures to the Android renderer.
            if !lib.has_gles() {
                log(5, "Serica provider lacks GLES support");
                continue;
            }
            binding.loaded = Some((path, lib.clone()));
            return Ok(Motion::Enabled(lib));
        }
    }
    log(
        5,
        "model resources detected but no compatible Serica v1 provider available",
    );
    Ok(Motion::Disabled)
}
fn extra(env: &mut JNIEnv<'_>, intent: &JObject<'_>, key: &str) -> Result<Option<String>> {
    let key = env.new_string(key).map_err(err)?;
    let s = env
        .call_method(
            intent,
            "getStringExtra",
            "(Ljava/lang/String;)Ljava/lang/String;",
            &[JValue::Object(&key)],
        )
        .and_then(|v| v.l())
        .map_err(err)?;
    if s.is_null() {
        return Ok(None);
    }
    let s = JString::from(s);
    let value: String = env.get_string(&s).map_err(err)?.into();
    if value.len() > 4096 || value.contains('\0') {
        return Err("invalid host setting".into());
    }
    Ok(Some(value))
}
fn selected_path(
    env: &mut JNIEnv<'_>,
    intent: &JObject<'_>,
    store: &Path,
    game: &PackagedGame,
) -> Result<SaveDataPath> {
    if let Some(path) = extra(env, intent, "SaveDataPath")? {
        return SaveDataPath::from_host(store, path).map_err(err);
    }
    let root_key = env.new_string("rootUri").map_err(err)?;
    let scoped = env.new_string("scopedSaveDir").map_err(err)?;
    let library = env
        .call_method(
            intent,
            "hasExtra",
            "(Ljava/lang/String;)Z",
            &[JValue::Object(&root_key)],
        )
        .and_then(|v| v.z())
        .map_err(err)?;
    let private = env
        .call_method(
            intent,
            "getBooleanExtra",
            "(Ljava/lang/String;Z)Z",
            &[JValue::Object(&scoped), JValue::Bool(0)],
        )
        .and_then(|v| v.z())
        .map_err(err)?;
    if library && !private && game.directory.is_absolute() {
        return SaveDataPath::from_host(
            store,
            game.directory.to_str().ok_or("invalid library path")?,
        )
        .map_err(err);
    }
    SaveDataPath::select(store, "save").map_err(err)
}
pub fn create(
    env: &mut JNIEnv<'_>,
    view: &JObject<'_>,
    game: PackagedGame,
    store: &JByteArray<'_>,
    allow: bool,
) -> Result<Session> {
    let intent = env
        .call_method(view, "getIntent", "()Landroid/content/Intent;", &[])
        .and_then(|v| v.l())
        .map_err(err)?;
    if intent.is_null() {
        return Err("missing launch intent".into());
    }
    let root = PathBuf::from(string(env, store, 8192)?);
    if !root.is_absolute() {
        return Err("expected absolute save root".into());
    }
    let path = selected_path(env, &intent, &root, &game)?;
    let pc_touch = match extra(env, &intent, "org.selenis.player.PC_TOUCH_COMPAT")?.as_deref() {
        Some("off") => false,
        Some("on") => true,
        _ => detect_pc_touch_compat(&game.resources, &game.boot, game.packs.len(), &game.display)
            .map_err(err)?,
    };
    let motion = motion(&game, allow)?;
    let saves = SaveStore::open_native_saves(path.store_root(), path.directory()).map_err(err)?;
    let options = HostOptions {
        motion,
        pc_touch,
        path: Some(path),
        ..Default::default()
    };
    let mirror = if matches!(&options.motion, Motion::Enabled(_))
        && game
            .directory
            .file_name()
            .and_then(|s| s.to_str())
            .is_some_and(|s| s.len() == 64 && s.bytes().all(|x| x.is_ascii_hexdigit()))
        && game
            .directory
            .parent()
            .and_then(Path::file_name)
            .and_then(|s| s.to_str())
            == Some("game-mounts")
    {
        let root = env
            .call_method(view, "getNoBackupFilesDir", "()Ljava/io/File;", &[])
            .and_then(|v| v.l())
            .map_err(err)?;
        if root.is_null() {
            false
        } else {
            let p = env
                .call_method(&root, "getAbsolutePath", "()Ljava/lang/String;", &[])
                .and_then(|v| v.l())
                .map_err(err)?;
            let j = JString::from(p);
            let path: String = env.get_string(&j).map_err(err)?.into();
            Path::new(&path)
                .join("game-mounts")
                .canonicalize()
                .ok()
                .is_some_and(|root| game.directory.parent() == Some(root.as_path()))
        }
    } else {
        false
    };
    let session = Session::start(game, Some(Arc::new(saves)), options, "android")?;
    if mirror {
        session.host.actors()?.allow_private_mirror();
    }
    Ok(session)
}
