// SPDX-License-Identifier: GPL-3.0-or-later
//! Per-game save ownership. Read-only mounts are deliberately not consulted.
use crate::{
    decode_bow_archive, invalid, is_native_bow_magic,
    paths::{key_ref, list_keys},
    require, save_key, BowSaveArchive,
};
use std::{
    collections::{BTreeMap, BTreeSet},
    io::Result,
    path::Path,
    sync::{Arc, Mutex, MutexGuard},
};

mod disk;
mod file;
mod journal;
pub use disk::import::import_isolated_saves;
use disk::Disk;
pub use file::{SaveFile, SaveFileMode};

const FILE_LIMIT: usize = 64 << 20;
const FILES: usize = 131_072;
const MAX_GROUP: usize = 5;

#[derive(Debug)]
enum Backend {
    Memory(BTreeMap<String, Arc<[u8]>>),
    Disk(Disk),
}

#[derive(Clone, Debug)]
pub struct SaveStore(Arc<Mutex<Store>>, Arc<str>);

#[derive(Debug)]
struct Store {
    backend: Backend,
    open: BTreeMap<String, std::sync::Weak<Mutex<file::Buffer>>>,
}

impl Store {
    fn new(backend: Backend) -> Self {
        Self {
            backend,
            open: BTreeMap::new(),
        }
    }
}

impl Default for SaveStore {
    fn default() -> Self {
        Self::memory()
    }
}
impl SaveStore {
    pub fn memory() -> Self {
        Self(
            Arc::new(Mutex::new(Store::new(Backend::Memory(BTreeMap::new())))),
            Arc::from(""),
        )
    }
    pub fn new(root: impl AsRef<Path>) -> Result<Self> {
        Self::open_native_saves(root, "")
    }
    /// Only a host-selected absolute directory may enter the writable namespace.
    /// Existing unowned entries can be adopted only by the native save rules.
    pub fn open_native_saves(root: impl AsRef<Path>, directory: &str) -> Result<Self> {
        let subdir = if matches!(directory, "" | ".") {
            String::new()
        } else {
            save_key(directory)?
        };
        let disk = Disk::open(root.as_ref(), &subdir)?;
        let prefix: Arc<str> = if subdir.is_empty() {
            Arc::from("")
        } else {
            Arc::from(format!("{subdir}/"))
        };
        Ok(Self(
            Arc::new(Mutex::new(Store::new(Backend::Disk(disk)))),
            prefix,
        ))
    }
    fn scoped(&self, name: &str) -> Result<String> {
        let key = key_ref(name)?;
        if self.1.is_empty() {
            return Ok(key.into_owned());
        }
        require(
            self.1.len() + key.len() <= 1024,
            "scoped save path exceeds limit",
        )?;
        Ok(format!("{}{key}", self.1))
    }
    fn state(&self) -> Result<MutexGuard<'_, Store>> {
        let guard = self
            .0
            .lock()
            .map_err(|_| invalid("save store owner poisoned"))?;
        if let Backend::Disk(d) = &guard.backend {
            require(
                !d.needs_recovery,
                "reopen save store to finish interrupted publication",
            )?;
        }
        Ok(guard)
    }
    pub fn read(&self, name: &str) -> Result<Option<Vec<u8>>> {
        self.read_bounded(name, FILE_LIMIT)
    }
    pub fn read_bounded(&self, name: &str, max: usize) -> Result<Option<Vec<u8>>> {
        let key = self.scoped(name)?;
        self.state()?.backend.read(&key, max)
    }
    pub fn read_prefix(&self, name: &str, count: usize) -> Result<Option<Vec<u8>>> {
        let key = self.scoped(name)?;
        match &self.state()?.backend {
            Backend::Memory(files) => Ok(files.get(&key).map(|b| b[..count.min(b.len())].to_vec())),
            Backend::Disk(d) => d.read(&key, count.min(FILE_LIMIT), true),
        }
    }
    pub fn file_size(&self, name: &str) -> Result<Option<u64>> {
        let key = self.scoped(name)?;
        match &self.state()?.backend {
            Backend::Memory(files) => Ok(files.get(&key).map(|b| b.len() as u64)),
            Backend::Disk(d) => Ok(d.size(&key)),
        }
    }
    pub fn contains(&self, name: &str) -> bool {
        self.file_size(name).is_ok_and(|v| v.is_some())
    }
    pub fn list(&self, directory: &str) -> Result<Vec<String>> {
        match &self.state()?.backend {
            Backend::Memory(files) => list_keys(files.keys().map(String::as_str), directory),
            Backend::Disk(d) => list_keys(
                d.names().filter_map(|k| k.strip_prefix(&*self.1)),
                directory,
            ),
        }
    }
    pub fn modified_time_unix_seconds(&self, name: &str) -> Result<Option<i64>> {
        let key = self.scoped(name)?;
        match &self.state()?.backend {
            Backend::Memory(_) => Ok(None),
            Backend::Disk(d) => d.modified(&key),
        }
    }
    pub fn write(&self, path: &str, bytes: &[u8]) -> Result<()> {
        self.write_group(&[(path, bytes)])
    }
    /// Publish up to five related files in one generation. With an active
    /// disk journal, failures disable further access until the owner reopens.
    pub fn write_group(&self, files: &[(&str, &[u8])]) -> Result<()> {
        require(
            (1..=MAX_GROUP).contains(&files.len()),
            "invalid save transaction size",
        )?;
        let mut keys = BTreeSet::new();
        let mut projected = Vec::with_capacity(files.len());
        for &(name, data) in files {
            let key = save_key(&self.scoped(name)?)?;
            require(
                data.len() <= FILE_LIMIT && keys.insert(key.to_ascii_lowercase()),
                "oversized or duplicate save transaction target",
            )?;
            projected.push((key, data));
        }
        let mut store = self.state()?;
        store.backend.publish(&projected)?;
        // A successful group publish supersedes old script writers. A failed
        // group leaves their identities intact and can be retried.
        for (key, _) in projected {
            store.open.remove(&key);
        }
        Ok(())
    }
}

impl Backend {
    fn read(&self, key: &str, max: usize) -> Result<Option<Vec<u8>>> {
        match self {
            Self::Memory(files) => files
                .get(key)
                .map(|bytes| {
                    require(bytes.len() <= max, "save exceeds read budget")?;
                    Ok(bytes.to_vec())
                })
                .transpose(),
            Self::Disk(d) => d.read(key, max.min(FILE_LIMIT), false),
        }
    }

    fn publish(&mut self, projected: &[(String, &[u8])]) -> Result<()> {
        match self {
            Self::Memory(old) => {
                let mut total: usize = old.values().map(|v| v.len()).sum();
                let mut count = old.len();
                for (name, bytes) in projected {
                    if let Some(prior) = old.get(name) {
                        total -= prior.len();
                    } else {
                        count += 1;
                    }
                    total += bytes.len();
                }
                require(
                    total <= FILE_LIMIT && count <= FILES,
                    "memory save store budget exceeded",
                )?;
                let next = projected
                    .iter()
                    .map(|(key, value)| (key.clone(), Arc::<[u8]>::from(*value)))
                    .collect::<Vec<_>>();
                old.extend(next);
                Ok(())
            }
            Self::Disk(d) => d.publish(projected),
        }
    }
}

#[derive(Clone, Debug)]
pub struct StorySlotStore {
    store: SaveStore,
    namespace: String,
}
impl StorySlotStore {
    pub fn new(store: SaveStore, directory: &str) -> Result<Self> {
        let namespace = if directory.is_empty() {
            String::new()
        } else {
            save_key(directory)?
        };
        Ok(Self { store, namespace })
    }
    pub fn key(&self, slot: &str) -> Result<String> {
        require(
            save_key(slot)? == slot
                && !slot
                    .split('/')
                    .next()
                    .unwrap_or_default()
                    .eq_ignore_ascii_case("screenshots"),
            "invalid story slot name",
        )?;
        if self.namespace.is_empty() {
            Ok(slot.to_owned())
        } else {
            save_key(&format!("{}/{slot}", self.namespace))
        }
    }
    pub fn read(&self, name: &str, max: usize) -> Result<Option<Vec<u8>>> {
        let value = self.store.read_bounded(&self.key(name)?, max)?;
        if let Some(b) = &value {
            require(is_native_bow_magic(b, "BOWS"), "not a BOWS v1003 slot")?;
        }
        Ok(value)
    }
    pub fn load(&self, name: &str) -> Result<Option<BowSaveArchive>> {
        self.read(name, FILE_LIMIT)?
            .map(|b| decode_bow_archive(&b, "BOWS"))
            .transpose()
    }
    pub fn publish(&self, name: &str, bytes: &[u8]) -> Result<()> {
        self.publish_with_thumbnails(name, bytes, &[])
    }
    pub fn publish_with_thumbnails(
        &self,
        name: &str,
        bytes: &[u8],
        thumbnails: &[(&str, &[u8])],
    ) -> Result<()> {
        require(
            thumbnails.len() < MAX_GROUP && bytes.len() <= FILE_LIMIT,
            "slot publication exceeds limit",
        )?;
        decode_bow_archive(bytes, "BOWS")?;
        let mut entries = vec![(self.key(name)?, bytes)];
        for &(file, png) in thumbnails {
            crate::read_png_comments(png)?;
            entries.push((self.key(file)?, png));
        }
        self.store.write_group(
            &entries
                .iter()
                .map(|(k, v)| (k.as_str(), *v))
                .collect::<Vec<_>>(),
        )
    }
}
