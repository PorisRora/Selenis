// SPDX-License-Identifier: GPL-3.0-or-later
//! Game-side ownership for an optional, separately loaded animation provider.
//! The ABI crate supplies data layouts only. No linking to renderer internals.
use libloading::Library;
use selenis_content::{resource_key, Resources};
use selenis_runtime::{Arg, Bitmap, Emote, Result};
use serica_abi as abi;
use std::{
    collections::HashMap,
    ffi::c_void,
    path::Path,
    sync::{Arc, Weak},
    thread::{self, ThreadId},
};

pub const PLAYER_VERSION: &str = "Selenis PSB v4\nPlayer E-5";

pub struct Provider {
    api: &'static abi::Api,
    // Library lifetime is at least that of every handle and call using the table.
    _library: Library,
}
impl Provider {
    /// # Safety
    /// The path must be trusted by the application. The library must implement
    /// the documented Serica v1 ABI and not retain pointers across calls.
    pub unsafe fn load(path: &Path) -> Result<Arc<Self>> {
        let library = Library::new(path).map_err(|e| format!("open Serica: {e}"))?;
        let get = *library
            .get::<abi::Entry>(abi::SYMBOL)
            .map_err(|_| "Serica entry missing")?;
        let addr = get();
        if addr.is_null() || !addr.cast::<abi::Api>().is_aligned() {
            return Err("invalid Serica header".into());
        }
        let h = &*addr;
        if h.version != abi::VERSION || (h.size as usize) < std::mem::size_of::<abi::Api>() {
            return Err(format!(
                "unsupported Serica ABI {} of size {}",
                h.version, h.size
            ));
        }
        let api = &*addr.cast::<abi::Api>();
        Ok(Arc::new(Self {
            api,
            _library: library,
        }))
    }
    pub fn has_gles(&self) -> bool {
        supports_surface(self.api.header.features)
    }
    fn status(&self, code: i32) -> Result<()> {
        if code == abi::OK {
            return Ok(());
        }
        // SAFETY: diagnostics are stable until another provider call.
        let span = unsafe { (self.api.last_error)() };
        let msg = unsafe { data(span, 512) }
            .and_then(|s| std::str::from_utf8(s).ok())
            .unwrap_or("diagnostic unavailable");
        Err(format!("Serica {code}: {msg}"))
    }
}
unsafe fn data<'a>(s: abi::Span, limit: usize) -> Option<&'a [u8]> {
    if s.len == 0 {
        return Some(&[]);
    }
    if s.len > limit || s.data.is_null() {
        return None;
    }
    Some(std::slice::from_raw_parts(s.data, s.len))
}
#[derive(Default)]
struct Reply {
    args: Vec<Arg>,
    state: Option<Vec<u8>>,
    bad: bool,
}
impl Reply {
    fn sink(&mut self) -> abi::Sink {
        abi::Sink {
            ctx: std::ptr::from_mut(self).cast(),
            emit: Some(emit),
        }
    }
}
// SAFETY: called synchronously, only while the owner has lent its Reply to a
// provider call. The provider does not retain the pointer or reenter the VM.
unsafe extern "C" fn emit(ctx: *mut c_void, a: abi::Arg) {
    let r = &mut *ctx.cast::<Reply>();
    if r.bad || r.args.len() >= 64 || a.reserved != 0 {
        r.bad = true;
        return;
    }
    let v = match a.tag {
        abi::NIL => Some(Arg::Nil),
        abi::BOOL => Some(Arg::Bool(a.number != 0.)),
        abi::NUMBER if a.number.is_finite() => Some(Arg::Number(a.number)),
        abi::TEXT => data(a.span, 16 << 20)
            .and_then(|s| std::str::from_utf8(s).ok())
            .map(|s| Arg::String(s.to_owned())),
        abi::BYTES if r.state.is_none() => {
            r.state = data(a.span, 64 << 20).map(<[u8]>::to_vec);
            r.bad = r.state.is_none();
            return;
        }
        _ => None,
    };
    if let Some(v) = v {
        r.args.push(v)
    } else {
        r.bad = true
    }
}
struct Handle {
    lib: Arc<Provider>,
    id: u64,
    owner: ThreadId,
}
impl Drop for Handle {
    fn drop(&mut self) {
        if self.owner == thread::current().id() {
            // SAFETY: every handle has one owner. The provider independently
            // checks both type and thread, including during teardown.
            unsafe {
                (self.lib.api.drop_handle)(self.id);
            }
        }
    }
}
struct Slot {
    handle: Handle,
    model: Arc<Handle>,
    size: [u32; 2],
    refs: u32,
    detached: bool,
    restored_at: Option<u64>,
    cpu: Option<Arc<Bitmap>>,
}
impl Slot {
    fn new(handle: Handle, model: Arc<Handle>, size: [u32; 2]) -> Self {
        Self {
            handle,
            model,
            size,
            refs: 1,
            detached: false,
            restored_at: None,
            cpu: None,
        }
    }
}
// Only GameDocuments' application-private mirror publishes entire files
// by replacement. A path or a length alone cannot identify a model in it.
#[derive(Debug, PartialEq, Eq)]
enum Revision {
    Fixed,
    #[cfg(any(target_os = "android", all(test, unix)))]
    Mirror {
        dev: u64,
        ino: u64,
        bytes: u64,
        modified: (i64, i64),
        changed: (i64, i64),
    },
}
impl Revision {
    fn from_open(file: &selenis_content::ResourceStream, atomic_mirror: bool) -> Option<Self> {
        let meta = match file.loose_metadata().ok()? {
            None => return Some(Self::Fixed),
            Some(m) => m,
        };
        if !atomic_mirror || meta.len() != file.len() {
            return None;
        }
        #[cfg(any(target_os = "android", all(test, unix)))]
        {
            use std::os::unix::fs::MetadataExt;
            if meta.ino() != 0
                && meta.nlink() == 1
                && (meta.ctime_nsec() != 0 || meta.mtime_nsec() != 0)
            {
                return Some(Self::Mirror {
                    dev: meta.dev(),
                    ino: meta.ino(),
                    bytes: meta.len(),
                    modified: (meta.mtime(), meta.mtime_nsec()),
                    changed: (meta.ctime(), meta.ctime_nsec()),
                });
            }
        }
        None
    }
}
struct Retired {
    slot: Slot,
    pixels: u64,
    bytes: usize,
    epoch: u64,
}
struct SharedModel {
    bytes: usize,
    handle: Weak<Handle>,
    parts: Vec<Revision>,
}
fn supports_surface(features: u64) -> bool {
    features & abi::CAP_GLES != 0
}
fn model_flags(features: u64, current: bool) -> u32 {
    let mut flags = abi::PLAYER_PROFILE;
    if supports_surface(features) {
        flags |= abi::RETAIN_BC3;
        if current && features & abi::CAP_PREPARE_GLES != 0 {
            flags |= abi::PREPARE_GLES;
        }
    }
    flags
}

pub struct Actors {
    lib: Arc<Provider>,
    owner: ThreadId,
    resources: Arc<Resources>,
    actors: HashMap<u64, Slot>,
    models: HashMap<Vec<String>, SharedModel>,
    relay: Vec<Retired>,
    epoch: u64,
    atomic_mirror: bool,
    #[cfg(target_os = "android")]
    surface_context: usize,
}
impl Actors {
    pub fn new(lib: Arc<Provider>, resources: Arc<Resources>) -> Self {
        Self {
            lib,
            resources,
            owner: thread::current().id(),
            actors: HashMap::new(),
            models: HashMap::new(),
            relay: Vec::new(),
            epoch: 0,
            atomic_mirror: false,
            #[cfg(target_os = "android")]
            surface_context: 0,
        }
    }
    fn handle(&self, id: u64) -> Handle {
        Handle {
            id,
            owner: self.owner,
            lib: self.lib.clone(),
        }
    }
    fn require_owner(&self) -> Result<()> {
        if self.owner != thread::current().id() {
            return Err("E-mote called from a different thread".into());
        }
        Ok(())
    }
    fn slot(&self, id: u64) -> Result<&Slot> {
        self.require_owner()?;
        self.actors
            .get(&id)
            .ok_or_else(|| "unknown E-mote actor".to_owned())
    }
    fn vacant(&self, id: u64) -> Result<()> {
        self.require_owner()?;
        if self.actors.len() >= 1024 || self.actors.contains_key(&id) {
            return Err("E-mote identity conflict or limit".into());
        }
        Ok(())
    }
    #[cfg(target_os = "android")]
    pub(crate) fn allow_private_mirror(&mut self) {
        self.atomic_mirror = true;
    }
    #[cfg(target_os = "android")]
    pub(crate) fn bind_surface(&mut self, context: usize) -> Result<()> {
        self.require_owner()?;
        self.surface_context = context;
        Ok(())
    }
    fn open_part(&self, key: &str) -> Result<selenis_content::ResourceStream> {
        self.resources
            .open(key)
            .map_err(|e| e.to_string())?
            .ok_or_else(|| format!("missing PSB {key}"))
    }
    fn group(&mut self, keys: &[String]) -> Result<Arc<Handle>> {
        if let Some(entry) = self.models.get(keys) {
            if let Some(handle) = entry.handle.upgrade() {
                let mut valid = entry.parts.len() == keys.len();
                for (key, prior) in keys.iter().zip(&entry.parts) {
                    if *prior != Revision::Fixed
                        && Revision::from_open(&self.open_part(key)?, self.atomic_mirror).as_ref()
                            != Some(prior)
                    {
                        valid = false;
                        break;
                    }
                }
                if valid {
                    return Ok(handle);
                }
            }
        }
        // A new resource or changed mirror must not compete with a retired
        // renderer for memory. Recheck revisions before taking this path.
        self.relay.clear();
        self.models.retain(|_, v| v.handle.strong_count() != 0);
        let mut revisions = Some(Vec::with_capacity(keys.len()));
        let mut budget = 512usize << 20;
        let mut parts = Vec::with_capacity(keys.len());
        for name in keys {
            let stream = self.open_part(name)?;
            let version = Revision::from_open(&stream, self.atomic_mirror);
            let file = stream
                .read_all((256 << 20).min(budget))
                .map_err(|e| e.to_string())?;
            budget -= file.len();
            if let (Some(rev), Some(cache)) = (version, revisions.as_mut()) {
                if rev == Revision::Fixed
                    || Revision::from_open(&stream, self.atomic_mirror).as_ref() == Some(&rev)
                {
                    cache.push(rev);
                } else {
                    revisions = None;
                }
            } else {
                revisions = None;
            }
            parts.push(file);
        }
        let spans: Vec<_> = parts.iter().map(|f| abi::Span::new(f)).collect();
        let mut id = 0;
        #[cfg(target_os = "android")]
        let current = crate::android::owns_graphics_context(self.surface_context);
        #[cfg(not(target_os = "android"))]
        let current = false;
        let flags = model_flags(self.lib.api.header.features, current);
        // SAFETY: all spans borrow 'parts', kept through this synchronous call.
        self.lib
            .status(unsafe { (self.lib.api.model)(spans.as_ptr(), spans.len(), flags, &mut id) })?;
        let model = Arc::new(self.handle(id));
        if let Some(parts) = revisions {
            self.models.insert(
                keys.to_vec(),
                SharedModel {
                    bytes: (512usize << 20) - budget,
                    handle: Arc::downgrade(&model),
                    parts,
                },
            );
        } else {
            self.models.remove(keys);
        }
        Ok(model)
    }
    pub fn create(&mut self, e: &Emote) -> Result<()> {
        self.vacant(e.id)?;
        if e.width == 0
            || e.height == 0
            || e.width > 8192
            || e.height > 8192
            || e.files.is_empty()
            || e.files.len() > 32
        {
            return Err("E-mote canvas or file count out of bounds".into());
        }
        let names = e
            .files
            .iter()
            .map(|s| resource_key(s).map_err(|e| e.to_string()))
            .collect::<Result<Vec<_>>>()?;
        if self.actors.len() + self.relay.len() >= 1024 {
            self.relay.clear();
        }
        let model = self.group(&names)?;
        let mut id = 0;
        self.lib
            .status(unsafe { (self.lib.api.actor)(model.id, &mut id) })?;
        // Create a fresh player before releasing the retired owner. Serica
        // can now rebind its GPU objects without inheriting a cursor or pose.
        self.relay.retain(|r| !Arc::ptr_eq(&r.slot.model, &model));
        self.actors
            .insert(e.id, Slot::new(self.handle(id), model, [e.width, e.height]));
        Ok(())
    }
    pub fn remove(&mut self, id: u64) {
        let Some(mut slot) = self.actors.remove(&id) else {
            return;
        };
        // A transition may sit between restore and replacement for any
        // number of ticks. Only a previously committed, still-unpresented
        // restore can bridge the gap after removal. Its ID is already gone.
        if slot.restored_at.is_none_or(|at| at == self.epoch)
            || self.relay.len() >= 2
            || self.actors.len() >= 1020
            || Arc::strong_count(&slot.model) != 1
        {
            return;
        }
        let Some(entry) = self
            .models
            .values()
            .find(|m| m.handle.as_ptr() == Arc::as_ptr(&slot.model))
        else {
            return;
        };
        let pixels = u64::from(slot.size[0]) * u64::from(slot.size[1]);
        if self.relay.iter().map(|r| r.pixels).sum::<u64>() + pixels > (8 << 20)
            || self.relay.iter().map(|r| r.bytes).sum::<usize>() + entry.bytes > (64 << 20)
        {
            return;
        }
        slot.cpu = None;
        self.relay.push(Retired {
            slot,
            pixels,
            bytes: entry.bytes,
            epoch: self.epoch,
        });
    }
    pub(crate) fn finish_step(&mut self, committed: bool) {
        if committed {
            self.relay.retain(|r| r.epoch == self.epoch);
        } else {
            self.relay.clear();
        }
        self.epoch = self.epoch.wrapping_add(1);
    }
    pub(crate) fn discard_relay(&mut self) {
        if self.owner == thread::current().id() {
            self.relay.clear();
        }
    }
    pub fn call(&mut self, id: u64, method: &str, args: &[Arg]) -> Result<Vec<Arg>> {
        if method == "clone" && self.actors.len() + self.relay.len() >= 1024 {
            self.discard_relay();
        }
        let current = self.slot(id)?;
        let raw = current.handle.id;
        let api = self.lib.api;
        match (method, args) {
            ("clone", [Arg::Actor(dst)]) => {
                self.vacant(*dst)?;
                let mut out = 0;
                self.lib
                    .status(unsafe { (api.clone_actor)(raw, &mut out) })?;
                let mut cloned = Slot::new(self.handle(out), current.model.clone(), current.size);
                cloned.detached = true;
                self.actors.insert(*dst, cloned);
                return Ok(vec![]);
            }
            ("assignState", [Arg::Nil]) => return Ok(vec![]),
            ("assignState", [Arg::Actor(src)]) if *src == id => return Ok(vec![]),
            ("assignState", [Arg::Actor(src)]) => {
                let from = self.slot(*src)?.handle.id;
                self.lib.status(unsafe { (api.assign)(raw, from) })?;
            }
            ("render", []) => {
                if api.header.features & abi::CAP_RENDER_CURRENT == 0 {
                    return Err("provider does not implement current-target rendering".into());
                }
                self.lib.status(unsafe {
                    (api.call)(
                        raw,
                        abi::Span::new(b"render"),
                        std::ptr::null(),
                        0,
                        abi::Sink::IGNORE,
                    )
                })?;
                return Ok(vec![]);
            }
            ("progress", [Arg::Number(n)]) => {
                // The tick path bypasses string marshalling and Result allocation.
                self.lib.status(unsafe { (api.progress)(raw, *n as f32) })?;
            }
            ("addRef" | "release" | "refCount", []) => {
                let count = match method {
                    "addRef" => current
                        .refs
                        .checked_add(1)
                        .ok_or("player reference count exhausted")?,
                    "release" => current.refs.saturating_sub(1),
                    _ => current.refs,
                };
                // The owner of a detached handle retires it at zero. Scene
                // handles live until their layer is retired, even at zero.
                self.actors.get_mut(&id).unwrap().refs = count;
                return Ok(vec![Arg::Number(count as f64)]);
            }
            _ => {
                let input = args
                    .iter()
                    .map(|a| match a {
                        Arg::Nil => Ok(abi::Arg::NIL),
                        Arg::Bool(b) => Ok(abi::Arg::flag(*b)),
                        Arg::Number(n) => Ok(abi::Arg::number(*n)),
                        Arg::String(s) => Ok(abi::Arg::text(s)),
                        Arg::Actor(_) => Err(format!("unexpected player argument in {method}")),
                    })
                    .collect::<Result<Vec<_>>>()?;
                let mut r = Reply::default();
                self.lib.status(unsafe {
                    (api.call)(
                        raw,
                        abi::Span::new(method.as_bytes()),
                        input.as_ptr(),
                        input.len(),
                        r.sink(),
                    )
                })?;
                if r.bad || r.state.is_some() {
                    return Err(format!("malformed result from {method}"));
                }
                if !method.starts_with("get")
                    && !method.starts_with("is")
                    && !method.starts_with("count")
                {
                    self.actors.get_mut(&id).unwrap().cpu = None;
                }
                return Ok(r.args);
            }
        }
        self.actors.get_mut(&id).unwrap().cpu = None;
        Ok(vec![])
    }
    pub fn capture(&self, id: u64) -> Result<Vec<u8>> {
        self.state_bytes(id, false)
    }
    pub(crate) fn checkpoint(&self, id: u64) -> Result<Vec<u8>> {
        self.state_bytes(id, self.lib.api.header.features & abi::CAP_CHECKPOINT != 0)
    }
    fn state_bytes(&self, id: u64, temporary: bool) -> Result<Vec<u8>> {
        let a = self.slot(id)?;
        let mut r = Reply::default();
        let status = unsafe {
            if temporary {
                (self.lib.api.call)(
                    a.handle.id,
                    abi::Span::new(b"@checkpoint"),
                    std::ptr::null(),
                    0,
                    r.sink(),
                )
            } else {
                (self.lib.api.save)(a.handle.id, r.sink())
            }
        };
        self.lib.status(status)?;
        if r.bad || !r.args.is_empty() {
            return Err("invalid actor state payload".into());
        }
        r.state.ok_or_else(|| "no actor state".into())
    }
    pub fn restore(&mut self, id: u64, bytes: &[u8]) -> Result<()> {
        self.apply_state(id, bytes, false)
    }
    pub(crate) fn rollback(&mut self, id: u64, bytes: &[u8]) -> Result<()> {
        let temporary = self.lib.api.header.features & abi::CAP_CHECKPOINT != 0;
        self.apply_state(id, bytes, temporary)
    }
    fn apply_state(&mut self, id: u64, bytes: &[u8], temporary: bool) -> Result<()> {
        let a = self.slot(id)?;
        let status = unsafe {
            if temporary {
                (self.lib.api.call)(
                    a.handle.id,
                    abi::Span::new(b"@rollback"),
                    &abi::Arg::bytes(bytes),
                    1,
                    abi::Sink::IGNORE,
                )
            } else {
                (self.lib.api.restore)(a.handle.id, abi::Span::new(bytes))
            }
        };
        self.lib.status(status)?;
        let target = self.actors.get_mut(&id).ok_or("missing restored actor")?;
        target.cpu = None;
        // Restoring a Lua clone during rollback must not make it a future scene relay.
        target.restored_at = (!target.detached && !temporary).then_some(self.epoch);
        Ok(())
    }
    pub fn image(&mut self, id: u64) -> Result<Option<Arc<Bitmap>>> {
        let a = self.slot(id)?;
        if let Some(p) = &a.cpu {
            return Ok(Some(p.clone()));
        }
        let [width, height] = a.size;
        let stride = width as usize * 4;
        let mut pixels = vec![0; stride * height as usize];
        let result = unsafe {
            (self.lib.api.rgba)(
                a.handle.id,
                width,
                height,
                pixels.as_mut_ptr(),
                pixels.len(),
                stride,
            )
        };
        if result == abi::HIDDEN {
            return Ok(None);
        }
        self.lib.status(result)?;
        let out = Arc::new(Bitmap {
            width,
            height,
            rgba: pixels.into(),
        });
        let slot = self.actors.get_mut(&id).ok_or("missing drawn actor")?;
        slot.restored_at = None;
        slot.cpu = Some(out.clone());
        Ok(Some(out))
    }
    /// # Safety
    /// Caller owns the current EGL context and immediately consumes the returned
    /// handle. The GL name becomes invalid on the next draw, drop or context loss.
    pub unsafe fn texture(&mut self, id: u64) -> Result<Option<(u32, [u32; 2])>> {
        let a = self.slot(id)?;
        let [w, h] = a.size;
        let mut out = 0;
        let result = (self.lib.api.gles)(a.handle.id, w, h, &mut out);
        if result == abi::HIDDEN {
            return Ok(None);
        }
        self.lib.status(result)?;
        if out == 0 {
            return Err("empty Serica texture".into());
        }
        let size = a.size;
        self.actors
            .get_mut(&id)
            .ok_or("missing drawn actor")?
            .restored_at = None;
        Ok(Some((out, size)))
    }
    pub fn counters(&self, id: u64) -> Result<abi::Counters> {
        let a = self.slot(id)?;
        let mut c = abi::Counters::default();
        self.lib
            .status(unsafe { (self.lib.api.counters)(a.handle.id, &mut c) })?;
        Ok(c)
    }
    pub fn release_gl(&mut self) -> Result<()> {
        self.require_owner()?;
        #[cfg(target_os = "android")]
        {
            self.surface_context = 0;
        }
        self.relay.clear();
        for slot in self.actors.values() {
            self.lib
                .status(unsafe { (self.lib.api.release_gl)(slot.handle.id) })?;
        }
        Ok(())
    }
}

#[cfg(all(test, unix))]
mod revision_tests {
    use super::*;
    use std::{
        fs,
        time::{SystemTime, UNIX_EPOCH},
    };
    #[test]
    fn private_replacement_cannot_reuse_a_previous_model() -> std::io::Result<()> {
        let id = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let root =
            std::env::temp_dir().join(format!("selenis-revision-{}-{id}", std::process::id()));
        fs::create_dir(&root)?;
        let target = root.join("body.psb");
        fs::write(&target, b"abcd")?;
        let m = Resources::from_directory(&root, "")?;
        let open = || m.open("body.psb").map(|s| s.unwrap());
        let before = open()?;
        assert_eq!(Revision::from_open(&before, false), None);
        let key = Revision::from_open(&before, true);
        assert_eq!(Revision::from_open(&open()?, true), key);
        let new = root.join("replacement");
        fs::write(&new, b"efgh")?;
        fs::rename(&new, &target)?;
        let after = open()?;
        // Coarse timestamp filesystems intentionally do not cache.
        if key.is_some() {
            assert_ne!(Revision::from_open(&after, true), key);
        }
        assert_eq!(before.read_all(4)?, b"abcd");
        assert_eq!(after.read_all(4)?, b"efgh");
        let alias = root.join("alias");
        fs::hard_link(&target, &alias)?;
        assert!(Revision::from_open(&after, true).is_none());
        fs::remove_file(alias)?;
        fs::remove_file(target)?;
        assert!(open().is_err());
        fs::remove_dir(root)?;
        Ok(())
    }
}

#[cfg(test)]
mod relay_tests {
    use super::*;
    #[test]
    #[ignore = "needs SERICA_LIBRARY and a local SERICA_MODEL"]
    fn restored_actors_can_handoff_once_without_resurrecting_their_state() {
        let provider =
            unsafe { Provider::load(Path::new(&std::env::var_os("SERICA_LIBRARY").unwrap())) }
                .unwrap();
        let mount = Resources::from_memory([(
            "role.psb",
            std::fs::read(std::env::var_os("SERICA_MODEL").unwrap()).unwrap(),
        )])
        .unwrap();
        let mut actors = Actors::new(provider, Arc::new(mount));
        let make = |id| Emote {
            id,
            files: vec!["role.psb".to_string()],
            width: 960,
            height: 720,
            progress: true,
        };
        actors.create(&make(10)).unwrap();
        let initial = actors.capture(10).unwrap();
        let m = actors.slot(10).unwrap().model.id;
        actors.call(10, "hide", &[]).unwrap();
        let state = actors.capture(10).unwrap();
        assert_ne!(initial, state);
        actors.restore(10, &state).unwrap();
        // The load, blackout and actual teardown need not be consecutive.
        actors.finish_step(true);
        actors.finish_step(true);
        actors.remove(10);
        assert!(actors.capture(10).is_err());
        assert_eq!(actors.relay.len(), 1);
        actors.finish_step(true);
        actors.create(&make(11)).unwrap();
        assert_eq!(actors.slot(11).unwrap().model.id, m);
        assert!(actors.relay.is_empty());
        // Fresh players draw independent blink delays. Compare the public
        // state, then compare serialized bytes after restoring the same seed.
        assert_eq!(
            actors.call(11, "isHidden", &[]).unwrap(),
            [Arg::Bool(false)]
        );
        actors.restore(11, &state).unwrap();
        assert_eq!(actors.call(11, "isHidden", &[]).unwrap(), [Arg::Bool(true)]);
        assert!(actors.capture(11).unwrap() == state);
        actors.finish_step(true);
        actors.remove(11);
        actors.finish_step(true);
        actors.finish_step(true);
        assert!(actors.relay.is_empty());
        actors.create(&make(12)).unwrap();
        assert_ne!(actors.slot(12).unwrap().model.id, m);
        actors.restore(12, &state).unwrap();
        actors.finish_step(true);
        actors.remove(12);
        actors.finish_step(false);
        assert!(actors.relay.is_empty());
        actors.create(&make(13)).unwrap();
        assert!(actors.restore(13, &state[..state.len() / 2]).is_err());
        actors.finish_step(true);
        actors.remove(13);
        assert!(actors.relay.is_empty());
        actors.create(&make(14)).unwrap();
        actors.restore(14, &initial).unwrap();
        actors.remove(14); // abort before publication
        assert!(actors.relay.is_empty());
        actors.create(&make(15)).unwrap();
        actors.restore(15, &initial).unwrap();
        for _ in 0..10 {
            actors.finish_step(true);
        }
        actors.call(15, "progress", &[Arg::Number(0.)]).unwrap();
        assert!(actors.image(15).unwrap().is_some());
        actors.remove(15);
        assert!(actors.relay.is_empty());

        actors.create(&make(16)).unwrap();
        actors.call(16, "clone", &[Arg::Actor(17)]).unwrap();
        actors.remove(16);
        let before = actors.capture(17).unwrap();
        actors.call(17, "hide", &[]).unwrap();
        actors.restore(17, &before).unwrap();
        assert_eq!(actors.capture(17).unwrap(), before);
        actors.finish_step(true);
        actors.remove(17);
        assert!(actors.relay.is_empty());
    }
}

#[test]
fn graphics_setup_requires_both_a_current_window_and_an_opted_in_provider() {
    let combined = abi::CAP_GLES | abi::CAP_PREPARE_GLES;
    assert!(!supports_surface(0));
    assert!(!supports_surface(
        abi::CAP_CHECKPOINT | abi::CAP_PREPARE_GLES
    ));
    assert!(supports_surface(abi::CAP_GLES));
    assert!(supports_surface(combined));
    let plain = abi::PLAYER_PROFILE;
    let hardware = plain | abi::RETAIN_BC3;
    assert_eq!(model_flags(0, true), plain);
    assert_eq!(model_flags(abi::CAP_PREPARE_GLES, true), plain);
    assert_eq!(model_flags(abi::CAP_GLES, true), hardware);
    assert_eq!(model_flags(combined, false), hardware);
    assert_eq!(model_flags(combined, true), hardware | abi::PREPARE_GLES);
}
