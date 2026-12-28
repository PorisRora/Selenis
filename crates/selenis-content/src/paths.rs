// SPDX-License-Identifier: GPL-3.0-or-later
use crate::{invalid, require};
use std::borrow::Cow;
use std::collections::BTreeMap;
use std::io::Result;
use std::path::{Component, Path, PathBuf};

/// Preserve case and non-ASCII spelling. Canonical resource paths never select a
/// host file directly. Use the borrowed fast path for lookup in a mounted index.
pub(crate) fn key_ref(path: &str) -> Result<Cow<'_, str>> {
    require(
        (1..=1024).contains(&path.len())
            && !path.bytes().any(|b| b.is_ascii_control() || b == b':'),
        "invalid resource path",
    )?;
    let key = if path.contains('\\') {
        Cow::Owned(path.replace('\\', "/"))
    } else {
        Cow::Borrowed(path)
    };
    require(
        !key.split('/').any(|part| matches!(part, "" | "." | "..")),
        "invalid resource path component",
    )?;
    Ok(key)
}
pub fn resource_key(path: &str) -> Result<String> {
    Ok(key_ref(path)?.into_owned())
}

pub fn save_key(path: &str) -> Result<String> {
    let key = resource_key(path)?;
    for (i, part) in key.split('/').enumerate() {
        require(
            i < 32
                && part.len() <= 240
                && !part.ends_with(['.', ' '])
                && !part.contains(['<', '>', '"', '|', '?', '*']),
            "invalid save name",
        )?;
        let folded = part.to_ascii_uppercase();
        require(
            !folded.starts_with(".SELENIS-ISOLATED-"),
            "reserved store metadata path",
        )?;
        let base = folded
            .split('.')
            .next()
            .unwrap_or_default()
            .trim_end_matches(' ');
        let port = base
            .strip_prefix("COM")
            .or_else(|| base.strip_prefix("LPT"));
        require(
            !matches!(
                base,
                "CON" | "PRN" | "AUX" | "NUL" | "CONIN$" | "CONOUT$" | "CLOCK$"
            ) && !port.is_some_and(|num| {
                matches!(num, "¹" | "²" | "³")
                    || (num.len() == 1 && num.as_bytes()[0].is_ascii_digit())
            }),
            "reserved device name",
        )?;
    }
    Ok(key)
}

pub(crate) fn list_keys<'a>(
    names: impl Iterator<Item = &'a str>,
    dir: &str,
) -> Result<Vec<String>> {
    let dir = dir.trim_end_matches(['/', '\\']);
    let prefix = if dir.is_empty() || dir == "." {
        String::new()
    } else {
        resource_key(dir)? + "/"
    };
    Ok(names
        .filter_map(|name| name.strip_prefix(&prefix))
        .filter(|tail| !tail.contains('/'))
        .map(str::to_owned)
        .collect())
}

/// Script-visible spelling and the writable key selected by the host stay distinct.
#[derive(Clone, Debug)]
pub struct SaveDataPath {
    root: PathBuf,
    script: String,
    prefix: String,
    key: String,
}
impl SaveDataPath {
    pub fn select(root: impl AsRef<Path>, configured: impl Into<String>) -> Result<Self> {
        let root = root.as_ref();
        let script = configured.into();
        require(
            root.is_absolute() && (1..=1024).contains(&script.len()) && !script.contains('\0'),
            "expected an absolute store and a configured save path",
        )?;
        let mut prefix = script.replace('\\', "/");
        while prefix.len() > 1 && prefix.ends_with('/') {
            prefix.pop();
        }
        let selected = Path::new(&prefix);
        require(
            !selected.components().any(|c| c == Component::ParentDir),
            "save path crosses parent",
        )?;
        let relative = if selected.is_absolute() {
            selected
                .strip_prefix(root)
                .map_err(|_| invalid("configured directory is outside save root"))?
        } else {
            selected
        };
        let mut parts = Vec::new();
        for part in relative.components() {
            match part {
                Component::CurDir => {}
                Component::Normal(p) => {
                    parts.push(p.to_str().ok_or_else(|| invalid("non UTF-8 save path"))?)
                }
                _ => return Err(invalid("invalid save path")),
            }
        }
        let key = if parts.is_empty() {
            String::new()
        } else {
            save_key(&parts.join("/"))?
        };
        Ok(Self {
            root: root.to_owned(),
            script,
            prefix,
            key,
        })
    }
    /// Only the host may explicitly grant a directory outside its default root.
    pub fn from_host(
        default_root: impl AsRef<Path>,
        configured: impl Into<String>,
    ) -> Result<Self> {
        let script = configured.into();
        let requested = PathBuf::from(script.replace('\\', "/"));
        let root = if requested.is_absolute() {
            require(
                requested.file_name().is_some(),
                "cannot grant a whole volume",
            )?;
            requested
        } else {
            default_root.as_ref().to_owned()
        };
        Self::select(root, script)
    }
    pub fn store_root(&self) -> &Path {
        &self.root
    }
    pub fn script_path(&self) -> &str {
        &self.script
    }
    pub fn directory(&self) -> &str {
        &self.key
    }
    pub fn file(&self, relative: &str) -> Result<String> {
        let name = save_key(relative)?;
        if self.key.is_empty() {
            Ok(name)
        } else {
            save_key(&format!("{}/{name}", self.key))
        }
    }
    pub fn names_directory(&self, path: &str) -> bool {
        let mut path = path;
        while path.len() > 1 && path.ends_with(['/', '\\']) {
            path = &path[..path.len() - 1];
        }
        path.bytes()
            .map(|b| if b == b'\\' { b'/' } else { b })
            .eq(self.prefix.bytes())
    }
    pub fn map_script_file(&self, path: &str) -> Result<Option<String>> {
        let n = self.prefix.len();
        if !matches!(path.as_bytes().get(n), Some(b'/' | b'\\'))
            || !self.names_directory(&path[..n])
        {
            return Ok(None);
        }
        let mut suffix = &path[n + 1..];
        if self.script.ends_with(['/', '\\']) && suffix.starts_with(['/', '\\']) {
            suffix = &suffix[1..];
        }
        self.file(suffix).map(Some)
    }
}

#[derive(Clone, Debug, Default)]
pub struct MagicPaths {
    paths: BTreeMap<String, String>,
    save: Option<SaveDataPath>,
}
impl MagicPaths {
    fn alias(name: &str) -> Result<()> {
        require(
            !name.contains(['/', '\\']),
            "alias must be a single component",
        )?;
        key_ref(name).map(|_| ())
    }
    pub fn set_save_data_path(&mut self, path: SaveDataPath) {
        self.save = Some(path);
    }
    pub fn set(&mut self, name: &str, target: &str) -> Result<()> {
        Self::alias(name)?;
        if target.is_empty() {
            self.paths.remove(name);
            return Ok(());
        }
        let value = match &self.save {
            Some(save) if save.names_directory(target) => {
                if save.directory().is_empty() {
                    ".".to_owned()
                } else {
                    save.directory().to_owned()
                }
            }
            Some(save) => match save.map_script_file(target)? {
                Some(key) => key,
                None => resource_key(target)?,
            },
            None => resource_key(target)?,
        };
        require(
            self.paths.len() < 128 || self.paths.contains_key(name),
            "too many path aliases",
        )?;
        self.paths.insert(name.to_owned(), value);
        Ok(())
    }
    pub fn resolve(&self, path: &str) -> Result<Option<String>> {
        if let Some(save) = &self.save {
            if let Some(key) = save.map_script_file(path)? {
                return Ok(Some(key));
            }
        }
        let Some(alias) = path.strip_prefix(':') else {
            return resource_key(path).map(Some);
        };
        require(path.len() <= 1024, "oversized alias path")?;
        let (name, suffix) = alias
            .split_once(['/', '\\'])
            .map_or((alias, None), |(n, s)| (n, Some(s)));
        Self::alias(name)?;
        if let Some(s) = suffix {
            key_ref(s)?;
        }
        let Some(target) = self.paths.get(name) else {
            return Ok(None);
        };
        match (target.as_str(), suffix) {
            (".", None) => Ok(None),
            (".", Some(s)) => resource_key(s).map(Some),
            (_, None) => Ok(Some(target.clone())),
            (_, Some(s)) => resource_key(&format!("{target}/{s}")).map(Some),
        }
    }
    /// Return a store-relative name only for a script path or alias in the
    /// selected save namespace. Regular asset paths do not cause disk probes.
    pub fn save_image_key(&self, path: &str) -> Result<Option<String>> {
        let prefix = self.save.as_ref().map_or("save", |s| s.directory());
        if !path.starts_with(':') {
            let mapped = match self.save.as_ref() {
                Some(save) => save.map_script_file(path)?,
                None if path.starts_with("save/") || path.starts_with("save\\") => {
                    Some(resource_key(path)?)
                }
                None => None,
            };
            return match mapped {
                Some(key) if prefix.is_empty() => save_key(&key).map(Some),
                Some(key) => key
                    .strip_prefix(prefix)
                    .and_then(|s| s.strip_prefix('/'))
                    .map(save_key)
                    .transpose(),
                None => Ok(None),
            };
        }
        let alias = path[1..].split(['/', '\\']).next().unwrap_or_default();
        let Some(target) = self.paths.get(alias) else {
            return Ok(None);
        };
        if prefix.is_empty() {
            if target != "." {
                return Ok(None);
            }
        } else if target != prefix
            && !target
                .strip_prefix(prefix)
                .is_some_and(|s| s.starts_with('/'))
        {
            return Ok(None);
        }
        let Some(key) = self.resolve(path)? else {
            return Ok(None);
        };
        if prefix.is_empty() {
            return save_key(&key).map(Some);
        }
        key.strip_prefix(prefix)
            .and_then(|s| s.strip_prefix('/'))
            .map(save_key)
            .transpose()
    }
    pub fn snapshot(&self) -> BTreeMap<String, String> {
        self.paths.clone()
    }
    pub fn restore_snapshot(&mut self, snapshot: &BTreeMap<String, String>) -> Result<()> {
        require(snapshot.len() <= 128, "too many aliases")?;
        let mut next = BTreeMap::new();
        for (name, target) in snapshot {
            Self::alias(name)?;
            let key =
                if target == "." && self.save.as_ref().is_some_and(|s| s.directory().is_empty()) {
                    target.clone()
                } else {
                    resource_key(target)?
                };
            next.insert(name.clone(), key);
        }
        self.paths = next;
        Ok(())
    }
}
