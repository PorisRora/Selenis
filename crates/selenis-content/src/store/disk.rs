// SPDX-License-Identifier: GPL-3.0-or-later
pub(super) mod import;
use super::journal::*;
use super::*;
use crate::{
    is_native_saved_table,
    resources::{plain, plain_dir, timestamp},
};
use std::{
    fs::{self, File, Metadata, OpenOptions},
    io::{ErrorKind, Read, Write},
    path::{Component, PathBuf},
};

#[derive(Debug)]
pub(super) struct Disk {
    root: PathBuf,
    _lock: File,
    owner: Manifest,
    sizes: BTreeMap<String, u64>,
    pub needs_recovery: bool,
}

fn metadata(path: &Path) -> Result<Option<Metadata>> {
    let value = match fs::symlink_metadata(path) {
        Ok(meta) => meta,
        Err(e) if e.kind() == ErrorKind::NotFound => return Ok(None),
        Err(e) => return Err(e),
    };
    require(value.is_file() && plain(&value), "non-regular save file")?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::MetadataExt;
        require(value.nlink() == 1, "linked save file")?;
    }
    Ok(Some(value))
}
fn read(path: &Path, max: usize, prefix: bool) -> Result<Option<Vec<u8>>> {
    read_known(path, max, prefix, None)
}
fn read_known(
    path: &Path,
    max: usize,
    prefix: bool,
    expected: Option<u64>,
) -> Result<Option<Vec<u8>>> {
    let meta = metadata(path)?;
    if let Some(size) = expected {
        require(
            meta.as_ref().is_some_and(|m| m.len() == size),
            "owned save extent changed",
        )?;
    }
    let Some(meta) = meta else {
        return Ok(None);
    };
    require(
        prefix || meta.len() <= max as u64,
        "save file exceeds read budget",
    )?;
    let len = meta.len().min(max as u64);
    let file = File::open(path)?;
    require(
        file.metadata()?.len() == meta.len(),
        "save file changed while opening",
    )?;
    let mut buf = Vec::with_capacity(len as usize);
    file.take(len + u64::from(!prefix)).read_to_end(&mut buf)?;
    require(buf.len() == len as usize, "save file changed while reading")?;
    Ok(Some(buf))
}

fn sync_parent(path: &Path) -> Result<()> {
    #[cfg(unix)]
    if let Some(dir) = path.parent() {
        File::open(dir)?.sync_all()?;
    }
    #[cfg(not(unix))]
    let _ = path;
    Ok(())
}
fn flush_parents(files: &[PathBuf], mut flush: impl FnMut(&Path) -> Result<()>) -> Result<()> {
    // At most MAX_GROUP targets and one staging path. Avoid a second
    // allocation just to distinguish one or two destination directories.
    for (i, file) in files.iter().enumerate() {
        if files[..i]
            .iter()
            .all(|prior| prior.parent() != file.parent())
        {
            flush(file)?;
        }
    }
    Ok(())
}
fn prepare_directory(path: &Path) -> Result<()> {
    require(
        path.is_absolute()
            && path.file_name().is_some()
            && !path.components().any(|p| p == Component::ParentDir),
        "save store needs a local absolute directory",
    )?;
    #[cfg(windows)]
    require(
        !matches!(path.components().next(), Some(Component::Prefix(prefix))
        if matches!(prefix.kind(), std::path::Prefix::UNC(..) | std::path::Prefix::VerbatimUNC(..))),
        "network save roots are unsupported",
    )?;
    let mut current = PathBuf::new();
    for part in path.components() {
        current.push(part);
        if !matches!(part, Component::Normal(_)) {
            continue;
        }
        match plain_dir(&current) {
            Ok(()) => {}
            Err(e) if e.kind() == ErrorKind::NotFound => {
                let mut builder = fs::DirBuilder::new();
                #[cfg(unix)]
                {
                    use std::os::unix::fs::DirBuilderExt;
                    builder.mode(0o700);
                }
                builder.create(&current)?;
                plain_dir(&current)?;
            }
            Err(e) => return Err(e),
        }
    }
    Ok(())
}
fn stage(path: &Path, data: &[u8]) -> Result<()> {
    let mut options = OpenOptions::new();
    options.write(true).create_new(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.mode(0o600);
    }
    let mut f = options.open(path)?;
    if let Err(e) = f.write_all(data).and_then(|_| f.sync_all()) {
        drop(f);
        let _ = fs::remove_file(path);
        return Err(e);
    }
    Ok(())
}

impl Disk {
    pub fn open(selected: &Path, scope: &str) -> Result<Self> {
        let mut disk = Self::acquire(selected)?;
        disk.enroll(scope)?;
        disk.index()?;
        Ok(disk)
    }
    fn acquire(selected: &Path) -> Result<Self> {
        prepare_directory(selected)?;
        let root = selected.canonicalize()?;
        let lock = root.join(LOCK);
        if let Some(m) = metadata(&lock)? {
            require(m.len() == 0, "invalid save lease")?;
        }
        let lease = OpenOptions::new()
            .read(true)
            .write(true)
            .create(true)
            .truncate(false)
            .open(lock)?;
        lease
            .try_lock()
            .map_err(|e| invalid(format!("save directory lease unavailable: {e}")))?;
        let mut disk = Self {
            root,
            _lock: lease,
            owner: Manifest::default(),
            sizes: BTreeMap::new(),
            needs_recovery: false,
        };
        let marker = disk.root.join(MARKER);
        if let Some(bytes) = read(&marker, MARKER_LIMIT, false)? {
            disk.owner = Manifest::decode(&bytes)?;
            disk.recover()?;
        } else {
            for item in fs::read_dir(&disk.root)? {
                let name = item?.file_name().to_string_lossy().to_ascii_lowercase();
                require(
                    name == LOCK || !name.starts_with(".selenis-isolated-"),
                    "incomplete save metadata",
                )?;
            }
            stage(&marker, &disk.owner.encode()?)?;
            sync_parent(&marker)?;
        }
        Ok(disk)
    }
    pub fn names(&self) -> impl Iterator<Item = &str> {
        self.sizes.keys().map(String::as_str)
    }
    pub fn size(&self, key: &str) -> Option<u64> {
        self.sizes.get(key).copied()
    }
    pub fn modified(&self, key: &str) -> Result<Option<i64>> {
        if !self.sizes.contains_key(key) {
            return Ok(None);
        }
        let meta = metadata(&self.path(key)?)?.ok_or_else(|| invalid("missing owned file"))?;
        Ok(Some(timestamp(meta.modified()?)))
    }
    fn verified_root(&self) -> Result<&Path> {
        plain_dir(&self.root)?;
        require(
            self.root.canonicalize()? == self.root,
            "save directory identity changed",
        )?;
        Ok(&self.root)
    }
    fn path(&self, key: &str) -> Result<PathBuf> {
        let mut path = self.verified_root()?.to_path_buf();
        let mut parts = key.split('/').peekable();
        while let Some(p) = parts.next() {
            path.push(p);
            if parts.peek().is_some() {
                plain_dir(&path)?;
            }
        }
        Ok(path)
    }
    pub fn read(&self, key: &str, max: usize, prefix: bool) -> Result<Option<Vec<u8>>> {
        let Some(&expected) = self.sizes.get(key) else {
            return Ok(None);
        };
        read_known(&self.path(key)?, max, prefix, Some(expected))
    }
    fn index(&mut self) -> Result<()> {
        for dir in &self.owner.dirs {
            plain_dir(&self.path(dir)?)?;
        }
        let mut total = 0;
        self.sizes.clear();
        for name in &self.owner.files {
            let meta = metadata(&self.path(name)?)?.ok_or_else(|| invalid("missing owned save"))?;
            require(
                meta.len() <= FILE_LIMIT as u64 - total,
                "save store exceeds 64 MiB",
            )?;
            total += meta.len();
            self.sizes.insert(name.clone(), meta.len());
        }
        Ok(())
    }
    fn verify_owner(&self) -> Result<()> {
        let bytes = read(&self.path(MARKER)?, MARKER_LIMIT, false)?
            .ok_or_else(|| invalid("missing save manifest"))?;
        require(
            bytes == self.owner.encode()?,
            "save manifest changed externally",
        )
    }
    fn install_stage(&self, name: &str, data: &[u8], key: &str) -> Result<(PathBuf, PathBuf)> {
        let temp = self.path(name)?;
        let destination = self.path(key)?;
        metadata(&destination)?;
        stage(&temp, data)?;
        fs::rename(&temp, &destination)?;
        Ok((temp, destination))
    }
    fn replace_from_stage(&self, name: &str, data: &[u8], key: &str) -> Result<()> {
        let (temp, destination) = self.install_stage(name, data, key)?;
        sync_parent(&destination)?;
        if destination.parent() != temp.parent() {
            sync_parent(&temp)?;
        }
        Ok(())
    }
    fn change_owner(&mut self, next: Manifest) -> Result<()> {
        if self.owner != next {
            self.verify_owner()?;
            self.needs_recovery = true;
            self.replace_from_stage(OWNER_STAGE, &next.encode()?, MARKER)?;
            self.owner = next;
            self.needs_recovery = false;
        }
        Ok(())
    }
    fn parents(&mut self, key: &str) -> Result<()> {
        let Some((parent, _)) = key.rsplit_once('/') else {
            return Ok(());
        };
        if self.owner.dirs.contains(parent)
            && key
                .match_indices('/')
                .all(|(i, _)| self.owner.dirs.contains(&key[..i]))
        {
            // path checks every ancestor. Check the final directory too.
            return plain_dir(&self.path(parent)?);
        }
        let mut next = self.owner.clone();
        for (slash, _) in key.match_indices('/') {
            let dir = &key[..slash];
            let path = self.path(dir)?;
            if next.dirs.contains(dir) {
                plain_dir(&path)?;
                continue;
            }
            require(
                !next.files.contains(dir) && next.dirs.len() < FILES,
                "invalid save parent directory",
            )?;
            // Only enroll explicitly requested directories, never unrelated trees.
            match plain_dir(&path) {
                Ok(()) => {}
                Err(e) if e.kind() == ErrorKind::NotFound => {
                    fs::create_dir(&path)?;
                    sync_parent(&path)?;
                }
                Err(e) => return Err(e),
            }
            require(
                !next
                    .dirs
                    .iter()
                    .chain(&next.files)
                    .any(|p| p.eq_ignore_ascii_case(dir)),
                "colliding save parent",
            )?;
            next.dirs.insert(dir.to_owned());
        }
        self.change_owner(next)
    }

    /// Discover direct siblings only. Unknown .dat files require a complete
    /// bounded Pluto table alongside at least one recognized native archive.
    fn enroll(&mut self, scope: &str) -> Result<()> {
        if !scope.is_empty() {
            self.parents(&format!("{scope}/_"))?;
        }
        let prefix = if scope.is_empty() {
            String::new()
        } else {
            format!("{scope}/")
        };
        let dir = self.root.join(scope);
        plain_dir(&dir)?;
        let mut next = self.owner.clone();
        let mut tables = Vec::new();
        let mut slots = Vec::new();
        let mut found = false;
        for entry in fs::read_dir(&dir)? {
            let entry = entry?;
            let Some(name) = entry.file_name().to_str().map(str::to_owned) else {
                continue;
            };
            if !name.ends_with(".dat") || !entry.file_type()?.is_file() {
                continue;
            }
            let key = format!("{prefix}{name}");
            if save_key(&key).as_deref().ok() != Some(key.as_str()) {
                continue;
            }
            let Some(head) = read(&entry.path(), 4, true)? else {
                continue;
            };
            if head == b"BOWS"
                || (name == "saveg.dat" && head == b"BOWG")
                || (name == "system.dat" && head == b"BOWX")
            {
                found = true;
                if head == b"BOWS" {
                    slots.push(key[..key.len() - 4].to_owned());
                }
                next.insert(&key)?;
            } else if head == [1, 0, 0, 0]
                && !matches!(name.as_str(), "saveg.dat" | "system.dat")
                && !next.files.contains(&key)
                && entry.metadata()?.len() <= 8 << 20
            {
                require(tables.len() < FILES, "too many candidate Lua tables")?;
                tables.push(key);
            }
        }
        if found {
            for key in tables {
                if let Some(data) = read(&self.path(&key)?, 8 << 20, false)? {
                    if is_native_saved_table(&data) {
                        next.insert(&key)?;
                    }
                }
            }
        }
        for stem in slots {
            for suffix in [".png", "_l.png", ".jpg", ".jpeg"] {
                let key = format!("{stem}{suffix}");
                if save_key(&key).is_err() {
                    continue;
                }
                let expected = if suffix.ends_with(".png") {
                    &b"\x89PNG\r\n\x1a\n"[..]
                } else {
                    &b"\xff\xd8\xff"[..]
                };
                if read(&self.path(&key)?, expected.len(), true)?.as_deref() == Some(expected) {
                    next.insert(&key)?;
                }
            }
        }
        let mut missing = Vec::new();
        let mut total = 0u64;
        for key in &next.files {
            let item = metadata(&self.path(key)?)?;
            if item.is_none()
                && key.strip_prefix(&prefix).is_some_and(|tail| {
                    !tail.contains('/')
                        && [".dat", ".png", ".jpg", ".jpeg"]
                            .iter()
                            .any(|ext| tail.ends_with(ext))
                })
            {
                missing.push(key.clone());
                continue;
            }
            let len = item
                .ok_or_else(|| invalid("missing save outside selected scope"))?
                .len();
            require(
                len <= FILE_LIMIT as u64 - total,
                "save import exceeds limit",
            )?;
            total += len;
        }
        for key in missing {
            next.files.remove(&key);
        }
        self.change_owner(next)
    }

    pub fn publish(&mut self, files: &[(String, &[u8])]) -> Result<()> {
        let mut total = self.sizes.values().copied().sum::<u64>();
        for (name, _) in files {
            total -= self.size(name).unwrap_or_default();
        }
        let mut changes = Vec::new();
        for (key, data) in files {
            require(
                data.len() as u64 <= FILE_LIMIT as u64 - total,
                "save group exceeds store budget",
            )?;
            total += data.len() as u64;
            self.parents(key)?;
            let current = self.read(key, FILE_LIMIT, false)?;
            if current.is_none() {
                require(
                    metadata(&self.path(key)?)?.is_none(),
                    "refusing to overwrite unowned file",
                )?;
            }
            if current.as_deref() == Some(*data) {
                continue;
            }
            changes.push(Replacement {
                key: key.clone(),
                prior: Prior::from_bytes(current.as_deref()),
                data,
            });
        }
        if changes.is_empty() {
            return Ok(());
        }
        let mut next = self.owner.clone();
        for change in &changes {
            next.insert(&change.key)?;
        }
        let record = Journal {
            old: self.owner.clone(),
            next,
            change: Change::Write(changes),
        };
        self.commit(record)
    }
    pub fn rename_or_remove(&mut self, from: &str, to: Option<&str>) -> Result<bool> {
        let Some(current) = self.read(from, FILE_LIMIT, false)? else {
            return Ok(false);
        };
        if to == Some(from) {
            return Ok(true);
        }
        if let Some(key) = to {
            self.parents(key)?;
            require(
                metadata(&self.path(key)?)?.is_none() && !self.owner.files.contains(key),
                "save rename destination already exists",
            )?;
        }
        let mut next = self.owner.clone();
        next.files.remove(from);
        if let Some(name) = to {
            next.insert(name)?;
        }
        let change = Change::Move {
            from: from.to_owned(),
            to: to.map(str::to_owned),
            prior: Prior::from_bytes(Some(&current)),
        };
        self.commit(Journal {
            old: self.owner.clone(),
            next,
            change,
        })?;
        Ok(true)
    }
    fn commit(&mut self, record: Journal<'_>) -> Result<()> {
        self.verify_owner()?;
        // This read-only preflight visits only the four fixed siblings.
        // Staging and publishing still resolve each path at the time of use.
        let root = self.verified_root()?;
        for name in [JOURNAL, JOURNAL_STAGE, DATA_STAGE, OWNER_STAGE] {
            require(
                metadata(&root.join(name))?.is_none(),
                "pending save metadata requires reopen",
            )?;
        }
        let encoded = record.encode()?;
        let pending = self.path(JOURNAL_STAGE)?;
        let journal = self.path(JOURNAL)?;
        stage(&pending, &encoded)?;
        if let Err(error) = fs::rename(&pending, &journal) {
            if fs::remove_file(pending).is_err() {
                self.needs_recovery = true;
            }
            return Err(error);
        }
        // From this point on a complete durable generation can be replayed.
        self.needs_recovery = true;
        sync_parent(&journal)?;
        self.finish(&record, false)?;
        self.needs_recovery = false;
        Ok(())
    }
    fn recover(&mut self) -> Result<()> {
        let journal = read(&self.path(JOURNAL)?, JOURNAL_LIMIT, false)?;
        if let Some(data) = journal {
            require(
                metadata(&self.path(JOURNAL_STAGE)?)?.is_none(),
                "ambiguous transaction journals",
            )?;
            if data.starts_with(import::HEADER) {
                return self.undo_import(&data);
            }
            let record = Journal::parse(&data)?;
            require(
                self.owner == record.old || self.owner == record.next,
                "transaction manifest mismatch",
            )?;
            self.finish(&record, true)?;
        } else {
            // A stage without a journal has not committed. Only exact reserved
            // names under a valid existing marker may be retired.
            for (name, limit) in [
                (JOURNAL_STAGE, JOURNAL_LIMIT),
                (OWNER_STAGE, MARKER_LIMIT),
                (DATA_STAGE, FILE_LIMIT),
            ] {
                let path = self.path(name)?;
                if let Some(meta) = metadata(&path)? {
                    require(
                        meta.len() <= limit as u64,
                        "uncommitted transaction stage exceeds budget",
                    )?;
                    fs::remove_file(&path)?;
                    sync_parent(&path)?;
                }
            }
        }
        Ok(())
    }
    fn finish(&mut self, record: &Journal<'_>, recovering: bool) -> Result<()> {
        self.finish_with_sync(record, recovering, sync_parent)
    }

    fn finish_with_sync(
        &mut self,
        record: &Journal<'_>,
        recovering: bool,
        mut flush: impl FnMut(&Path) -> Result<()>,
    ) -> Result<()> {
        let data_stage = self.path(DATA_STAGE)?;
        if recovering {
            let owner_stage = self.path(OWNER_STAGE)?;
            if let Some(current) = read(&owner_stage, MARKER_LIMIT, false)? {
                let manifest = record.next.encode()?;
                require(
                    manifest.starts_with(&current),
                    "unexpected transaction owner stage",
                )?;
                fs::remove_file(&owner_stage)?;
            }
        }
        let mut installed = Vec::new();
        match &record.change {
            Change::Write(files) => {
                let mut complete = Vec::with_capacity(files.len());
                // No target mutation until every target matches a recorded generation.
                for item in files {
                    let path = self.path(&item.key)?;
                    let current = read(&path, FILE_LIMIT, false)?;
                    let done = current.as_deref() == Some(item.data);
                    require(
                        done || item.prior.matches(current.as_deref()),
                        "save target does not match either generation",
                    )?;
                    complete.push(done);
                }
                if recovering {
                    if let Some(current) = read(&data_stage, FILE_LIMIT, false)? {
                        require(
                            files.iter().any(|f| f.data.starts_with(&current)),
                            "unexpected transaction data stage",
                        )?;
                        fs::remove_file(&data_stage)?;
                    }
                    let mut total = 0u64;
                    for name in &record.next.files {
                        let n = if let Some(item) = files.iter().find(|f| &f.key == name) {
                            item.data.len() as u64
                        } else {
                            metadata(&self.path(name)?)?
                                .ok_or_else(|| invalid("missing unchanged save"))?
                                .len()
                        };
                        require(
                            n <= FILE_LIMIT as u64 - total,
                            "recovery exceeds save budget",
                        )?;
                        total += n;
                    }
                }
                // The complete, synced journal remains in place until every
                // installed directory is durable. Replay also covers names
                // installed before an interrupted directory sync.
                installed.reserve(files.len() + 1);
                for (item, done) in files.iter().zip(complete) {
                    if !done {
                        let (_, target) = self.install_stage(DATA_STAGE, item.data, &item.key)?;
                        installed.push(target);
                    } else if recovering {
                        installed.push(self.path(&item.key)?);
                    }
                    self.sizes.insert(item.key.clone(), item.data.len() as u64);
                }
            }
            Change::Move { from, to, prior } => {
                let src = self.path(from)?;
                let target = to.as_deref().map(|key| self.path(key)).transpose()?;
                let dst = target.as_deref().unwrap_or(&data_stage);
                let previous = read(&src, FILE_LIMIT, false)?;
                let current = read(dst, FILE_LIMIT, false)?;
                if previous.is_some() {
                    require(
                        current.is_none() && prior.matches(previous.as_deref()),
                        "save move target conflict",
                    )?;
                    fs::rename(&src, dst)?;
                } else {
                    require(
                        prior.matches(current.as_deref())
                            || (to.is_none() && self.owner == record.next && current.is_none()),
                        "missing moved save",
                    )?;
                }
                // Replay can observe the rename even when the crash happened
                // before either directory was synced. Retain the journal until both are durable.
                flush(dst)?;
                if src.parent() != dst.parent() {
                    flush(&src)?;
                }
                self.sizes.remove(from);
                if let Some(target) = to {
                    self.sizes.insert(target.clone(), prior.size as u64);
                }
            }
        }
        let changing_owner = self.owner != record.next;
        if changing_owner {
            self.install_stage(OWNER_STAGE, &record.next.encode()?, MARKER)?;
        }
        // DATA_STAGE, OWNER_STAGE and MARKER are in the root. Sync that
        // directory once for the renames, after installing every data file.
        // Recovery accepts either manifest and revalidates every target.
        if changing_owner || !installed.is_empty() {
            installed.push(data_stage.clone());
            flush_parents(&installed, &mut flush)?;
        }
        if changing_owner {
            self.owner = record.next.clone();
        }
        if matches!(&record.change, Change::Move { to: None, .. })
            && metadata(&data_stage)?.is_some()
        {
            fs::remove_file(&data_stage)?;
            flush(&data_stage)?;
        }
        let journal = self.path(JOURNAL)?;
        fs::remove_file(&journal)?;
        flush(&journal)?;
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn every_touched_parent_is_synced_and_barrier_failure_propagates() {
        let files = ["a/slot", "a/globals", "b/state", "a/system", "stage"].map(PathBuf::from);
        let mut visited = Vec::new();
        flush_parents(&files, |file| {
            visited.push(file.parent().unwrap().to_path_buf());
            Ok(())
        })
        .unwrap();
        assert_eq!(visited, ["a", "b", ""].map(PathBuf::from));
        assert!(flush_parents(&files, |file| {
            if file.parent() == Some(Path::new("b")) {
                return Err(invalid("sync failure"));
            }
            Ok(())
        })
        .is_err());
    }
    #[test]
    fn recovery_resyncs_an_already_moved_slot_before_retiring_the_journal() {
        let scratch = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../build/tmp");
        fs::create_dir_all(&scratch).unwrap();
        let base = scratch.canonicalize().unwrap().join(format!(
            "selenis-replay-move-{}-{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        fs::create_dir(&base).unwrap();
        let mut disk = Disk::open(&base, "").unwrap();
        let (from, to) = ("old/slot.dat", "new/slot.dat");
        disk.publish(&[(from.into(), b"before")]).unwrap();
        disk.parents(to).unwrap();
        let old = disk.owner.clone();
        let mut next = old.clone();
        next.files.remove(from);
        next.insert(to).unwrap();
        let record = Journal {
            old,
            next,
            change: Change::Move {
                from: from.into(),
                to: Some(to.into()),
                prior: Prior::from_bytes(Some(b"before")),
            },
        };
        stage(&base.join(JOURNAL), &record.encode().unwrap()).unwrap();
        fs::rename(base.join(from), base.join(to)).unwrap();
        for failing in [to, from] {
            let mut visited = Vec::new();
            let result = disk.finish_with_sync(&record, true, |target| {
                visited.push(target.to_owned());
                if target == base.join(failing) {
                    Err(invalid("injected sync interruption"))
                } else {
                    Ok(())
                }
            });
            assert!(result.is_err());
            assert_eq!(visited.first(), Some(&base.join(to)));
            assert_eq!(visited.last(), Some(&base.join(failing)));
            assert!(base.join(JOURNAL).is_file());
            assert_eq!(fs::read(base.join(to)).unwrap(), b"before");
        }
        drop(disk);
        let disk = Disk::open(&base, "").unwrap();
        assert_eq!(
            disk.read(to, 6, false).unwrap().as_deref(),
            Some(b"before".as_slice())
        );
        assert!(disk.read(from, 6, false).unwrap().is_none());
        assert!(!base.join(JOURNAL).exists());
        drop(disk);
        fs::remove_dir_all(base).unwrap();
    }

    #[test]
    fn replay_after_marker_rename_and_before_data_directory_sync() {
        // A crash can leave the new marker durable but an old subdirectory.
        let scratch = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../build/tmp");
        fs::create_dir_all(&scratch).unwrap();
        let base = scratch.canonicalize().unwrap().join(format!(
            "selenis-publish-{}-{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        fs::create_dir(&base).unwrap();
        let mut disk = Disk::open(&base, "").unwrap();
        disk.publish(&[("save/slot.dat".into(), b"before")])
            .unwrap();
        let old = disk.owner.clone();
        let mut next = old.clone();
        next.insert("save/slot.png").unwrap();
        let record = Journal {
            old,
            next,
            change: Change::Write(vec![
                Replacement {
                    key: "save/slot.dat".into(),
                    prior: Prior::from_bytes(Some(b"before")),
                    data: b"after",
                },
                Replacement {
                    key: "save/slot.png".into(),
                    prior: Prior::from_bytes(None),
                    data: b"thumb",
                },
            ]),
        };
        stage(&base.join(JOURNAL), &record.encode().unwrap()).unwrap();
        disk.install_stage(OWNER_STAGE, &record.next.encode().unwrap(), MARKER)
            .unwrap();
        drop(disk);
        let disk = Disk::open(&base, "").unwrap();
        assert_eq!(
            disk.read("save/slot.dat", 6, false).unwrap().unwrap(),
            b"after"
        );
        assert_eq!(
            disk.read("save/slot.png", 6, false).unwrap().unwrap(),
            b"thumb"
        );
        assert!(!base.join(JOURNAL).exists());
        drop(disk);
        fs::remove_dir_all(base).unwrap();
    }

    #[test]
    fn replay_partially_published_group_and_reject_external_changes() {
        let base = Path::new(env!("CARGO_MANIFEST_DIR"))
            .parent()
            .unwrap()
            .parent()
            .unwrap()
            .join("build/tmp");
        fs::create_dir_all(&base).unwrap();
        let nonce = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let root = base.join(format!("save-replay-{nonce}"));
        fs::create_dir(&root).unwrap();
        let mut disk = Disk::open(&root, "").unwrap();
        disk.publish(&[("A".into(), b"old")]).unwrap();
        let old = disk.owner.clone();
        let mut next = old.clone();
        next.insert("B").unwrap();
        let record = Journal {
            old,
            next,
            change: Change::Write(vec![
                Replacement {
                    key: "A".into(),
                    prior: Prior::from_bytes(Some(b"old")),
                    data: b"new",
                },
                Replacement {
                    key: "B".into(),
                    prior: Prior::from_bytes(None),
                    data: b"second",
                },
            ]),
        };
        stage(&root.join(JOURNAL), &record.encode().unwrap()).unwrap();
        disk.replace_from_stage(DATA_STAGE, b"new", "A").unwrap();
        drop(disk);
        fs::write(root.join("B"), b"outside").unwrap();
        assert!(Disk::open(&root, "").is_err());
        assert_eq!(fs::read(root.join("B")).unwrap(), b"outside");
        fs::remove_file(root.join("B")).unwrap();
        let restored = Disk::open(&root, "").unwrap();
        assert_eq!(restored.read("A", 20, false).unwrap().unwrap(), b"new");
        assert_eq!(restored.read("B", 20, false).unwrap().unwrap(), b"second");
        assert!(!root.join(JOURNAL).exists());
        drop(restored);
        let mut disk = Disk::open(&root, "").unwrap();
        for value in [b"initial".as_slice(), b"updated".as_slice()] {
            disk.publish(&[
                ("slots/sub/A".into(), value),
                ("slots/B".into(), value),
                ("C".into(), value),
            ])
            .unwrap();
        }
        drop(disk);
        let reopened = Disk::open(&root, "").unwrap();
        for name in ["slots/sub/A", "slots/B", "C"] {
            assert_eq!(reopened.read(name, 20, false).unwrap().unwrap(), b"updated");
            assert_eq!(reopened.read(name, 3, true).unwrap().unwrap(), b"upd");
        }
        fs::write(root.join("C"), b"outside change").unwrap();
        assert!(reopened.read("C", 20, false).is_err());
        drop(reopened);
        fs::remove_dir_all(root).unwrap();
    }
}
