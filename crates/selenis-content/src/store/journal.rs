// SPDX-License-Identifier: GPL-3.0-or-later
//! Selenis v1 owner and replacement journal. The SHA-1 text is the on-disk
//! generation checksum, never relied on as authentication of an untrusted root.
use super::*;
use crate::wire::Reader;
use sha1::{Digest, Sha1};

pub(super) const MARKER: &str = ".selenis-isolated-owner";
pub(super) const LOCK: &str = ".selenis-isolated-lock";
pub(super) const JOURNAL: &str = ".selenis-isolated-slot-journal";
pub(super) const JOURNAL_STAGE: &str = ".selenis-isolated-slot-journal-stage";
pub(super) const DATA_STAGE: &str = ".selenis-isolated-slot-data-stage";
pub(super) const OWNER_STAGE: &str = ".selenis-isolated-slot-owner-stage";
pub(super) const MARKER_LIMIT: usize = 16 << 20;
pub(super) const JOURNAL_LIMIT: usize = FILE_LIMIT + 2 * MARKER_LIMIT + 8192;

const OWNER_HEADER: &[u8] = b"Selenis isolated store\n1\n";
const HEADER: &[u8] = b"Selenis file transaction\n1\n";
const MOVE_HEADER: &[u8] = b"Selenis file move\n1\n";

#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub(super) struct Manifest {
    pub dirs: BTreeSet<String>,
    pub files: BTreeSet<String>,
}
pub(super) fn key_from(bytes: &[u8]) -> Result<String> {
    let s = std::str::from_utf8(bytes).map_err(|_| invalid("non UTF-8 store member"))?;
    let key = save_key(s)?;
    require(key == s, "noncanonical store member")?;
    Ok(key)
}
pub(super) fn append(bytes: &mut Vec<u8>, value: &[u8]) {
    bytes.extend_from_slice(&(value.len() as u32).to_le_bytes());
    bytes.extend_from_slice(value);
}
pub(super) fn hash(bytes: &[u8]) -> String {
    format!("{:x}", Sha1::digest(bytes))
}
impl Manifest {
    pub fn decode(bytes: &[u8]) -> Result<Self> {
        let mut r = Reader::new(
            bytes
                .strip_prefix(OWNER_HEADER)
                .ok_or_else(|| invalid("invalid owner header"))?,
        );
        let dirs = r.count(FILES, 5)?;
        let files = r.count(FILES, 5)?;
        let mut result = Self::default();
        let mut folded = BTreeSet::new();
        for i in 0..dirs + files {
            let key = key_from(r.blob(1024)?)?;
            require(
                folded.insert(key.to_ascii_lowercase()),
                "duplicate or colliding save member",
            )?;
            if let Some((parent, _)) = key.rsplit_once('/') {
                require(
                    result.dirs.contains(parent),
                    "save manifest omits parent directory",
                )?;
            }
            let keys = if i < dirs {
                &mut result.dirs
            } else {
                &mut result.files
            };
            require(
                keys.last().is_none_or(|p| p < &key),
                "save manifest is not sorted",
            )?;
            keys.insert(key);
        }
        r.finish()?;
        Ok(result)
    }
    pub fn encode(&self) -> Result<Vec<u8>> {
        require(
            self.files.len() <= FILES && self.dirs.len() <= FILES,
            "too many save members",
        )?;
        let mut bytes = OWNER_HEADER.to_vec();
        bytes.extend_from_slice(&(self.dirs.len() as u32).to_le_bytes());
        bytes.extend_from_slice(&(self.files.len() as u32).to_le_bytes());
        for name in self.dirs.iter().chain(&self.files) {
            require(
                bytes.len() + 4 + name.len() <= MARKER_LIMIT,
                "save manifest too large",
            )?;
            append(&mut bytes, name.as_bytes());
        }
        Ok(bytes)
    }
    pub fn insert(&mut self, key: &str) -> Result<()> {
        if let Some((parent, _)) = key.rsplit_once('/') {
            require(
                self.dirs.contains(parent),
                "save destination outside owned directories",
            )?;
        }
        if self.files.contains(key) {
            return Ok(());
        }
        require(
            self.files.len() < FILES
                && !self
                    .files
                    .iter()
                    .chain(&self.dirs)
                    .any(|p| p.eq_ignore_ascii_case(key)),
            "save destination collision",
        )?;
        self.files.insert(key.to_owned());
        Ok(())
    }
}

pub(super) struct Prior {
    pub present: bool,
    pub size: usize,
    pub digest: String,
}
impl Prior {
    pub fn from_bytes(bytes: Option<&[u8]>) -> Self {
        let raw = bytes.unwrap_or_default();
        Self {
            present: bytes.is_some(),
            size: raw.len(),
            digest: hash(raw),
        }
    }
    pub fn matches(&self, bytes: Option<&[u8]>) -> bool {
        self.present == bytes.is_some()
            && bytes.unwrap_or_default().len() == self.size
            && hash(bytes.unwrap_or_default()) == self.digest
    }
}
pub(super) struct Replacement<'a> {
    pub key: String,
    pub prior: Prior,
    pub data: &'a [u8],
}
pub(super) enum Change<'a> {
    Write(Vec<Replacement<'a>>),
    Move {
        from: String,
        to: Option<String>,
        prior: Prior,
    },
}
pub(super) struct Journal<'a> {
    pub old: Manifest,
    pub next: Manifest,
    pub change: Change<'a>,
}
fn length(r: &mut Reader<'_>) -> Result<usize> {
    let n = r.u32()? as usize;
    require(
        n <= FILE_LIMIT && r.u32()? == 0,
        "invalid transaction member length",
    )?;
    Ok(n)
}
pub(super) fn read_prior(r: &mut Reader<'_>) -> Result<Prior> {
    let flag = r.u8()?;
    let size = length(r)?;
    require(
        flag <= 1 && (flag == 1 || size == 0),
        "invalid prior file state",
    )?;
    let digest = std::str::from_utf8(r.take(40)?)
        .map_err(|_| invalid("invalid prior checksum"))?
        .to_owned();
    require(
        digest.bytes().all(|b| b.is_ascii_hexdigit()),
        "invalid checksum digits",
    )?;
    Ok(Prior {
        present: flag != 0,
        size,
        digest,
    })
}
pub(super) fn put_prior(bytes: &mut Vec<u8>, prior: &Prior) {
    bytes.push(prior.present as u8);
    bytes.extend_from_slice(&(prior.size as u64).to_le_bytes());
    bytes.extend_from_slice(prior.digest.as_bytes());
}
impl<'a> Journal<'a> {
    pub fn encode(&self) -> Result<Vec<u8>> {
        let mut bytes = match &self.change {
            Change::Write(_) => HEADER,
            Change::Move { .. } => MOVE_HEADER,
        }
        .to_vec();
        append(&mut bytes, &self.old.encode()?);
        append(&mut bytes, &self.next.encode()?);
        match &self.change {
            Change::Write(files) => {
                bytes.extend_from_slice(&(files.len() as u32).to_le_bytes());
                for file in files {
                    append(&mut bytes, file.key.as_bytes());
                    put_prior(&mut bytes, &file.prior);
                    bytes.extend_from_slice(&(file.data.len() as u64).to_le_bytes());
                    bytes.extend_from_slice(file.data);
                }
            }
            Change::Move { from, to, prior } => {
                append(&mut bytes, from.as_bytes());
                append(&mut bytes, to.as_deref().unwrap_or_default().as_bytes());
                put_prior(&mut bytes, prior);
            }
        }
        let digest = hash(&bytes);
        bytes.extend_from_slice(digest.as_bytes());
        require(bytes.len() <= JOURNAL_LIMIT, "transaction exceeds limit")?;
        Ok(bytes)
    }
    pub fn parse(bytes: &'a [u8]) -> Result<Self> {
        require(
            bytes.len() >= 40 && bytes.len() <= JOURNAL_LIMIT,
            "invalid transaction extent",
        )?;
        let (body, digest) = bytes.split_at(bytes.len() - 40);
        require(
            hash(body).as_bytes() == digest,
            "transaction checksum differs",
        )?;
        let is_move = body.starts_with(MOVE_HEADER);
        let header = if is_move { MOVE_HEADER } else { HEADER };
        let mut r = Reader::new(
            body.strip_prefix(header)
                .ok_or_else(|| invalid("invalid transaction header"))?,
        );
        let old = Manifest::decode(r.blob(MARKER_LIMIT)?)?;
        let next = Manifest::decode(r.blob(MARKER_LIMIT)?)?;
        let mut projected = old.clone();
        let change = if is_move {
            let from = key_from(r.blob(1024)?)?;
            let raw = r.blob(1024)?;
            let to = if raw.is_empty() {
                None
            } else {
                Some(key_from(raw)?)
            };
            let prior = read_prior(&mut r)?;
            require(
                prior.present && projected.files.remove(&from),
                "unowned move source",
            )?;
            if let Some(name) = &to {
                require(!old.files.contains(name), "move destination occupied")?;
                projected.insert(name)?;
            }
            Change::Move { from, to, prior }
        } else {
            let n = r.count(MAX_GROUP, 61)?;
            require(n != 0, "empty save group")?;
            let mut seen = BTreeSet::new();
            let mut files = Vec::new();
            for _ in 0..n {
                let key = key_from(r.blob(1024)?)?;
                let prior = read_prior(&mut r)?;
                require(
                    seen.insert(key.clone()) && old.files.contains(&key) == prior.present,
                    "duplicate or mismatched transaction key",
                )?;
                projected.insert(&key)?;
                let size = length(&mut r)?;
                let data = r.take(size)?;
                files.push(Replacement { key, prior, data });
            }
            Change::Write(files)
        };
        r.finish()?;
        require(projected == next, "transaction changes unrelated ownership")?;
        Ok(Self { old, next, change })
    }
}
