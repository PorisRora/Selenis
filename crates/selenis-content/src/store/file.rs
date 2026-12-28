// SPDX-License-Identifier: GPL-3.0-or-later
//! An open Lua file follows its object across a rename. Replacing a slot
//! detaches old writers, even when the new bytes and filename are identical.
use super::{invalid, require, save_key, Backend, SaveStore, FILE_LIMIT};
use std::{
    io::Result,
    sync::{Arc, Mutex, MutexGuard, Weak},
};

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum SaveFileMode {
    Read,
    Update,
    Truncate,
    Append,
}

#[derive(Debug)]
pub(super) struct Buffer {
    key: String,
    data: Arc<Vec<u8>>,
    dirty: bool,
}

/// All handles to a named object share its bytes, but not the Lua cursors.
/// Take the directory lock before the buffer lock whenever both are needed.
#[derive(Clone)]
pub struct SaveFile {
    store: SaveStore,
    mode: SaveFileMode,
    buffer: Arc<Mutex<Buffer>>,
}

fn lock(buffer: &Mutex<Buffer>) -> Result<MutexGuard<'_, Buffer>> {
    buffer.lock().map_err(|_| invalid("save buffer poisoned"))
}

impl Buffer {
    fn publish(&mut self, backend: &mut Backend) -> Result<()> {
        if self.dirty {
            backend.publish(&[(self.key.clone(), self.data.as_slice())])?;
            self.dirty = false;
        }
        Ok(())
    }
}

impl SaveFile {
    pub fn bytes(&self) -> Result<Arc<Vec<u8>>> {
        Ok(lock(&self.buffer)?.data.clone())
    }

    pub fn write_at(&self, position: usize, bytes: &[u8]) -> Result<usize> {
        require(self.mode != SaveFileMode::Read, "file not writable")?;
        let mut file = lock(&self.buffer)?;
        let start = if self.mode == SaveFileMode::Append {
            file.data.len()
        } else {
            position
        };
        let end = start
            .checked_add(bytes.len())
            .filter(|size| *size <= FILE_LIMIT)
            .ok_or_else(|| invalid("file too large"))?;
        let buffer = Arc::make_mut(&mut file.data);
        if buffer.len() < end {
            buffer.resize(end, 0);
        }
        buffer[start..end].copy_from_slice(bytes);
        file.dirty = true;
        Ok(end)
    }

    pub fn is_dirty(&self) -> Result<bool> {
        Ok(self.mode != SaveFileMode::Read && lock(&self.buffer)?.dirty)
    }

    pub fn flush(&self) -> Result<()> {
        if self.mode == SaveFileMode::Read {
            return Ok(());
        }
        let mut store = self.store.state()?;
        let mut file = lock(&self.buffer)?;
        let named = store
            .open
            .get(&file.key)
            .is_some_and(|entry| entry.as_ptr() == Arc::as_ptr(&self.buffer));
        if named {
            file.publish(&mut store.backend)?;
        } else {
            // An unlinked handle still supports local reads, writes and seeks.
            file.dirty = false;
        }
        Ok(())
    }
}

impl SaveStore {
    /// Open a buffered script file. Missing read/update targets are reported
    /// to the caller, which alone decides if a read-only asset is applicable.
    pub fn open_file(&self, name: &str, mode: SaveFileMode) -> Result<Option<SaveFile>> {
        let key = self.scoped(name)?;
        if mode != SaveFileMode::Read {
            save_key(&key)?;
        }
        let mut state = self.state()?;
        let buffer = if let Some(existing) = state.open.get(&key).and_then(Weak::upgrade) {
            if mode == SaveFileMode::Truncate {
                let mut file = lock(&existing)?;
                file.data = Arc::default();
                file.dirty = true;
            }
            existing
        } else {
            let bytes = if mode == SaveFileMode::Truncate {
                None
            } else {
                state.backend.read(&key, FILE_LIMIT)?
            };
            if bytes.is_none() && matches!(mode, SaveFileMode::Read | SaveFileMode::Update) {
                return Ok(None);
            }
            if state.open.len() >= 128 {
                state.open.retain(|_, entry| entry.strong_count() != 0);
            }
            require(state.open.len() < 4096, "too many open save files")?;
            let new = Arc::new(Mutex::new(Buffer {
                key: key.clone(),
                dirty: bytes.is_none(),
                data: Arc::new(bytes.unwrap_or_default()),
            }));
            state.open.insert(key, Arc::downgrade(&new));
            new
        };
        Ok(Some(SaveFile {
            store: self.clone(),
            mode,
            buffer,
        }))
    }

    pub fn remove(&self, name: &str) -> Result<bool> {
        let key = save_key(&self.scoped(name)?)?;
        let mut store = self.state()?;
        let removed = match &mut store.backend {
            Backend::Memory(files) => files.remove(&key).is_some(),
            Backend::Disk(d) => d.rename_or_remove(&key, None)?,
        };
        // An unflushed create can be unlinked without first publishing it.
        let opened = store.open.remove(&key);
        Ok(removed || opened.is_some_and(|entry| entry.strong_count() != 0))
    }

    pub fn rename(&self, from: &str, to: &str) -> Result<bool> {
        let (from, to) = (save_key(&self.scoped(from)?)?, save_key(&self.scoped(to)?)?);
        let mut store = self.state()?;
        let entry = store.open.get(&from).and_then(Weak::upgrade);
        let mut file = entry.as_deref().map(lock).transpose()?;
        if from != to && matches!(&store.backend, Backend::Disk(_)) {
            require(
                !store.open.get(&to).is_some_and(|w| w.strong_count() != 0),
                "save rename destination already open",
            )?;
        }
        let moved = match &mut store.backend {
            Backend::Memory(files) => {
                if let Some(data) = files.remove(&from) {
                    files.insert(to.clone(), data);
                    true
                } else {
                    false
                }
            }
            Backend::Disk(d) => d.rename_or_remove(&from, Some(&to))?,
        };
        if !moved {
            // A buffered create has no committed source. Publish directly to
            // its new name, so a failed rename never flushes the old name.
            let Some(buffer) = file.as_mut().filter(|f| f.dirty) else {
                return Ok(false);
            };
            if let Backend::Disk(d) = &store.backend {
                require(
                    d.size(&to).is_none(),
                    "save rename destination already exists",
                )?;
            }
            store
                .backend
                .publish(&[(to.clone(), buffer.data.as_slice())])?;
            buffer.dirty = false;
        }
        store.open.remove(&to);
        store.open.remove(&from);
        if let (Some(buffer), Some(entry)) = (file.as_mut(), entry.as_ref()) {
            buffer.key = to.clone();
            store.open.insert(to, Arc::downgrade(entry));
        }
        Ok(true)
    }
}
