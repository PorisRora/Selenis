// SPDX-License-Identifier: GPL-3.0-or-later
//! Borrow a game's own layout only for a demonstrated gap in the Android
//! resource index. Neither the script's OS nor the save namespace changes.
use super::{entry_path, includes_init, small_script, startup_issue, GameInspection, Tokens};
use crate::{IniDocument, Resources, SystemIniConfiguration};
use std::{collections::BTreeMap, sync::Arc};

const ANDROID: &str = "system/table/list_android.tbl";
const WINDOWS: &str = "system/table/list_windows.tbl";
const MAX_TABLE: usize = 512 << 10;
const MAX_LANGUAGES: usize = 16;

#[derive(Clone, Copy, Debug)]
pub(crate) enum AndroidUi {
    Tables(i32, i32),
    Images,
}

impl AndroidUi {
    pub(super) fn describe(self, out: &mut GameInspection) {
        let (status, detail) = match self {
            Self::Tables(..) => (
                "ready_pc_tables",
                "Android table names resolve to this game's Windows tables.",
            ),
            Self::Images => (
                "ready_pc_ui",
                "Android tables use the UI directory declared by this game's Windows table.",
            ),
        };
        out.status = status.into();
        out.detail = detail.into();
    }
}

pub(crate) fn resolve_android_ui(
    resources: &mut Arc<Resources>,
    boot: &str,
    ini: &IniDocument,
    display: &mut SystemIniConfiguration,
) {
    if startup_issue(display).is_some() || !resources.contains(WINDOWS) {
        return;
    }
    let ui = if let Some(ui) = resources.android_ui {
        ui
    } else if let Some((patch, ui)) = plan(resources, boot, ini, display) {
        Resources::install_android_ui(resources, patch, ui);
        ui
    } else {
        return;
    };
    if let AndroidUi::Tables(w, h) = ui {
        display.width = w;
        display.height = h;
    }
}

// Guidance, not a new launch requirement. An unrecognised layout, a failed
// optional read or a partial table family leaves the original mount untouched.
fn plan(
    r: &Resources,
    boot: &str,
    ini: &IniDocument,
    display: &SystemIniConfiguration,
) -> Option<(Resources, AndroidUi)> {
    let entry = small_script(r, &entry_path(r, boot)?).ok()??;
    if !includes_init(&entry) {
        return None;
    }
    let bytes = small_script(r, "system/init.lua").ok()??;
    let script = Tokens::scan(&bytes);
    if !script.platform_table() || script.script_mode(r).ok()?? != "dynamic" {
        return None;
    }
    let current = (display.width, display.height);
    if r.contains(ANDROID) {
        let android = read_fixed(r, ANDROID)?;
        let active = Layout::parse(&android, &script)?;
        if active.dimensions != current || r.has_descendants(active.dir) {
            return None;
        }
        let windows = read_fixed(r, WINDOWS)?;
        let desktop = Layout::parse(&windows, &script)?;
        // Keep the Android main table's cache, movie, locale and layout
        // choices. The only allowed edit is its single literal UI directory.
        if desktop.dimensions != current || active.dir == desktop.dir {
            return None;
        }
        active.check_pages(r, desktop.dir, "android", None)?;
        let from = (active.dir.as_ptr() as usize).checked_sub(android.as_ptr() as usize)?;
        let end = from.checked_add(active.dir.len())?;
        if android.get(from..end)? != active.dir.as_bytes() {
            return None;
        }
        let movies = active
            .movies
            .as_ref()
            .zip(desktop.movies.as_ref())
            .and_then(|(mobile, desktop)| mobile.matches(desktop, r))
            .unwrap_or_default();
        let mut adjusted = android;
        adjusted.splice(from..end, desktop.dir.bytes());
        if adjusted.len() > MAX_TABLE {
            return None;
        }
        let mut patch = Resources::from_memory([(ANDROID, adjusted)]).ok()?;
        patch.pc_movies = movies;
        Some((patch, AndroidUi::Images))
    } else {
        if language_tables(r, "system/table/list_android_")
            .next()
            .is_some()
        {
            return None;
        }
        let windows = read_fixed(r, WINDOWS)?;
        let layout = Layout::parse(&windows, &script)?;
        let (width, height) = layout.dimensions;
        let declared = (
            ini.get_integer("WINDOWS", "WIDTH", 0).ok()?,
            ini.get_integer("WINDOWS", "HEIGHT", 0).ok()?,
        );
        if declared != layout.dimensions
            || !(1..=1920).contains(&width)
            || !(1..=1080).contains(&height)
        {
            return None;
        }
        let mut patch = Resources::default();
        patch.fixed_alias(r, WINDOWS, ANDROID.to_owned())?;
        layout.check_pages(r, layout.dir, "windows", Some(&mut patch))?;
        Some((patch, AndroidUi::Tables(width, height)))
    }
}

fn read_fixed(r: &Resources, key: &str) -> Option<Vec<u8>> {
    r.fixed_stream(key)?.read_all(MAX_TABLE).ok()
}

fn directory(value: &str) -> Option<&str> {
    let s = literal(value)?;
    if s.len() > 96
        || !s
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b"/_-.".contains(&b))
    {
        return None;
    }
    crate::paths::key_ref(s.strip_suffix('/')?).ok()?;
    Some(s)
}

fn literal(value: &str) -> Option<&str> {
    let q = value.chars().next().filter(|c| matches!(c, '\'' | '"'))?;
    let s = value.strip_prefix(q)?.strip_suffix(q)?;
    (!s.contains('\\')).then_some(s)
}

// Some tables ship both menu layouts but store only the desktop movies.
// A declared logical key and its file stem must agree across both layouts.
// Collect only literals here. Loose files are opened by the media consumer.
#[derive(Default)]
struct Movies<'a> {
    dir: Option<&'a str>,
    ext: Option<&'a str>,
    stems: BTreeMap<&'a str, &'a str>,
}
impl<'a> Movies<'a> {
    fn record(&mut self, key: &[&'a str], v: Option<&'a str>) -> Option<()> {
        match key {
            ["system", "movie_path"] if self.dir.is_none() => {
                self.dir = Some(directory(v?).filter(|s| s.starts_with("movie/"))?);
            }
            ["system", "movie_ext"] if self.ext.is_none() => {
                let ext = literal(v?)?;
                self.ext = Some(match ext {
                    ".dat" | ".wmv" | ".mp4" | ".m4v" | ".ogv" => ext,
                    _ => return None,
                });
            }
            ["system", "movie_path" | "movie_ext"] => return None,
            ["movie", role, "file"] => {
                let file = literal(v?)?;
                if self.stems.len() >= 128
                    || !simple_key(role)
                    || file.is_empty()
                    || file.len() > 128
                    || !file.bytes().all(|c| super::identifier(c) || c == b'-')
                    || self.stems.insert(*role, file).is_some()
                {
                    return None;
                }
            }
            _ => {}
        }
        Some(())
    }

    fn matches(&self, pc: &Self, r: &Resources) -> Option<BTreeMap<String, String>> {
        let src = self.dir?;
        let dst = pc.dir?;
        if src == dst || r.has_descendants(src) {
            return None;
        }
        let mut by_request = BTreeMap::new();
        for (role, stem) in &self.stems {
            if pc.stems.get(role) != Some(stem) || stem.ends_with("_m") {
                continue;
            }
            let target = format!("{dst}{stem}{}", pc.ext?);
            if !r.contains(&target) || r.contains(&format!("{dst}{stem}_m.ogv")) {
                continue;
            }
            // A brand layer can request .ogv even when the full-screen
            // player uses the configured extension. Never alias a mask.
            for ext in [self.ext?, ".ogv"] {
                by_request.insert(format!("{src}{stem}{ext}"), target.clone());
            }
        }
        Some(by_request)
    }
}

struct Layout<'a> {
    movies: Option<Movies<'a>>,
    dir: &'a str,
    dimensions: (i32, i32),
    default_ui: &'a str,
    languages: BTreeMap<&'a str, &'a str>,
}

fn simple_key(name: &str) -> bool {
    !name.is_empty() && name.len() <= 32 && name.bytes().all(|b| super::identifier(b) || b == b'-')
}

fn language_tables<'a>(
    r: &'a Resources,
    prefix: &'a str,
) -> impl Iterator<Item = (&'a str, &'a str)> {
    r.names().filter_map(move |key| {
        let language = key.strip_prefix(prefix)?.strip_suffix(".tbl")?;
        Some((key, language))
    })
}

impl<'a> Layout<'a> {
    fn parse(bytes: &'a [u8], script: &Tokens<'_>) -> Option<Self> {
        let parsed = tokens(bytes)?;
        let dir = parsed.ui_root(script)?;
        let mut width = None;
        let mut height = None;
        let mut default_ui = None;
        let mut languages = BTreeMap::new();
        let mut movies = Some(Movies::default());
        let tail = visit_body(&parsed.0, "init", |key, v| {
            if movies
                .as_mut()
                .is_some_and(|movie| movie.record(key, v).is_none())
            {
                movies = None;
            }
            match key {
                ["system", "game_width"] | ["game_width"] if width.is_none() => {
                    width = Some(v?.parse().ok()?)
                }
                ["system", "game_height"] | ["game_height"] if height.is_none() => {
                    height = Some(v?.parse().ok()?)
                }
                ["game_uilang"] if default_ui.is_none() => default_ui = Some(literal(v?)?),
                ["lang", lang] if simple_key(lang) => {
                    if languages.len() >= MAX_LANGUAGES
                        || languages.insert(*lang, directory(v?)?).is_some()
                    {
                        return None;
                    }
                }
                ["system", "game_width" | "game_height"]
                | ["game_width" | "game_height" | "game_uilang"] => return None,
                _ => {}
            }
            Some(())
        })?;
        if !tail.is_empty() && !visit_body(tail, "csv", |_, _| Some(()))?.is_empty() {
            return None;
        }
        Some(Self {
            dir,
            dimensions: (width?, height?),
            default_ui: default_ui?,
            languages,
            movies,
        })
    }

    fn check_pages(
        &self,
        r: &Resources,
        dir: &str,
        platform: &str,
        mut aliases: Option<&mut Resources>,
    ) -> Option<()> {
        let prefix = format!("system/table/list_{platform}_");
        let mut found_default = false;
        for (key, lang) in language_tables(r, &prefix) {
            let subdir = self.languages.get(lang)?;
            let bytes = read_fixed(r, key)?;
            check_language(r, &format!("{dir}{subdir}"), &bytes)?;
            found_default |= lang == self.default_ui;
            if let Some(patch) = aliases.as_deref_mut() {
                patch.fixed_alias(r, key, format!("system/table/list_android_{lang}.tbl"))?;
            }
        }
        found_default.then_some(())
    }
}

// Check the first real pages, not the global preload list. Templates often
// keep optional entries for disabled menus and resources from other editions.
fn check_language(r: &Resources, root: &str, bytes: &[u8]) -> Option<()> {
    const PAGES: [&str; 5] = ["ui_title", "ui_adv", "ui_save", "ui_load", "ui_config"];
    let mut seen = [false; PAGES.len()];
    let parsed = tokens(bytes)?;
    let rest = visit_body(&parsed.0, "lang", |path, token| {
        let [group, _, "file"] = path else {
            return Some(());
        };
        let Some(n) = PAGES.iter().position(|prefix| {
            group
                .strip_prefix(prefix)
                .is_some_and(|suffix| suffix.is_empty() || suffix.parse::<u16>() == Ok(1))
        }) else {
            return Some(());
        };
        let name = literal(token?)?;
        if name.len() > 256 || crate::paths::key_ref(name).is_err() {
            return None;
        }
        let filename = format!("{root}{name}");
        let mut candidate = filename;
        let len = candidate.len();
        if !crate::SURFACE_SUFFIXES.iter().any(|ext| {
            candidate.truncate(len);
            candidate.push_str(ext);
            r.fixed_stream(&candidate).is_some_and(|s| !s.is_empty())
        }) {
            return None;
        }
        seen[n] = true;
        Some(())
    })?;
    (rest.is_empty() && seen.iter().all(|v| *v)).then_some(())
}

// The compatibility proof accepts only vendor data tables. No Lua state,
// calls, expressions or computed keys. Visit scalars in place, one file at
// a time, without constructing the thousands of button/property objects.
fn tokens(bytes: &[u8]) -> Option<Tokens<'_>> {
    let text = std::str::from_utf8(bytes).ok()?;
    if text.contains('\0') {
        return None;
    }
    Some(Tokens::scan(text.trim_start_matches('\u{feff}').as_bytes()))
}
fn visit_body<'t, 's>(
    input: &'t [&'s str],
    name: &str,
    mut f: impl FnMut(&[&'s str], Option<&'s str>) -> Option<()>,
) -> Option<&'t [&'s str]> {
    let [head, "=", mut_tail @ ..] = input else {
        return None;
    };
    if *head != name {
        return None;
    }
    let mut body = mut_tail;
    fields(&mut body, &mut Vec::new(), &mut f)?;
    Some(body.strip_prefix(&[";"]).unwrap_or(body))
}
fn fields<'s>(
    input: &mut &[&'s str],
    path: &mut Vec<&'s str>,
    f: &mut impl FnMut(&[&'s str], Option<&'s str>) -> Option<()>,
) -> Option<()> {
    if path.len() >= 32 {
        return None;
    }
    *input = input.strip_prefix(&["{"])?;
    while input.first() != Some(&"}") {
        let key = match *input {
            ["[", k, "]", "=", tail @ ..] => {
                *input = tail;
                if unsigned(k) {
                    ""
                } else {
                    literal(k)?
                }
            }
            [name, "=", tail @ ..] if name.bytes().all(super::identifier) => {
                *input = tail;
                *name
            }
            _ => "",
        };
        path.push(key);
        if input.first() == Some(&"{") {
            fields(input, path, f)?;
        } else {
            let scalar = match *input {
                ["-", a, ".", b, tail @ ..] | [a, ".", b, tail @ ..]
                    if unsigned(a) && unsigned(b) =>
                {
                    *input = tail;
                    None
                }
                ["-", a, tail @ ..] if unsigned(a) => {
                    *input = tail;
                    None
                }
                [v, tail @ ..]
                    if unsigned(v)
                        || matches!(*v, "true" | "false" | "nil")
                        || (v.len() >= 2
                            && ((v.starts_with('"') && v.ends_with('"'))
                                || (v.starts_with('\'') && v.ends_with('\''))
                                || (v.starts_with("[[") && v.ends_with("]]")))) =>
                {
                    *input = tail;
                    Some(*v)
                }
                _ => return None,
            };
            f(path, scalar)?;
        }
        path.pop();
        match *input {
            ["," | ";", tail @ ..] => *input = tail,
            ["}", ..] => break,
            _ => return None,
        }
    }
    *input = input.strip_prefix(&["}"])?;
    Some(())
}
fn unsigned(s: &str) -> bool {
    !s.is_empty() && s.bytes().all(|c| c.is_ascii_digit())
}
