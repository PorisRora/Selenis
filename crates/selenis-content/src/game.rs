// SPDX-License-Identifier: GPL-3.0-or-later
use crate::{
    ini::check_system_paths,
    inspect_android_launch, invalid, psb_resource_name, read_system_configuration,
    read_system_ini_section, require, resource_key,
    resources::{plain, plain_dir},
    GameInspection, IniDocument, Resources, SystemIniConfiguration, SystemIniSourceEncoding,
    MAX_SCRIPT_BYTES,
};
use std::{
    collections::BTreeMap,
    fs::{self, File},
    io::{ErrorKind, Read, Result},
    path::{Path, PathBuf},
    sync::Arc,
};

#[derive(Debug)]
pub struct PackagedGame {
    pub resources: Arc<Resources>,
    pub boot: String,
    pub display: SystemIniConfiguration,
    pub section: String,
    pub ini: IniDocument,
    pub packs: Vec<String>,
    pub directory: PathBuf,
    pub emote_directory: Option<PathBuf>,
}
enum Pack {
    Path(PathBuf),
    Document(String, File),
}
impl Pack {
    fn filename(&self) -> Result<&str> {
        match self {
            Self::Path(p) => p
                .file_name()
                .and_then(|x| x.to_str())
                .ok_or_else(|| invalid("invalid PFS name")),
            Self::Document(name, _) => Ok(name),
        }
    }
    fn load(self) -> Result<Resources> {
        match self {
            Self::Path(p) => Resources::from_pack(p),
            Self::Document(_, handle) => Resources::from_pack_file(handle),
        }
    }
}

fn add_archive(files: &mut BTreeMap<String, Pack>, pack: Pack) -> Result<()> {
    let key = pack.filename()?.to_ascii_lowercase();
    let Some((_, tail)) = key.rsplit_once(".pfs") else {
        return Ok(());
    };
    if tail.is_empty() || tail.starts_with('.') {
        require(
            files.insert(key, pack).is_none(),
            "ambiguous PFS name in game directory",
        )?;
    }
    Ok(())
}
fn family(mut files: BTreeMap<String, Pack>) -> Result<Vec<Pack>> {
    let mut base = String::from("root.pfs");
    if !files.contains_key(&base) {
        let mut candidates = files.keys().filter(|key| key.ends_with(".pfs"));
        base = candidates
            .next()
            .ok_or_else(|| invalid("no PFS family"))?
            .clone();
        require(
            candidates.next().is_none(),
            "game directory contains ambiguous PFS families",
        )?;
    }
    let base_pack = files
        .remove(&base)
        .ok_or_else(|| invalid("missing base PFS"))?;
    let prefix = base + ".";
    let mut volumes = BTreeMap::new();
    for (key, pack) in files {
        let Some(suffix) = key.strip_prefix(&prefix) else {
            continue;
        };
        if (1..=3).contains(&suffix.len()) && suffix.bytes().all(|b| b.is_ascii_digit()) {
            let n = suffix
                .parse::<u16>()
                .map_err(|_| invalid("invalid volume number"))?;
            require(
                volumes.insert(n, pack).is_none(),
                "ambiguous PFS volume number",
            )?;
        }
    }
    require(volumes.len() < 32, "too many PFS volumes")?;
    Ok(volumes
        .into_values()
        .rev()
        .chain(std::iter::once(base_pack))
        .collect())
}
fn optional_path(root: &Path, name: &str, directory: bool) -> Result<Option<PathBuf>> {
    let mut path = root.to_owned();
    let mut parts = name.split('/').peekable();
    while let Some(component) = parts.next() {
        path.push(component);
        let meta = match fs::symlink_metadata(&path) {
            Ok(m) => m,
            Err(e) if e.kind() == ErrorKind::NotFound => return Ok(None),
            Err(e) => return Err(e),
        };
        require(plain(&meta), "linked loose startup resource")?;
        if parts.peek().is_some() || directory {
            require(meta.is_dir(), "loose resource directory expected")?;
        } else {
            require(
                meta.is_file() && meta.len() <= MAX_SCRIPT_BYTES as u64,
                "invalid loose startup file",
            )?;
        }
    }
    Ok(Some(path))
}
fn loose(root: &Path, mounts: &mut Vec<Resources>) -> Result<Option<PathBuf>> {
    let mut startup = Vec::new();
    let mut remaining = MAX_SCRIPT_BYTES;
    for name in ["system.ini", "tag.ini", "macro.iet", "debug/lua/index.lua"] {
        if let Some(path) = optional_path(root, name, false)? {
            let file = File::open(path)?;
            let len = file.metadata()?.len();
            require(
                len <= remaining as u64,
                "loose startup resource budget exceeded",
            )?;
            let mut bytes = Vec::new();
            file.take(len + 1).read_to_end(&mut bytes)?;
            require(bytes.len() as u64 == len, "startup file size changed")?;
            remaining -= bytes.len();
            startup.push((name, bytes));
        }
    }
    if !startup.is_empty() {
        mounts.push(Resources::from_memory(startup)?);
    }
    for prefix in ["system", "movie"] {
        if let Some(path) = optional_path(root, prefix, true)? {
            mounts.push(Resources::from_directory(path, prefix)?);
        }
    }
    if let Some(path) = optional_path(root, "image/fg", true)? {
        let models = Resources::from_directory(&path, "image/fg")?;
        let has_psb = models.names().any(psb_resource_name);
        if has_psb {
            mounts.push(models);
            return Ok(Some(path));
        }
    }
    Ok(None)
}

impl PackagedGame {
    pub fn open(directory: impl AsRef<Path>, preferred_section: &str) -> Result<Self> {
        Self::mount(Some(directory.as_ref()), preferred_section, &[], vec![])
    }

    /// Mount a private folder, a document-only selection, or a mirror plus
    /// documents. Android supplies *owned duplicates* of SAF handles. Never
    /// reopen through /proc or seek a provider's shared cursor.
    pub fn mount(
        directory: Option<&Path>,
        preferred_section: &str,
        extra_packs: &[PathBuf],
        documents: Vec<(String, File)>,
    ) -> Result<Self> {
        require(
            matches!(preferred_section, "ANDROID" | "WINDOWS"),
            "expected ANDROID or WINDOWS profile",
        )?;
        let mut archives = BTreeMap::new();
        let mut mounts = Vec::new();
        let mut emote_directory = None;
        let directory = match directory.filter(|p| !p.as_os_str().is_empty()) {
            Some(dir) => {
                plain_dir(dir)?;
                let root = dir.canonicalize()?;
                for entry in fs::read_dir(&root)? {
                    let entry = entry?;
                    if entry.file_name().to_str().is_some() {
                        add_archive(&mut archives, Pack::Path(entry.path()))?;
                    }
                }
                emote_directory = loose(&root, &mut mounts)?;
                root
            }
            None => {
                require(
                    !documents.is_empty(),
                    "no game directory or SAF documents selected",
                )?;
                PathBuf::new()
            }
        };
        for (name, file) in documents {
            require(
                !name.contains(['/', '\\']) && resource_key(&name)? == name,
                "invalid document display name",
            )?;
            add_archive(&mut archives, Pack::Document(name, file))?;
        }
        let family = family(archives)?;
        require(
            extra_packs.len() <= 32 && extra_packs.len() + family.len() + mounts.len() <= 32,
            "too many game mounts",
        )?;
        let mut packs = Vec::new();
        for pack in extra_packs.iter().cloned().map(Pack::Path).chain(family) {
            let name = pack.filename()?.to_owned();
            mounts.push(pack.load().map_err(|e| invalid(format!("{name}: {e}")))?);
            packs.push(name);
        }
        let resources = Arc::new(Resources::chain(mounts)?);
        let mut game = Self::from_resources(resources, preferred_section)?;
        game.directory = directory;
        game.packs = packs;
        game.emote_directory = emote_directory;
        Ok(game)
    }

    pub fn from_resources(resources: Arc<Resources>, preferred_section: &str) -> Result<Self> {
        let fallback = match preferred_section {
            "ANDROID" => "WINDOWS",
            "WINDOWS" => "ANDROID",
            _ => return Err(invalid("invalid game profile")),
        };
        let input = read_system_configuration(
            &resources,
            preferred_section,
            SystemIniSourceEncoding::Utf8,
        )?;
        let ini = input.document;
        let (section, display) = if ini.sections().contains_key(preferred_section) {
            (preferred_section.to_owned(), input.configuration)
        } else {
            require(
                ini.sections().contains_key(fallback),
                "system.ini needs an ANDROID or WINDOWS section",
            )?;
            let display = read_system_ini_section(&ini, fallback)?;
            check_system_paths(&display, SystemIniSourceEncoding::Utf8)?;
            (fallback.to_owned(), display)
        };
        require(
            (1..=1920).contains(&display.width) && (1..=1080).contains(&display.height),
            "system.ini dimensions are outside the host viewport",
        )?;
        let boot = resource_key(&display.boot)?;
        let mut resources = resources;
        let mut display = display;
        if preferred_section == "ANDROID" {
            crate::inspect::resolve_android_ui(&mut resources, &boot, &ini, &mut display);
        }
        Ok(Self {
            resources,
            boot,
            display,
            section,
            ini,
            packs: Vec::new(),
            directory: PathBuf::new(),
            emote_directory: None,
        })
    }
    pub fn inspect(&self) -> Result<GameInspection> {
        inspect_android_launch(
            &self.resources,
            &self.boot,
            self.packs.len(),
            &self.display,
            true,
        )
    }
}
