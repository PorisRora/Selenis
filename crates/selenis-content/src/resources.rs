// SPDX-License-Identifier: GPL-3.0-or-later
//! One immutable index of winning members. No payload extraction, global
//! seek position, provider fall-through after an error or per-request reindex.
use crate::{
    invalid,
    paths::{key_ref, list_keys},
    require, resource_key,
    wire::Reader,
    MAX_SCRIPT_BYTES,
};
use sha1::{Digest, Sha1};
use std::{
    collections::{BTreeMap, HashSet},
    fs::{self, File, Metadata},
    io::{self, ErrorKind, Read, Result, Seek, SeekFrom},
    path::{Path, PathBuf},
    sync::{
        atomic::{AtomicUsize, Ordering},
        Arc,
    },
    time::{SystemTime, UNIX_EPOCH},
};

const MAX_FILES: usize = 131_072;
const MAX_INDEX: usize = 16 << 20;
const MAX_EXTENT: u64 = 1 << 32;
// A single Serica model part is the largest supported whole-file consumer.
// Scripts use Resources::read and keep their independent 64 MiB ceiling.
const MAX_WHOLE_RESOURCE: usize = 256 << 20;
pub const STREAM_CHUNK: usize = 64 << 10;

pub(crate) fn plain(meta: &Metadata) -> bool {
    #[cfg(windows)]
    {
        use std::os::windows::fs::MetadataExt;
        if meta.file_attributes() & 0x400 != 0 {
            return false;
        }
    }
    !meta.file_type().is_symlink()
}
pub(crate) fn regular(path: &Path) -> Result<Metadata> {
    let meta = fs::symlink_metadata(path)?;
    require(
        plain(&meta) && meta.is_file(),
        "expected regular non-linked file",
    )?;
    Ok(meta)
}
pub(crate) fn plain_dir(path: &Path) -> Result<()> {
    let meta = fs::symlink_metadata(path)?;
    require(
        plain(&meta) && meta.is_dir(),
        "expected regular non-linked directory",
    )
}
pub(crate) fn timestamp(t: SystemTime) -> i64 {
    match t.duration_since(UNIX_EPOCH) {
        Ok(d) => d.as_secs() as i64,
        Err(e) => -(e.duration().as_secs() as i64) - i64::from(e.duration().subsec_nanos() != 0),
    }
}
fn read_exact_at(file: &File, mut offset: u64, mut dst: &mut [u8]) -> Result<()> {
    while !dst.is_empty() {
        #[cfg(unix)]
        let result = std::os::unix::fs::FileExt::read_at(file, dst, offset);
        #[cfg(windows)]
        let result = std::os::windows::fs::FileExt::seek_read(file, dst, offset);
        match result {
            Ok(0) => {
                return Err(io::Error::new(
                    ErrorKind::UnexpectedEof,
                    "truncated mounted extent",
                ))
            }
            Ok(n) => {
                offset += n as u64;
                dst = &mut dst[n..];
            }
            Err(e) if e.kind() == ErrorKind::Interrupted => continue,
            Err(e) => return Err(e),
        }
    }
    Ok(())
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PackFormat {
    Pf6,
    Pf8,
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PackMemberExtent {
    pub archive_offset: u64,
    pub size: u64,
}
impl PackMemberExtent {
    pub fn tell(self, backing: i64) -> i64 {
        if backing < 0 {
            return -1;
        }
        (backing as u64)
            .checked_sub(self.archive_offset)
            .filter(|n| *n <= self.size)
            .map_or(-1, |n| n as i64)
    }
}
#[derive(Debug)]
enum Backing {
    File(File),
    Memory(Vec<u8>),
}
impl Backing {
    fn len(&self) -> Result<u64> {
        match self {
            Self::Memory(bytes) => Ok(bytes.len() as u64),
            Self::File(file) => {
                let meta = file.metadata()?;
                require(meta.is_file(), "document must be a regular seekable file")?;
                Ok(meta.len())
            }
        }
    }
    fn fill(&self, at: u64, dst: &mut [u8]) -> Result<()> {
        match self {
            Self::File(file) => read_exact_at(file, at, dst),
            Self::Memory(data) => {
                let start = usize::try_from(at).map_err(|_| invalid("invalid resource offset"))?;
                let bytes = data
                    .get(start..)
                    .and_then(|tail| tail.get(..dst.len()))
                    .ok_or_else(|| invalid("short memory resource"))?;
                dst.copy_from_slice(bytes);
                Ok(())
            }
        }
    }
}
#[derive(Debug)]
struct Lease(Arc<AtomicUsize>);
impl Lease {
    fn new(count: &Arc<AtomicUsize>) -> Result<Self> {
        count
            .try_update(Ordering::Relaxed, Ordering::Relaxed, |n| {
                (n < 32).then_some(n + 1)
            })
            .map_err(|_| invalid("too many open loose resource streams"))?;
        Ok(Self(count.clone()))
    }
}
impl Drop for Lease {
    fn drop(&mut self) {
        self.0.fetch_sub(1, Ordering::Relaxed);
    }
}
#[derive(Debug)]
struct Source {
    backing: Backing,
    pack: Option<PackFormat>,
    mask: Option<[u8; 20]>,
    _lease: Option<Lease>,
}
impl Source {
    fn fill(&self, extent: PackMemberExtent, offset: u64, dst: &mut [u8]) -> Result<()> {
        self.backing.fill(extent.archive_offset + offset, dst)?;
        if let Some(mask) = &self.mask {
            // PF8 uses a member-relative phase, including after arbitrary seeks.
            let phase = (offset % 20) as usize;
            let mut cycle = *mask;
            cycle.rotate_left(phase);
            for chunk in dst.chunks_mut(20) {
                for (b, m) in chunk.iter_mut().zip(&cycle) {
                    *b ^= *m;
                }
            }
        }
        Ok(())
    }
}
#[derive(Debug)]
struct Directory {
    root: PathBuf,
    active: Arc<AtomicUsize>,
}
#[derive(Clone, Debug)]
enum Location {
    Fixed(Arc<Source>),
    Loose(Arc<Directory>, PathBuf),
}
#[derive(Clone, Debug)]
struct Member {
    location: Location,
    extent: PackMemberExtent,
}
impl Member {
    fn open(&self) -> Result<ResourceStream> {
        let source = match &self.location {
            Location::Fixed(src) => src.clone(),
            Location::Loose(dir, relative) => {
                plain_dir(&dir.root)?;
                require(
                    dir.root.canonicalize()? == dir.root,
                    "indexed directory changed",
                )?;
                let mut path = dir.root.clone();
                for part in relative.components() {
                    path.push(part);
                    require(
                        plain(&fs::symlink_metadata(&path)?),
                        "linked loose resource",
                    )?;
                }
                let lease = Lease::new(&dir.active)?;
                require(
                    regular(&path)?.len() == self.extent.size,
                    "loose resource size changed",
                )?;
                let backing = Backing::File(File::open(path)?);
                require(
                    backing.len()? == self.extent.size,
                    "loose resource size changed while opening",
                )?;
                Arc::new(Source {
                    backing,
                    pack: None,
                    mask: None,
                    _lease: Some(lease),
                })
            }
        };
        Ok(ResourceStream {
            source,
            extent: self.extent,
            position: 0,
        })
    }
}

/// The stream owns its source and survives unmounting. Clones share the same
/// fixed extent and backing handle, each with an independent sequential cursor.
#[derive(Clone, Debug)]
pub struct ResourceStream {
    source: Arc<Source>,
    extent: PackMemberExtent,
    position: u64,
}
impl ResourceStream {
    pub fn len(&self) -> u64 {
        self.extent.size
    }
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }
    /// True for an immutable member of this mount, never for a loose override.
    pub fn is_fixed_member(&self) -> bool {
        self.source._lease.is_none()
    }
    /// Only equal immutable mount members share playback restart hints.
    /// Two opens of a loose file can have the same path and length but different data.
    pub fn same_fixed_member(&self, other: &Self) -> bool {
        self.is_fixed_member()
            && self.extent == other.extent
            && Arc::ptr_eq(&self.source, &other.source)
    }
    pub fn pack_format(&self) -> Option<PackFormat> {
        self.source.pack
    }
    /// Identity of the loose file actually opened, after the directory,
    /// symlink and size checks. Fixed mount members have no loose backing.
    pub fn loose_metadata(&self) -> Result<Option<Metadata>> {
        match (&self.source._lease, &self.source.backing) {
            (Some(_), Backing::File(f)) => f.metadata().map(Some),
            (None, _) => Ok(None),
            _ => Err(invalid("inconsistent loose resource lease")),
        }
    }
    pub fn member_extent(&self) -> Option<PackMemberExtent> {
        self.source.pack.map(|_| self.extent)
    }
    pub fn read_at(&self, offset: u64, dst: &mut [u8]) -> Result<usize> {
        require(offset <= self.len(), "offset exceeds resource extent")?;
        require(dst.len() <= STREAM_CHUNK, "stream request exceeds 64 KiB")?;
        let n = (self.len() - offset).min(dst.len() as u64) as usize;
        if n != 0 {
            self.source.fill(self.extent, offset, &mut dst[..n])?;
        }
        Ok(n)
    }
    pub fn read_all(&self, limit: usize) -> Result<Vec<u8>> {
        require(
            self.len() <= limit.min(MAX_WHOLE_RESOURCE) as u64,
            "resource exceeds whole-read limit",
        )?;
        let size = self.len() as usize;
        let mut out = Vec::new();
        out.try_reserve_exact(size)
            .map_err(|_| invalid("cannot allocate resource buffer"))?;
        out.resize(size, 0);
        self.source.fill(self.extent, 0, &mut out)?;
        Ok(out)
    }
}
impl Read for ResourceStream {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize> {
        let count = buf.len().min(STREAM_CHUNK);
        let n = self.read_at(self.position, &mut buf[..count])?;
        self.position += n as u64;
        Ok(n)
    }
}
impl Seek for ResourceStream {
    fn seek(&mut self, pos: SeekFrom) -> Result<u64> {
        let next = match pos {
            SeekFrom::Start(n) => Some(n),
            SeekFrom::Current(d) => self.position.checked_add_signed(d),
            SeekFrom::End(d) => self.len().checked_add_signed(d),
        };
        self.position = next
            .filter(|&n| n <= self.len())
            .ok_or_else(|| invalid("seek outside resource"))?;
        Ok(self.position)
    }
}

#[derive(Clone, Debug, Default)]
pub struct Resources {
    members: BTreeMap<String, Member>,
    pub(crate) android_ui: Option<crate::inspect::AndroidUi>,
    pub(crate) pc_movies: BTreeMap<String, String>,
}
impl Resources {
    pub fn from_memory<K: AsRef<str>, V: Into<Vec<u8>>>(
        files: impl IntoIterator<Item = (K, V)>,
    ) -> Result<Self> {
        let mut result = Self::default();
        let mut total = 0;
        for (name, bytes) in files {
            let key = resource_key(name.as_ref())?;
            let bytes = bytes.into();
            require(
                result.members.len() < MAX_FILES && bytes.len() <= MAX_SCRIPT_BYTES - total,
                "memory mount limit exceeded",
            )?;
            total += bytes.len();
            let extent = PackMemberExtent {
                archive_offset: 0,
                size: bytes.len() as u64,
            };
            let location = Location::Fixed(Arc::new(Source {
                backing: Backing::Memory(bytes),
                mask: None,
                pack: None,
                _lease: None,
            }));
            require(
                result
                    .members
                    .insert(key, Member { location, extent })
                    .is_none(),
                "duplicate normalized resource",
            )?;
        }
        Ok(result)
    }
    pub fn from_pack(path: impl AsRef<Path>) -> Result<Self> {
        regular(path.as_ref())?;
        Self::from_pack_file(File::open(path)?)
    }
    pub fn from_pack_file(file: File) -> Result<Self> {
        parse_pack(Backing::File(file))
    }
    pub fn from_pack_bytes(bytes: Vec<u8>) -> Result<Self> {
        parse_pack(Backing::Memory(bytes))
    }
    pub fn from_directory(root: impl AsRef<Path>, prefix: &str) -> Result<Self> {
        let root = root.as_ref();
        plain_dir(root)?;
        let root = root.canonicalize()?;
        let prefix = if prefix.is_empty() {
            String::new()
        } else {
            resource_key(prefix)? + "/"
        };
        let dir = Arc::new(Directory {
            root: root.clone(),
            active: Arc::new(AtomicUsize::new(0)),
        });
        let mut result = Self::default();
        let mut pending = vec![root.clone()];
        let mut index = 0;
        let mut directories = 1;
        while let Some(path) = pending.pop() {
            for entry in fs::read_dir(path)? {
                let path = entry?.path();
                let meta = fs::symlink_metadata(&path)?;
                require(plain(&meta), "linked entry in loose subtree")?;
                if meta.is_dir() {
                    directories += 1;
                    require(
                        directories <= MAX_FILES,
                        "too many directories in loose subtree",
                    )?;
                    pending.push(path);
                    continue;
                }
                require(
                    meta.is_file() && meta.len() <= MAX_EXTENT && result.members.len() < MAX_FILES,
                    "unsupported loose resource or file budget exceeded",
                )?;
                let relative = path
                    .strip_prefix(&root)
                    .map_err(|_| invalid("out-of-root file"))?
                    .to_owned();
                let name = relative
                    .to_str()
                    .ok_or_else(|| invalid("non UTF-8 loose name"))?;
                let key = resource_key(&format!("{prefix}{name}"))?;
                index += std::mem::size_of::<Member>()
                    + key.len()
                    + name.len() * if cfg!(windows) { 2 } else { 1 };
                require(index <= MAX_INDEX, "loose index limit exceeded")?;
                let location = Location::Loose(dir.clone(), relative);
                let extent = PackMemberExtent {
                    archive_offset: 0,
                    size: meta.len(),
                };
                require(
                    result
                        .members
                        .insert(key, Member { location, extent })
                        .is_none(),
                    "duplicate loose file",
                )?;
            }
        }
        Ok(result)
    }
    /// First mount wins even when its member is empty. Resolve shadowing once.
    pub fn chain(mounts: impl IntoIterator<Item = Self>) -> Result<Self> {
        let mut out = Self::default();
        for (i, mount) in mounts.into_iter().enumerate() {
            require(i < 32, "mount count exceeds 32")?;
            if out.members.is_empty() {
                out = mount;
                continue;
            }
            for (k, v) in mount.members {
                out.members.entry(k).or_insert(v);
            }
        }
        Ok(out)
    }
    /// Index aliases reuse a fixed source and its exact byte extent. Loose
    /// overrides must never be frozen, copied into another name or displaced.
    pub(crate) fn fixed_alias(&mut self, source: &Self, from: &str, to: String) -> Option<()> {
        let entry = source.members.get(from)?;
        if !matches!(entry.location, Location::Fixed(_)) || source.contains(&to) {
            return None;
        }
        self.members.insert(to, entry.clone());
        Some(())
    }

    /// Publish a complete, checked plan at mount time. A caller holding the
    /// original Arc must still see the original index, even on another platform.
    pub(crate) fn install_android_ui(
        index: &mut Arc<Self>,
        patch: Self,
        ui: crate::inspect::AndroidUi,
    ) {
        let owned = Arc::make_mut(index);
        owned.members.extend(patch.members);
        owned.pc_movies = patch.pc_movies;
        owned.android_ui = Some(ui);
    }

    pub(crate) fn has_descendants(&self, prefix: &str) -> bool {
        self.members
            .range::<str, _>((
                std::ops::Bound::Included(prefix),
                std::ops::Bound::Unbounded,
            ))
            .next()
            .is_some_and(|(name, _)| name.starts_with(prefix))
    }
    pub fn names(&self) -> impl ExactSizeIterator<Item = &str> {
        self.members.keys().map(String::as_str)
    }
    pub fn list(&self, dir: &str) -> Result<Vec<String>> {
        list_keys(self.names(), dir)
    }
    pub fn contains(&self, path: &str) -> bool {
        key_ref(path).is_ok_and(|key| self.members.contains_key(key.as_ref()))
    }
    /// Predecode only fixed members. A loose override must be opened and
    /// validated at the normal script boundary, even if it has the same name.
    pub fn fixed_stream(&self, path: &str) -> Option<ResourceStream> {
        let member = self.members.get(key_ref(path).ok()?.as_ref())?;
        if !matches!(&member.location, Location::Fixed(_)) {
            return None;
        }
        member.open().ok()
    }
    /// Resolve a movie without exposing compatibility names to scripts, file
    /// enumeration or save data. A real or unreadable original always wins.
    pub fn open_movie(&self, path: &str) -> Result<Option<ResourceStream>> {
        let key = key_ref(path)?;
        if let Some(original) = self.members.get(key.as_ref()) {
            return original.open().map(Some);
        }
        let Some(target) = self.pc_movies.get(key.as_ref()) else {
            return Ok(None);
        };
        let Some(stream) = self.open(target)? else {
            return Ok(None);
        };
        // Some desktop games use a generic .dat suffix. Leave unrelated
        // data alone. FFmpeg still validates the full container and codecs.
        let mut header = [0u8; 16];
        if stream.read_at(0, &mut header)? != header.len() {
            return Ok(None);
        }
        let supported = &header
            == b"\x30\x26\xb2\x75\x8e\x66\xcf\x11\xa6\xd9\x00\xaa\x00\x62\xce\x6c"
            || &header[4..8] == b"ftyp"
            || &header[..4] == b"OggS";
        Ok(supported.then_some(stream))
    }

    pub fn open(&self, path: &str) -> Result<Option<ResourceStream>> {
        self.members
            .get(key_ref(path)?.as_ref())
            .map(Member::open)
            .transpose()
    }
    pub fn read(&self, path: &str) -> Result<Option<Vec<u8>>> {
        self.read_bounded(path, MAX_SCRIPT_BYTES)
    }
    pub fn read_bounded(&self, path: &str, limit: usize) -> Result<Option<Vec<u8>>> {
        self.open(path)?
            .map(|stream| stream.read_all(limit))
            .transpose()
    }
    pub fn read_range(&self, path: &str, offset: u64, count: usize) -> Result<Option<Vec<u8>>> {
        let Some(stream) = self.open(path)? else {
            return Ok(None);
        };
        require(
            count <= MAX_SCRIPT_BYTES
                && offset <= stream.len()
                && count as u64 <= stream.len() - offset,
            "invalid resource range",
        )?;
        let mut buf = vec![0; count];
        stream.source.fill(stream.extent, offset, &mut buf)?;
        Ok(Some(buf))
    }
    pub fn modified_time_unix_seconds(&self, path: &str) -> Result<Option<i64>> {
        let Some(stream) = self.open(path)? else {
            return Ok(None);
        };
        match &stream.source.backing {
            Backing::File(file) => Ok(Some(timestamp(file.metadata()?.modified()?))),
            Backing::Memory(_) => Err(invalid("memory resource has no filesystem timestamp")),
        }
    }
    pub fn loose_path(&self, path: &str) -> Result<Option<PathBuf>> {
        match self
            .members
            .get(key_ref(path)?.as_ref())
            .map(|m| &m.location)
        {
            Some(Location::Loose(dir, relative)) => Ok(Some(dir.root.join(relative))),
            _ => Ok(None),
        }
    }
}

fn parse_pack(backing: Backing) -> Result<Resources> {
    let size = backing.len()?;
    require((7..=MAX_EXTENT).contains(&size), "invalid PFS archive size")?;
    let mut header = [0; 7];
    backing.fill(0, &mut header)?;
    let format = match &header[..3] {
        b"pf6" => PackFormat::Pf6,
        b"pf8" => PackFormat::Pf8,
        _ => return Err(invalid("unsupported PFS signature")),
    };
    let len = Reader::new(&header[3..]).u32()? as usize;
    require(
        (20..=MAX_INDEX).contains(&len) && len as u64 <= size - 7,
        "invalid PFS index length",
    )?;
    let mut index = vec![0; len];
    backing.fill(7, &mut index)?;
    let mut r = Reader::new(&index);
    let count = r.count(MAX_FILES, 25)?;
    require(
        count <= (len - 20) / 25,
        "PFS directory count exceeds index length",
    )?;
    let mask = (format == PackFormat::Pf8).then(|| Sha1::digest(&index).into());
    let src = Arc::new(Source {
        backing,
        pack: Some(format),
        mask,
        _lease: None,
    });
    let mut result = Resources::default();
    let mut folded = HashSet::with_capacity(count);
    let mut metadata = Vec::with_capacity(count);
    let mut ranges = Vec::with_capacity(count);
    let start = len as u64 + 7;
    for _ in 0..count {
        let name =
            std::str::from_utf8(r.blob(1024)?).map_err(|_| invalid("non UTF-8 pack filename"))?;
        let key = resource_key(name)?;
        require(
            folded.insert(key.to_ascii_lowercase()),
            "duplicate or case-colliding pack member",
        )?;
        metadata.push(r.pos as u32);
        // This field is serialized metadata. Never redirect a read to that path.
        r.blob(MAX_INDEX)?;
        let offset = r.u32()? as u64;
        let amount = r.u32()? as u64;
        require(
            offset >= start && offset <= size && amount <= size - offset,
            "invalid PFS member extent",
        )?;
        if amount != 0 {
            ranges.push((offset, offset + amount));
        }
        let extent = PackMemberExtent {
            archive_offset: offset,
            size: amount,
        };
        result.members.insert(
            key,
            Member {
                location: Location::Fixed(src.clone()),
                extent,
            },
        );
    }
    let footer = r.pos as u32;
    require(r.u32()? as usize == count + 1, "invalid PFS metadata count")?;
    for position in metadata {
        require(
            r.u32()? == position && r.u32()? == 0,
            "invalid PFS field metadata",
        )?;
    }
    require(
        r.u32()? == 0 && r.u32()? == 0 && r.u32()? == footer,
        "invalid PFS footer",
    )?;
    r.finish()?;
    ranges.sort_unstable();
    require(
        ranges.windows(2).all(|pair| pair[0].1 <= pair[1].0),
        "overlapping pack extents",
    )?;
    Ok(result)
}
