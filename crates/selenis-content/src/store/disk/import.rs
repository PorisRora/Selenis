// SPDX-License-Identifier: GPL-3.0-or-later
//! A manual import may contain a whole library. It has a different commit point
//! from an in-game save. Keep the old bytes in a durable undo record until
//! every file and the new owner have reached disk. On restart the picker and
//! its temporary SAF grants are no longer needed.
use super::*;
use crate::{
    decode_bow_caret_section, decode_bow_variables_section, decode_bowg_global_data,
    decode_bowx_system_data, wire::Reader,
};

pub(super) const HEADER: &[u8] = b"Selenis import undo\n1\n";
const DROP_PICTURE: u8 = 6;
const REPLACE: u8 = 128;
const MAX_OPS: usize = FILES * 2;
const SUFFIXES: [&str; 6] = [".png", "_l.png", ".PNG", "_l.PNG", ".jpg", ".jpeg"];

struct Member {
    key: String,
    replace: bool,
    source: Option<PathBuf>,
    incoming: Prior,
}

fn validate(key: &str, kind: u8, data: &[u8]) -> Result<()> {
    match (key, kind) {
        ("save/system.dat", 3) => {
            decode_bowx_system_data(data)?;
        }
        ("save/saveg.dat", 2) => {
            decode_bowg_global_data(data)?;
        }
        ("save/system.dat" | "save/saveg.dat", _) => return Err(invalid("invalid global archive")),
        (_, 1) => {
            let a = decode_bow_archive(data, "BOWS")?;
            decode_bow_caret_section(
                a.find_section(3)
                    .ok_or_else(|| invalid("missing story cursor"))?,
            )?;
            if let Some(s) = a.find_section(30) {
                decode_bow_variables_section(s)?;
            }
        }
        (_, 4) => require(
            data.len() <= 8 << 20 && is_native_saved_table(data),
            "invalid saved Lua table",
        )?,
        // The native folder scanner cannot safely infer a permanent object
        // table. An explicit, checksummed Selenis backup can preserve one.
        (_, 7) => require(
            matches!(crate::decode_pluto(data)?.root, crate::PlutoValue::Table(_)),
            "invalid backed-up Lua table",
        )?,
        (_, 5) => require(
            data.starts_with(b"\x89PNG\r\n\x1a\n") || data.starts_with(b"\xff\xd8\xff"),
            "invalid thumbnail",
        )?,
        // Only the explicit Selenis backup index can mark an opaque script file.
        (_, 0) if !(key.ends_with(".dat") && data.starts_with(b"BOWS")) => (),
        _ => return Err(invalid("unexpected import type")),
    }
    Ok(())
}

fn picture_of_replaced_slot(key: &str, slots: &BTreeSet<String>) -> bool {
    SUFFIXES.iter().any(|suffix| {
        key.strip_suffix(suffix)
            .is_some_and(|base| slots.contains(base))
    })
}

fn staged_members(root: &Path, bytes: &[u8]) -> Result<Vec<Member>> {
    plain_dir(root)?;
    require(
        root.is_absolute() && root.canonicalize()? == root,
        "invalid import stage",
    )?;
    require(bytes.len() <= 2 * MARKER_LIMIT, "oversized import list")?;
    let mut r = Reader::new(bytes);
    let n = r.count(MAX_OPS, 6)?;
    let mut seen = BTreeSet::new();
    let mut slots = BTreeSet::new();
    let mut total = 0;
    let mut members = Vec::with_capacity(n);
    for i in 0..n {
        let flags = r.u8()?;
        let kind = flags & !REPLACE;
        let spelling =
            std::str::from_utf8(r.blob(1024)?).map_err(|_| invalid("invalid import filename"))?;
        let key = format!("save/{spelling}");
        require(
            save_key(&key)? == key && seen.insert(key.to_ascii_lowercase()),
            "duplicate or invalid save filename",
        )?;
        let source = (kind != DROP_PICTURE).then(|| root.join(format!("f-{i}.part")));
        let incoming = if let Some(path) = &source {
            let data = read(path, FILE_LIMIT - total, false)?
                .ok_or_else(|| invalid("missing import member"))?;
            total += data.len();
            validate(&key, kind, &data).map_err(|e| invalid(format!("{spelling}: {e}")))?;
            if kind == 1 {
                if let Some(stem) = key.strip_suffix(".dat") {
                    slots.insert(stem.to_owned());
                }
            }
            Prior::from_bytes(Some(&data))
        } else {
            Prior::from_bytes(None)
        };
        members.push(Member {
            key,
            replace: flags & REPLACE != 0,
            source,
            incoming,
        });
    }
    r.finish()?;
    require(
        members.iter().any(|m| m.source.is_some()),
        "empty save import",
    )?;
    require(
        members
            .iter()
            .all(|m| m.source.is_some() || (m.replace && picture_of_replaced_slot(&m.key, &slots))),
        "only a confirmed stale thumbnail may be retired",
    )?;
    Ok(members)
}

fn projected(old: &Manifest, members: &[Member]) -> Result<Manifest> {
    let mut next = old.clone();
    for m in members {
        require(
            old.files.contains(&m.key) == m.replace,
            "save ownership changed after confirmation",
        )?;
        if m.incoming.present {
            next.files.insert(m.key.clone());
            for (slash, _) in m.key.match_indices('/') {
                next.dirs.insert(m.key[..slash].to_owned());
            }
        } else {
            next.files.remove(&m.key);
        }
    }
    // Decode the complete projection once to check all parents and folded
    // collisions. Per-entry scans become quadratic for large backups.
    Manifest::decode(&next.encode()?)
}

/// The caller stages closed files f-0.part ... in a private local directory.
/// The little endian list is count, then (kind | overwrite, UTF8 length, name).
/// Paths are relative to save/. No shared game directory is used by the picker.
pub fn import_isolated_saves(store: &Path, stage_dir: &Path, list: &[u8]) -> Result<()> {
    let members = staged_members(stage_dir, list)?;
    if store.exists() && !store.join(MARKER).is_file() {
        plain_dir(store)?;
        for item in fs::read_dir(store)? {
            require(
                item?.file_name() == LOCK,
                "unowned nonempty import destination",
            )?;
        }
    }
    let mut disk = Disk::acquire(store)?;
    disk.index()?;
    let prepared = disk.prepare_import(&members)?;
    disk.apply_import(&members, &prepared)
}

struct Restore<'a> {
    key: String,
    old: Option<&'a [u8]>,
    incoming: Prior,
}

struct Prepared {
    next: Manifest,
    undo: Vec<u8>,
    created: BTreeSet<String>,
}

fn parent_missing(key: &str, missing: &BTreeSet<String>) -> bool {
    key.rsplit_once('/')
        .is_some_and(|(dir, _)| missing.contains(dir))
}

impl Disk {
    fn absent_dirs(&self, old: &Manifest, next: &Manifest) -> Result<BTreeSet<String>> {
        let mut missing = BTreeSet::new();
        for key in next.dirs.difference(&old.dirs) {
            if parent_missing(key, &missing) {
                missing.insert(key.clone());
                continue;
            }
            let dir = self.path(key)?;
            match plain_dir(&dir) {
                Ok(()) => (),
                Err(e) if e.kind() == ErrorKind::NotFound => {
                    missing.insert(key.clone());
                }
                Err(e) => return Err(e),
            }
        }
        Ok(missing)
    }
    fn prepare_import(&self, members: &[Member]) -> Result<Prepared> {
        let next = projected(&self.owner, members)?;
        let mut total = self.sizes.values().sum::<u64>();
        for m in members {
            total -= self.size(&m.key).unwrap_or(0);
            total += m.incoming.size as u64;
        }
        require(total <= FILE_LIMIT as u64, "import exceeds save budget")?;
        let mut buf = HEADER.to_vec();
        append(&mut buf, &self.owner.encode()?);
        buf.extend_from_slice(hash(&next.encode()?).as_bytes());
        buf.extend_from_slice(&(members.len() as u32).to_le_bytes());
        let created = self.absent_dirs(&self.owner, &next)?;
        let incoming: BTreeSet<_> = members
            .iter()
            .filter(|m| m.incoming.present)
            .map(|m| m.key.as_str())
            .collect();
        for m in members {
            let old = self.read(&m.key, FILE_LIMIT, false)?;
            require(
                old.is_some() == m.replace
                    && (m.replace
                        || parent_missing(&m.key, &created)
                        || metadata(&self.path(&m.key)?)?.is_none()),
                "existing save not confirmed",
            )?;
            if m.source.is_none() {
                for suffix in SUFFIXES {
                    if let Some(stem) = m.key.strip_suffix(suffix) {
                        let slot = format!("{stem}.dat");
                        require(
                            !self.owner.files.contains(&slot) || incoming.contains(slot.as_str()),
                            "thumbnail still belongs to another slot",
                        )?;
                    }
                }
            }
            append(&mut buf, m.key.as_bytes());
            put_prior(&mut buf, &m.incoming);
            append(&mut buf, old.as_deref().unwrap_or_default());
            require(
                buf.len() <= JOURNAL_LIMIT - 40,
                "import rollback budget exceeded",
            )?;
        }
        for dir in next.dirs.difference(&self.owner.dirs) {
            buf.push(u8::from(created.contains(dir)));
        }
        require(
            buf.len() <= JOURNAL_LIMIT - 40,
            "import rollback budget exceeded",
        )?;
        buf.extend_from_slice(hash(&buf).as_bytes());
        Ok(Prepared {
            next,
            undo: buf,
            created,
        })
    }

    fn apply_import(&mut self, members: &[Member], prepared: &Prepared) -> Result<()> {
        let Prepared {
            next,
            undo,
            created,
        } = prepared;
        self.verify_owner()?;
        let journal = self.path(JOURNAL)?;
        let pending = self.path(JOURNAL_STAGE)?;
        require(metadata(&journal)?.is_none(), "save journal busy")?;
        stage(&pending, undo)?;
        fs::rename(&pending, &journal)?;
        sync_parent(&journal)?;
        let apply = || -> Result<()> {
            for dir in created {
                let p = self.path(dir)?;
                fs::create_dir(&p)?;
                sync_parent(&p)?;
            }
            for m in members {
                if let Some(src) = &m.source {
                    let incoming = read(src, m.incoming.size, false)?;
                    require(
                        m.incoming.matches(incoming.as_deref()),
                        "staged import changed",
                    )?;
                    self.replace_from_stage(
                        DATA_STAGE,
                        incoming
                            .as_deref()
                            .ok_or_else(|| invalid("missing staged import"))?,
                        &m.key,
                    )?;
                } else {
                    let dest = self.path(&m.key)?;
                    fs::remove_file(&dest)?;
                    sync_parent(&dest)?;
                }
            }
            if next != &self.owner {
                self.replace_from_stage(OWNER_STAGE, &next.encode()?, MARKER)?;
            }
            fs::remove_file(&journal)
        };
        if let Err(error) = apply() {
            self.undo_import(undo)
                .map_err(|e| invalid(format!("incomplete import, reopen for recovery: {e}")))?;
            return Err(error);
        }
        sync_parent(&journal)
    }

    pub(super) fn undo_import(&mut self, journal: &[u8]) -> Result<()> {
        require(
            journal.len() >= HEADER.len() + 40 && journal.len() <= JOURNAL_LIMIT,
            "invalid import undo size",
        )?;
        let (body, checksum) = journal.split_at(journal.len() - 40);
        require(
            hash(body).as_bytes() == checksum,
            "invalid import undo checksum",
        )?;
        let mut reader = Reader::new(
            body.strip_prefix(HEADER)
                .ok_or_else(|| invalid("invalid import undo header"))?,
        );
        let old = Manifest::decode(reader.blob(MARKER_LIMIT)?)?;
        let next_hash = reader.take(40)?;
        let n = reader.count(MAX_OPS, 58)?;
        require(n > 0, "empty import undo")?;
        let mut seen = BTreeSet::new();
        let mut records = Vec::with_capacity(n);
        let mut projected = old.clone();
        let mut previous = 0usize;
        for _ in 0..n {
            let key = key_from(reader.blob(1024)?)?;
            require(
                key.starts_with("save/") && seen.insert(key.to_ascii_lowercase()),
                "invalid import key",
            )?;
            let incoming = read_prior(&mut reader)?;
            let data = reader.blob(FILE_LIMIT - previous)?;
            previous += data.len();
            let prior = old.files.contains(&key).then_some(data);
            require(
                prior.is_some() || (data.is_empty() && incoming.present),
                "unknown prior save member",
            )?;
            if incoming.present {
                for (slash, _) in key.match_indices('/') {
                    projected.dirs.insert(key[..slash].to_owned());
                }
                projected.files.insert(key.clone());
            } else {
                projected.files.remove(&key);
            }
            records.push(Restore {
                key,
                old: prior,
                incoming,
            });
        }
        let mut created = BTreeSet::new();
        for dir in projected.dirs.difference(&old.dirs) {
            match reader.u8()? {
                0 => (),
                1 => {
                    created.insert(dir.clone());
                }
                _ => return Err(invalid("invalid import folder record")),
            }
        }
        reader.finish()?;
        let encoded = projected.encode()?;
        require(
            hash(&encoded).as_bytes() == next_hash && Manifest::decode(&encoded)? == projected,
            "import ownership mismatch",
        )?;
        let owner = read(&self.path(MARKER)?, MARKER_LIMIT, false)?
            .ok_or_else(|| invalid("missing import owner"))?;
        require(
            owner == encoded || owner == old.encode()?,
            "unrelated owner during import rollback",
        )?;
        // Check the complete set before touching anything, including on a
        // second restart while a previous rollback was still in progress.
        let missing = self.absent_dirs(&old, &projected)?;
        require(
            missing.is_subset(&created),
            "existing import directories disappeared",
        )?;
        let mut changes = Vec::new();
        for m in &records {
            if parent_missing(&m.key, &missing) {
                require(m.old.is_none(), "missing prior directory")?;
                continue;
            }
            let current = read(&self.path(&m.key)?, FILE_LIMIT, false)?;
            if current.as_deref() != m.old {
                require(
                    m.incoming.matches(current.as_deref()),
                    "save changed outside pending import",
                )?;
                changes.push(m);
            }
        }
        for (name, limit) in [(OWNER_STAGE, MARKER_LIMIT), (DATA_STAGE, FILE_LIMIT)] {
            let p = self.path(name)?;
            if let Some(meta) = metadata(&p)? {
                require(meta.len() <= limit as u64, "unexpected import stage size")?;
                fs::remove_file(&p)?;
                sync_parent(&p)?;
            }
        }
        for m in changes {
            if let Some(raw) = m.old {
                self.replace_from_stage(DATA_STAGE, raw, &m.key)?;
            } else {
                let p = self.path(&m.key)?;
                fs::remove_file(&p)?;
                sync_parent(&p)?;
            }
        }
        for dir in created.iter().rev() {
            if missing.contains(dir) {
                continue;
            }
            let p = self.path(dir)?;
            if fs::read_dir(&p)?.next().transpose()?.is_none() {
                fs::remove_dir(&p)?;
                sync_parent(&p)?;
            }
        }
        if owner != old.encode()? {
            self.replace_from_stage(OWNER_STAGE, &old.encode()?, MARKER)?;
        }
        self.owner = old;
        let path = self.path(JOURNAL)?;
        fs::remove_file(&path)?;
        sync_parent(&path)
    }
}

#[cfg(test)]
mod tests;
