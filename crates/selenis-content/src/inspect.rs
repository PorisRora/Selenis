// SPDX-License-Identifier: GPL-3.0-or-later
//! Android preflight over the same winning index used by the runtime. Only
//! known executable token sequences influence platform selection.
mod pc;
use crate::{ResourceStream, Resources, SystemIniConfiguration};
pub(crate) use pc::{resolve_android_ui, AndroidUi};
use std::{collections::BTreeSet, io::Result};

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct GameInspection {
    pub can_launch: bool,
    pub status: String,
    pub framework: String,
    pub script_os_mode: String,
    pub entry: Option<String>,
    pub pack_count: usize,
    pub has_emote: bool,
    pub languages: BTreeSet<String>,
    pub windows: BTreeSet<String>,
    pub android: BTreeSet<String>,
    pub other_platforms: BTreeSet<String>,
    pub missing_required: BTreeSet<String>,
    pub missing_languages: BTreeSet<String>,
    /// An explicitly named UI root with no entries in the effective resource index.
    pub missing_ui_root: Option<String>,
    pub reason_code: String,
    pub detail: String,
}
impl Default for GameInspection {
    fn default() -> Self {
        Self {
            can_launch: false,
            status: "blocked_invalid_mount".into(),
            framework: "unknown".into(),
            script_os_mode: "none".into(),
            entry: None,
            pack_count: 0,
            has_emote: false,
            languages: BTreeSet::new(),
            windows: BTreeSet::new(),
            android: BTreeSet::new(),
            other_platforms: BTreeSet::new(),
            missing_required: BTreeSet::new(),
            missing_languages: BTreeSet::new(),
            missing_ui_root: None,
            reason_code: "INVALID_MOUNT".into(),
            detail: "The game resources could not be mounted.".into(),
        }
    }
}
impl GameInspection {
    pub fn json(&self) -> String {
        let missing = self
            .missing_required
            .union(&self.missing_languages)
            .collect::<Vec<_>>();
        let reason = (!self.reason_code.is_empty()).then_some(&self.reason_code);
        serde_json::json!({
            "schema_version": 1, "can_launch": self.can_launch, "status": self.status,
            "framework": self.framework, "script_os_mode": self.script_os_mode, "entry": self.entry,
            "pack_count": self.pack_count, "has_emote": self.has_emote, "languages": self.languages,
            "tables": { "windows": self.windows, "android": self.android,
                "other_platforms": self.other_platforms, "missing": missing,
                "missing_required": self.missing_required, "missing_languages": self.missing_languages },
            "missing_ui_root": self.missing_ui_root,
            "reason_code": reason, "detail": self.detail
        }).to_string()
    }
    pub fn pc_touch_compat(&self) -> bool {
        self.can_launch && self.script_os_mode == "forced_windows"
    }
    fn table(&mut self, name: &str) {
        let Some(stem) = name
            .strip_prefix("system/table/list_")
            .and_then(|s| s.strip_suffix(".tbl"))
        else {
            return;
        };
        let (platform, lang) = stem
            .split_once('_')
            .map_or((stem, None), |(p, l)| (p, Some(l)));
        let tables = match platform {
            "android" => &mut self.android,
            "windows" => &mut self.windows,
            "ios" | "ps4" | "switch" | "vita" | "wasm" => &mut self.other_platforms,
            _ => return,
        };
        if let Some(lang) = lang {
            if lang.is_empty() || !lang.bytes().all(|b| identifier(b) || b == b'-') {
                return;
            }
            self.languages.insert(lang.to_owned());
        }
        tables.insert(format!("list_{stem}.tbl"));
    }
}
pub fn psb_resource_name(name: &str) -> bool {
    name.rsplit_once('.')
        .is_some_and(|(_, ext)| ext.eq_ignore_ascii_case("psb"))
}
pub fn supported_psb_resource_header(stream: &ResourceStream) -> Result<bool> {
    let mut header = [0u8; 8];
    if stream.read_at(0, &mut header)? != 8 || &header[..4] != b"PSB\0" || header[5] != 0 {
        return Ok(false);
    }
    let flags = u16::from_le_bytes([header[6], header[7]]);
    Ok(match header[4] {
        2 => stream.len() >= 40,
        3 | 4 => {
            (flags == 0 || flags & 3 != 0) && stream.len() >= if header[4] == 3 { 44 } else { 56 }
        }
        _ => false,
    })
}
fn inspect_model(resources: &Resources, key: &str) -> Result<bool> {
    let Some(stream) = resources.open(key)? else {
        return Ok(false);
    };
    if !stream.is_empty() {
        return supported_psb_resource_header(&stream);
    }
    // SAF inspection may mirror names without copying loose model bodies.
    if stream.pack_format().is_some() || !key.starts_with("image/fg/") {
        return Ok(false);
    }
    let Some(path) = resources.loose_path(key)? else {
        return Ok(false);
    };
    let mirror = path.ancestors().nth(key.split('/').count());
    Ok(mirror.is_some_and(|p| {
        p.is_absolute()
            && p.parent()
                .and_then(|d| d.file_name())
                .is_some_and(|d| d == "game-inspect")
            && path.ends_with(key)
    }))
}
impl Resources {
    pub fn psb_files(&self) -> impl Iterator<Item = &str> {
        self.names().filter(|name| psb_resource_name(name))
    }
    pub fn first_supported_psb(&self) -> Result<Option<&str>> {
        for name in self.psb_files() {
            if let Some(stream) = self.open(name)? {
                if supported_psb_resource_header(&stream)? {
                    return Ok(Some(name));
                }
            }
        }
        Ok(None)
    }
}

fn identifier(c: u8) -> bool {
    c.is_ascii_alphanumeric() || c == b'_'
}
fn long_end(s: &[u8], at: usize) -> Option<usize> {
    if s.get(at) != Some(&b'[') {
        return None;
    }
    let mut i = at + 1;
    while s.get(i) == Some(&b'=') {
        i += 1;
    }
    if s.get(i) != Some(&b'[') {
        return None;
    }
    let depth = i - at - 1;
    i += 1;
    while i < s.len() {
        if s[i] != b']' {
            i += 1;
            continue;
        }
        let start = i;
        i += 1;
        while s.get(i) == Some(&b'=') {
            i += 1;
        }
        if i - start - 1 == depth && s.get(i) == Some(&b']') {
            return Some(i + 1);
        }
    }
    Some(s.len())
}
struct Tokens<'a>(Vec<&'a str>);
impl<'a> Tokens<'a> {
    fn scan(bytes: &'a [u8]) -> Self {
        let mut i = 0;
        let mut out = Vec::new();
        while i < bytes.len() {
            let start = i;
            let c = bytes[i];
            if c <= 32 {
                i += 1;
                continue;
            }
            if (c == b'-' || c == b'/') && bytes.get(i + 1) == Some(&c) {
                i += 2;
                if let Some(end) = long_end(bytes, i) {
                    i = end;
                } else {
                    while i < bytes.len() && !matches!(bytes[i], b'\r' | b'\n') {
                        i += 1;
                    }
                }
                continue;
            }
            if c == b'\'' || c == b'"' {
                i += 1;
                while i < bytes.len() {
                    let ch = bytes[i];
                    i += 1;
                    if ch == c {
                        break;
                    }
                    if ch == b'\\' && i < bytes.len() {
                        i += 1;
                    }
                }
            } else if let Some(end) = long_end(bytes, i) {
                i = end;
            } else if identifier(c) {
                i += 1;
                while i < bytes.len() && identifier(bytes[i]) {
                    i += 1;
                }
            } else {
                i += 1;
                if matches!(c, b'=' | b'.') && bytes.get(i) == Some(&c) {
                    i += 1;
                }
            }
            // Non-UTF-8 tokens cannot be one of the ASCII syntax literals.
            out.push(std::str::from_utf8(&bytes[start..i]).unwrap_or("\u{fffd}"));
        }
        Self(out)
    }
    fn find(&self, pattern: &[&str], start: usize) -> usize {
        self.0
            .get(start..)
            .and_then(|tail| {
                tail.windows(pattern.len())
                    .position(|w| w.iter().zip(pattern).all(|(a, b)| token_eq(a, b)))
            })
            .map_or(self.0.len(), |index| start + index)
    }
    fn has(&self, pattern: &[&str]) -> bool {
        self.find(pattern, 0) < self.0.len()
    }
    // Only inspect the literal field the boot script reads. A sibling
    // table (e.g. the CSV catalog) may follow the initialization table.
    // Unknown expressions, overrides and duplicate keys are inconclusive.
    fn ui_root(&self, script: &Tokens<'_>) -> Option<&'a str> {
        let nested = script.has(&["init", ".", "system", ".", "ui_path"]);
        if nested == script.has(&["init", ".", "ui_path"])
            || script.has(&["init", ".", "system", ".", "ui_path", "="])
            || script.has(&["init", ".", "ui_path", "="])
        {
            return None;
        }
        let tokens = self.0.strip_prefix(&["init", "=", "{"])?;
        let mut depth = 1usize;
        let mut system = false;
        let mut system_seen = false;
        let mut root = None;
        for (i, &token) in tokens.iter().enumerate() {
            let field = i == 0 || matches!(tokens[i - 1], "{" | "," | ";");
            match token {
                "{" => depth += 1,
                "}" => {
                    depth = depth.checked_sub(1)?;
                    if depth == 1 {
                        system = false;
                    }
                    if depth == 0 {
                        let tail = &tokens[i + 1..];
                        let tail = tail.strip_prefix(&[";"]).unwrap_or(tail);
                        if !tail.is_empty() {
                            let csv = tail.strip_prefix(&["csv", "=", "{"])?;
                            let body = csv
                                .strip_suffix(&[";"])
                                .unwrap_or(csv)
                                .strip_suffix(&["}"])?;
                            if body
                                .iter()
                                .any(|k| matches!(*k, "init" | "(" | ")" | "function"))
                            {
                                return None;
                            }
                        }
                        return root;
                    }
                }
                "system" if nested && depth == 1 => {
                    if !field || system_seen || !tokens[i + 1..].starts_with(&["=", "{"]) {
                        return None;
                    }
                    system_seen = true;
                    system = true;
                }
                k if nested && depth == 1 && token_eq(k, "'system'") => return None,
                k if (nested && system && depth == 2) || (!nested && depth == 1) => {
                    if token_eq(k, "'ui_path'") {
                        return None;
                    }
                    if k != "ui_path" {
                        continue;
                    }
                    if root.is_some() || !field {
                        return None;
                    }
                    let ["=", literal, "," | ";" | "}", ..] = &tokens[i + 1..] else {
                        return None;
                    };
                    let quote = literal.chars().next().filter(|c| matches!(c, '\'' | '"'))?;
                    let dir = literal.strip_prefix(quote)?.strip_suffix(quote)?;
                    if dir.len() > 96
                        || !dir
                            .bytes()
                            .all(|b| identifier(b) || matches!(b, b'/' | b'-' | b'.'))
                        || crate::paths::key_ref(dir.strip_suffix('/')?).is_err()
                    {
                        return None;
                    }
                    // forInspect may omit loose files below these roots.
                    if matches!(
                        dir.split('/').next()?,
                        "system" | "movie" | "image" | "debug"
                    ) {
                        return None;
                    }
                    root = Some(dir);
                }
                _ => {}
            }
        }
        None
    }

    fn platform_table(&self) -> bool {
        self.has(&["local", "gos", "=", "game", ".", "os"])
            && self.has(&["'list_'", "..", "gos"])
            && self.has(&[
                ":",
                "include",
                "(",
                "'system/table/'",
                "..",
                "name",
                "..",
                "'.tbl'",
                ")",
            ])
    }
    fn script_mode(&self, resources: &Resources) -> Result<Option<&'static str>> {
        let before = self.find(&["local", "gos", "=", "game", ".", "os"], 0);
        let assignment = ["game", ".", "os", "="];
        let first = self.find(&assignment, 0);
        if first + 4 >= before {
            return Ok(None);
        }
        let rhs = self.0[first + 4];
        let mut mode = if let Some(literal) = literal_os(rhs) {
            literal
        } else {
            if !rhs.bytes().next().is_some_and(identifier) {
                return Ok(None);
            }
            let helper = self.find(&[rhs, "=", "get_artemis", "(", "'os'", ")"], 0);
            let var = self.find(&[rhs, "=", "e", ":", "var", "(", "'t.os'", ")"], 0);
            let query = self.find(&["[", "'system'", "]", "=", "'os'"], 0) < first
                || self.find(&["system", "=", "'os'"], 0) < first;
            if helper >= first && !(var < first && query) {
                return Ok(None);
            }
            "dynamic"
        };
        let mut after = first + 5;
        loop {
            let pos = self.find(&assignment, after);
            if pos >= before {
                break;
            }
            if pos + 4 >= before {
                return Ok(None);
            }
            after = pos + 5;
            let rhs = self.0[pos + 4];
            if literal_os(rhs) == Some(mode) {
                continue;
            }
            let path = self.find(&["=", "'debug/lua/index.lua'"], 0);
            if rhs != "d" || path == 0 || path >= pos {
                return Ok(None);
            }
            let variable = self.0[path - 1];
            if self.find(&["d", "=", "deb", "and", "deb", ".", "fake"], first + 5) >= pos
                || self.find(
                    &["if", "e", ":", "isFileExists", "(", variable, ")", "then"],
                    first + 5,
                ) >= pos
                || self.find(&["e", ":", "include", "(", variable, ")"], first + 5) >= pos
            {
                return Ok(None);
            }
            if !resources.contains("debug/lua/index.lua") {
                continue;
            }
            let Some(script) = small_script(resources, "debug/lua/index.lua")? else {
                return Ok(None);
            };
            let debug = Tokens::scan(&script);
            let value = debug.find(&["fake", "="], 0);
            if value + 2 >= debug.0.len() || debug.find(&["fake", "="], value + 2) < debug.0.len() {
                return Ok(None);
            }
            let field = debug.0[value + 2];
            if matches!(field, "false" | "nil") {
                continue;
            }
            let Some(literal) = literal_os(field) else {
                return Ok(None);
            };
            mode = literal;
        }
        Ok(Some(mode))
    }
}
fn token_eq(actual: &str, expected: &str) -> bool {
    actual == expected
        || (expected.starts_with('\'')
            && expected.len() >= 2
            && expected.len() == actual.len()
            && actual.starts_with('"')
            && actual.ends_with('"')
            && actual.as_bytes()[1..actual.len() - 1] == expected.as_bytes()[1..expected.len() - 1])
}
fn literal_os(s: &str) -> Option<&'static str> {
    if token_eq(s, "'windows'") {
        Some("forced_windows")
    } else if token_eq(s, "'android'") {
        Some("forced_android")
    } else {
        None
    }
}
fn small_script(r: &Resources, path: &str) -> Result<Option<Vec<u8>>> {
    small_script_bounded(r, path, 2 << 20)
}
fn small_script_bounded(r: &Resources, path: &str, limit: usize) -> Result<Option<Vec<u8>>> {
    let Some(stream) = r.open(path)? else {
        return Ok(None);
    };
    if stream.len() > limit as u64 {
        return Ok(None);
    }
    stream.read_all(limit).map(Some)
}
/// Auto touch selection shares the platform decision but needs neither a
/// model header nor UI directory contents. Keep startup independent of both.
pub fn detect_pc_touch_compat(
    resources: &Resources,
    boot: &str,
    pack_count: usize,
    configuration: &SystemIniConfiguration,
) -> Result<bool> {
    Ok(startup_issue(configuration).is_none()
        && inspect_platform(resources, boot, pack_count, false, false)?.pc_touch_compat())
}

pub fn inspect_android_game(
    resources: &Resources,
    boot: &str,
    pack_count: usize,
    probe_emote: bool,
) -> Result<GameInspection> {
    inspect_platform(resources, boot, pack_count, probe_emote, true)
}

fn entry_path(resources: &Resources, boot: &str) -> Option<String> {
    let count = if crate::is_lua_entry(boot) { 1 } else { 2 };
    crate::script_candidates(boot.to_owned())
        .into_iter()
        .take(count)
        .find(|path| resources.contains(path))
}
fn includes_init(entry: &[u8]) -> bool {
    Tokens::scan(entry).has(&[":", "include", "(", "'system/init.lua'", ")"])
}

fn inspect_platform(
    resources: &Resources,
    boot: &str,
    pack_count: usize,
    probe_emote: bool,
    inspect_assets: bool,
) -> Result<GameInspection> {
    let mut out = GameInspection {
        pack_count,
        ..Default::default()
    };
    if inspect_assets {
        for name in resources.names() {
            out.table(name);
            if probe_emote
                && !out.has_emote
                && psb_resource_name(name)
                && inspect_model(resources, name)?
            {
                out.has_emote = true;
            }
        }
    }
    // Use the winning resource for platform detection too. Only non-Lua
    // entry points pass through the script loader's .iet fallback.
    let Some(boot) = entry_path(resources, boot) else {
        out.status = "blocked_missing_entry".into();
        out.reason_code = "MISSING_ENTRY".into();
        out.detail = format!("Configured BOOT entry is missing: {boot}");
        return Ok(out);
    };
    out.entry = Some(boot.clone());
    out.framework = "custom".into();
    out.can_launch = true;
    out.reason_code.clear();
    out.status = "ready_custom_script".into();
    out.detail = "Static inspection found no known launch obstacle.".into();
    let Some(entry) = small_script(resources, &boot)? else {
        return Ok(out);
    };
    if !includes_init(&entry) {
        if boot == "system/first.iet"
            && [
                "system/system/init.lua",
                "system/system/init_android.lua",
                "system/csv.lua",
            ]
            .iter()
            .all(|s| resources.contains(s))
        {
            out.framework = "legacy_dual_init".into();
            out.script_os_mode = "dynamic".into();
            out.status = "ready_legacy_android".into();
            out.detail = "Legacy Android initialization and common data are present.".into();
        }
        return Ok(out);
    }
    let Some(init) = small_script(resources, "system/init.lua")? else {
        return Ok(out);
    };
    let tokens = Tokens::scan(&init);
    if !tokens.platform_table() {
        return Ok(out);
    }
    let Some(mode) = tokens.script_mode(resources)? else {
        return Ok(out);
    };
    out.framework = "imel_table".into();
    out.script_os_mode = mode.into();
    let windows = mode == "forced_windows";
    let platform = if windows { "windows" } else { "android" };
    let prefix = format!("system/table/list_{platform}");
    let main = format!("{prefix}.tbl");
    if !resources.contains(&main) {
        out.missing_required.insert(main.clone());
    }
    for language in &out.languages {
        let path = format!("{prefix}_{language}.tbl");
        if !resources.contains(&path) {
            out.missing_languages.insert(path);
        }
    }
    if !out.missing_required.is_empty() {
        out.can_launch = false;
        out.status = format!("blocked_missing_{platform}_tables");
        out.reason_code = format!("MISSING_{}_TABLES", platform.to_ascii_uppercase());
        out.detail = "The platform table requested by the startup script is missing.".into();
    } else {
        if !windows && mode == "dynamic" {
            if let Some(ui) = resources.android_ui {
                ui.describe(&mut out);
                return Ok(out);
            }
        }
        out.status = if windows {
            "ready_script_windows"
        } else {
            "ready_android_tables"
        }
        .into();
        out.detail = "The platform table requested by the startup script is present.".into();
        if inspect_assets {
            let sample = match small_script_bounded(resources, &main, 512 * 1024) {
                Ok(sample) => sample,
                // This additional check is advisory. An unreadable probe must
                // not change the platform decision or prevent a launch.
                Err(_) => {
                    out.detail = "The platform table is present but could not be inspected.".into();
                    return Ok(out);
                }
            };
            if let Some(bytes) = sample {
                let table = Tokens::scan(bytes.strip_prefix(b"\xef\xbb\xbf").unwrap_or(&bytes));
                if let Some(root) = table.ui_root(&tokens) {
                    if !resources.has_descendants(root) {
                        out.missing_ui_root = Some(root.to_owned());
                        out.detail =
                            format!("No mounted resources under the declared UI path {root}");
                    }
                }
            }
        }
    }
    Ok(out)
}
fn startup_issue(c: &SystemIniConfiguration) -> Option<(&'static str, bool)> {
    match () {
        _ if c.boot.is_empty() => Some(("BOOT", false)),
        _ if c.width < 0 || c.height < 0 || (c.width == 0) != (c.height == 0) => {
            Some(("WIDTH/HEIGHT", false))
        }
        _ if !c.side_picture.is_empty() => Some(("SIDE_PICTURE", true)),
        _ if c.power_saving != 0 => Some(("POWER_SAVING", true)),
        _ if c.no_save => Some(("NO_SAVE", true)),
        _ if c.surface_cache_size < 0 => Some(("SURFACE_CACHE_SIZE", false)),
        _ if c.font_cache_size <= 0 => Some(("FONT_CACHE_SIZE", false)),
        _ if !(0..=1).contains(&c.debug_mode) => Some(("DEBUG_MODE", false)),
        _ if !(0..=3).contains(&c.debug_level) => Some(("DEBUG_LEVEL", false)),
        _ => None,
    }
}
pub fn inspect_android_launch(
    resources: &Resources,
    boot: &str,
    pack_count: usize,
    configuration: &SystemIniConfiguration,
    probe_emote: bool,
) -> Result<GameInspection> {
    let mut report = inspect_android_game(resources, boot, pack_count, probe_emote)?;
    if report.can_launch {
        if let Some((field, unsupported)) = startup_issue(configuration) {
            report.can_launch = false;
            report.missing_ui_root = None;
            report.status = "blocked_startup_configuration".into();
            report.reason_code = if unsupported {
                "UNSUPPORTED_STARTUP_OPTION"
            } else {
                "INVALID_STARTUP_OPTION"
            }
            .into();
            let reason = if unsupported {
                "is not supported by this host."
            } else {
                "has an invalid value."
            };
            report.detail = format!("system.ini {field} {reason}");
        }
    }
    Ok(report)
}
