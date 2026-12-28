// SPDX-License-Identifier: GPL-3.0-or-later
use crate::{
    error,
    expression::{self, Value},
    vm::Core,
    Options, Result, Tag,
};
use chrono::{Datelike, Local, TimeZone, Timelike};
use selenis_content::{engine_from_utf8, engine_to_utf8};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;

pub(crate) type Bank = BTreeMap<String, Value>;
const MAX_ENTRIES: usize = 262144;
const MAX_DATA: usize = 16 << 20;

#[derive(Clone, Default, Serialize, Deserialize)]
pub(crate) struct Variables {
    pub main: Bank,
    pub locals: Vec<Bank>,
}

impl Variables {
    pub fn startup(&mut self, options: &Options) {
        for k in ["bgmvol", "sevol", "videovol", "automodewait"] {
            self.main
                .entry(format!("s.{k}"))
                .or_insert(Value::Int(1000));
        }
        for k in [
            "automode",
            "commandskip",
            "controlskip",
            "alreadyread",
            "avoid",
            "screendirection",
            "screendirectionprevious",
            "statusbar",
        ] {
            self.main.insert(format!("s.status.{k}"), 0.into());
        }
        self.main
            .insert("s.engineversion".into(), env!("CARGO_PKG_VERSION").into());
        self.main.insert(
            "s.lp64".into(),
            i32::from(cfg!(all(target_pointer_width = "64", not(windows)))).into(),
        );
        self.main.insert("s.datapath".into(), "".into());
        self.main.insert("s.savepath".into(), "save".into());
        if options.platform.eq_ignore_ascii_case("android") {
            self.main.insert("s.androidmodel".into(), "".into());
            self.main.insert("s.androidversion".into(), "".into());
        }
    }
    pub fn peek(&self, key: &str) -> Option<&Value> {
        self.locals
            .last()
            .and_then(|b| b.get(key))
            .or_else(|| self.main.get(key))
    }
    pub fn int(&self, key: &str, default: i32) -> i32 {
        self.peek(key).and_then(|v| v.int().ok()).unwrap_or(default)
    }
    pub fn eval(&mut self, source: &str) -> Result<String> {
        expression::eval(source, |key| {
            if let Some(v) = self.peek(key) {
                return Ok(v.clone());
            }
            self.set(key, 0.into(), false)?;
            Ok(Value::Int(0))
        })
        .map(|value| value.text())
    }
    fn target(&mut self, local: bool) -> &mut Bank {
        if local {
            self.locals.last_mut().unwrap_or(&mut self.main)
        } else {
            &mut self.main
        }
    }
    pub fn set(&mut self, key: &str, value: Value, local: bool) -> Result<()> {
        if !expression::name_ok(key) {
            return Err(format!("invalid variable name {key}"));
        }
        if matches!(&value, Value::Text(v) if v.len() > MAX_DATA) {
            return Err("variable too large".into());
        }
        let scoped = local && !self.locals.is_empty();
        let map = self.target(local);
        if map.len() >= MAX_ENTRIES && !map.contains_key(key) {
            return Err("variable bank full".into());
        }
        if scoped || !Self::main_unchanged(map.get(key), &value) {
            map.insert(key.to_owned(), value);
        }
        Ok(())
    }
    // A local write without a caller falls through to the main bank. Only
    // that bank preserves numeric string padding and type on an equal write.
    fn main_unchanged(old: Option<&Value>, value: &Value) -> bool {
        match (old, value) {
            (Some(Value::Int(previous)), Value::Text(s)) => previous.to_string() == *s,
            (Some(previous @ Value::Text(_)), Value::Int(n)) => {
                previous.numeric() && previous.int().ok() == Some(*n)
            }
            (Some(previous), next) => previous == next,
            (None, _) => false,
        }
    }
    pub fn erase(&mut self, key: &str, local: bool) -> Result<()> {
        if !key.is_empty() && !expression::name_ok(key) {
            return Err("invalid variable deletion".into());
        }
        let scoped = local && !self.locals.is_empty();
        let map = self.target(local);
        if key.is_empty() {
            map.retain(|k, _| !scoped && k.starts_with("s."));
        } else if map.remove(key).is_none() {
            let prefix = format!("{key}.");
            map.retain(|k, _| !k.starts_with(&prefix));
        }
        Ok(())
    }
    /// Prepare all generated keys before publication. Existing unrelated
    /// variables and suspended caller scopes are never cloned for a query.
    fn publish(&mut self, prefix: &str, entries: Bank, local: bool) -> Result<()> {
        let mut candidate: Bank = entries
            .into_iter()
            .map(|(k, v)| (format!("{prefix}.{k}"), v))
            .collect();
        if candidate.iter().any(|(k, v)| {
            !expression::name_ok(k) || matches!(v, Value::Text(s) if s.len() > MAX_DATA)
        }) {
            return Err("invalid generated variable".into());
        }
        let scoped = local && !self.locals.is_empty();
        let target = self.target(local);
        if !scoped {
            candidate.retain(|key, value| !Self::main_unchanged(target.get(key), value));
        }
        let count = candidate
            .keys()
            .filter(|key| !target.contains_key(*key))
            .count();
        if count + target.len() > MAX_ENTRIES {
            return Err("variable bank full".into());
        }
        target.extend(candidate);
        Ok(())
    }
}

fn split(source: &str, delimiter: &str, escape: &str) -> Result<Vec<String>> {
    if delimiter.is_empty() {
        return Err("empty explode delimiter".into());
    }
    let mut tail = source;
    let mut out = Vec::new();
    let mut field = String::new();
    while let Some(c) = tail.chars().next() {
        if escape.contains(c) {
            tail = &tail[c.len_utf8()..];
            let c = tail.chars().next().ok_or("dangling explode escape")?;
            if c == '\n' {
                continue;
            }
            field.push(c);
            tail = &tail[c.len_utf8()..];
        } else if tail.starts_with(delimiter) || delimiter.starts_with(tail) {
            // The engine compares only the bytes left at the end of a field.
            // Both prefixes end on UTF-8 boundaries, including a short suffix.
            if out.len() >= 65535 {
                return Err("explode result too long".into());
            }
            out.push(std::mem::take(&mut field));
            tail = &tail[delimiter.len().min(tail.len())..];
        } else {
            field.push(c);
            tail = &tail[c.len_utf8()..];
        }
    }
    out.push(field);
    Ok(out)
}

fn indexed(values: impl IntoIterator<Item = String>) -> Bank {
    let mut r = Bank::new();
    for (i, s) in values.into_iter().enumerate() {
        r.insert(i.to_string(), s.into());
    }
    r.insert("size".into(), (r.len() as i32).into());
    r
}

fn history_line(tag: &Tag) -> String {
    let mut s = tag.name.clone();
    for (key, value) in &tag.fields {
        s.push(',');
        s.push_str(key);
        s.push(',');
        s.push_str(&value.replace(',', "\\,"));
    }
    s
}

pub(crate) fn assign(c: &mut Core, t: &Tag) -> Result<()> {
    let name = t.field("name");
    let local = t.flag("writelocal", false);
    if let Some(value) = t.fields.get("data") {
        return c.game.vars.set(name, value.clone().into(), local);
    }
    let system = t.field("system");
    if system == "delete" {
        return c.game.vars.erase(name, local);
    }
    if !expression::name_ok(name) {
        return Err(format!("invalid var destination {name}"));
    }
    let source = t.field("source");
    let id = t.field("id");
    let charset = c.charset;
    let delimiter = t.fields.get("delimiter").map_or(",", String::as_str);
    let value: Value = match system {
        "screen_width" => (c.options.width as i32).into(),
        "screen_height" => (c.options.height as i32).into(),
        "fullscreen" if c.options.platform.eq_ignore_ascii_case("android") => return Ok(()),
        "fullscreen" => 0.into(),
        "os" => c.options.platform.clone().into(),
        "is_emote" => i32::from(!matches!(c.host.emote_version(), "" | "deferred")).into(),
        "get_font" => {
            return c
                .game
                .vars
                .publish(name, indexed(c.host.font_names()), local)
        }
        "get_backlog_size" => (c.game.scene.text.history.len() as i32).into(),
        "get_message_layer_width"
        | "get_message_layer_height"
        | "get_message_layer_line_width"
        | "get_message_layer_indent_nest" => c.game.scene.text.metric(system).into(),
        "get_backlog_tags" | "get_message_tags" => {
            let text = &c.game.scene.text;
            let tags = if system == "get_backlog_tags" {
                let Ok(page) = usize::try_from(t.num("page", 0)) else {
                    return Ok(());
                };
                text.history.get(page)
            } else {
                text.tags(id)
            };
            let Some(tags) = tags else { return Ok(()) };
            let entries = indexed(tags.iter().map(history_line));
            return c.game.vars.publish(name, entries, local);
        }
        "get_layer_info" => {
            let Some(info) = c.game.scene.info(id) else {
                return Ok(());
            };
            return c.game.vars.publish(name, info, local);
        }
        "get_sound_info" => {
            let channel = if t.has("id") {
                format!("se:{id}")
            } else {
                "bgm".to_owned()
            };
            let p = match (c.restore_bank.as_mut(), c.game.media.tracks.get(&channel)) {
                (Some(bank), Some(track)) => {
                    bank.stage(&track.restore_request(&channel, bank.supports_mix_ramps()))?
                }
                (Some(_), None) => crate::Playback::default(),
                _ => c.host.playback(&channel),
            };
            let mut bank = Bank::from([("playing".into(), i32::from(p.playing).into())]);
            if let Some(track) = c.game.media.tracks.get(&channel) {
                bank.insert("gain".into(), track.gain.into());
                bank.insert("pan".into(), track.pan.into());
            } else if !t.has("id") {
                bank.insert("gain".into(), 0.into());
                bank.insert("pan".into(), 0.into());
            }
            return c.game.vars.publish(name, bank, local);
        }
        "file_exists" | "file_exist" => {
            let path = t.field("file");
            let exists = if t.flag("save", false) {
                c.save_key(path)
                    .is_ok_and(|key| c.saves.as_ref().is_some_and(|s| s.contains(&key)))
            } else {
                c.resolve(path)?.is_some_and(|p| c.assets.contains(&p))
            };
            i32::from(exists).into()
        }
        "var_exist" => {
            let key = t.field("target");
            let exists = if t.flag("local", false) {
                c.game
                    .vars
                    .locals
                    .last()
                    .is_some_and(|m| m.contains_key(key))
            } else {
                c.game.vars.peek(key).is_some()
            };
            i32::from(exists).into()
        }
        "unixtime" => (Local::now().timestamp() as i32).into(),
        "date" => {
            let d = if t.has("unixtime") {
                Local
                    .timestamp_opt(t.num("unixtime", 0) as u32 as i64, 0)
                    .single()
                    .ok_or("bad date")?
            } else {
                Local::now()
            };
            let parts = [
                ("year", d.year()),
                ("month", d.month() as i32),
                ("day", d.day() as i32),
                ("hour", d.hour() as i32),
                ("minute", d.minute() as i32),
                ("second", d.second() as i32),
            ];
            return c.game.vars.publish(
                name,
                parts
                    .into_iter()
                    .map(|(k, v)| (k.into(), v.into()))
                    .collect(),
                local,
            );
        }
        "length" | "substr" => {
            let bytes = engine_from_utf8(charset, source).map_err(error)?;
            let by_char = match t.field("mode") {
                "" | "0" => false,
                "1" => true,
                _ => return Ok(()),
            };
            if system == "length" {
                (if by_char {
                    source.chars().count()
                } else {
                    bytes.len()
                } as i32)
                    .into()
            } else {
                let start = usize::try_from(t.num("position", 0)).map_err(error)?;
                let len = usize::try_from(t.num("length", 0)).map_err(error)?;
                let slice = bytes
                    .get(start..start + len)
                    .ok_or("var slice exceeds source")?;
                if by_char {
                    source
                        .chars()
                        .skip(start)
                        .take(len)
                        .collect::<String>()
                        .into()
                } else {
                    engine_to_utf8(charset, slice).map_err(error)?.into()
                }
            }
        }
        "find" => {
            let pos = if let Some(i) = source.find(t.field("string")) {
                engine_from_utf8(charset, &source[..i])
                    .map_err(error)?
                    .len() as i32
            } else {
                -1
            };
            pos.into()
        }
        "explode" => {
            let escape = t.fields.get("escape").map_or("\\", String::as_str);
            let fields = split(source, delimiter, escape)?;
            return c.game.vars.publish(name, indexed(fields), local);
        }
        "implode" => {
            if !t.has("source") {
                return Ok(());
            }
            let vars = &c.game.vars;
            let read = |k: &str| {
                if local && !vars.locals.is_empty() {
                    vars.locals.last().and_then(|b| b.get(k))
                } else {
                    vars.peek(k)
                }
            };
            let count = read(&format!("{source}.size"))
                .map(Value::int)
                .transpose()?
                .unwrap_or(0);
            if count > 4096 {
                return Err("implode count exceeds 4096".into());
            }
            let mut result = String::new();
            for i in 0..count {
                if i != 0 {
                    result.push_str(delimiter);
                }
                if let Some(s) = read(&format!("{source}.{i}")) {
                    result.push_str(&s.text());
                }
                if result.len() > 16384 {
                    return Err("implode result exceeds 16 KiB".into());
                }
            }
            result.into()
        }
        "get_exe_parameter" => return c.game.vars.publish(name, indexed(Vec::new()), local),
        _ => {
            c.host.log(1, &format!("unsupported var system {system}"));
            return Ok(());
        }
    };
    c.game.vars.set(name, value, local)
}

pub(crate) fn configure(c: &mut Core) -> Result<()> {
    use selenis_content::{
        read_system_ini_section, EngineCharset, IniDocument, SystemIniConfiguration,
    };
    let mut config = SystemIniConfiguration::default();
    if let Some(bytes) = c.assets.read("system.ini").map_err(error)? {
        let doc = IniDocument::parse(&bytes, EngineCharset::Utf8)
            .or_else(|_| IniDocument::parse(&bytes, c.options.charset))
            .map_err(error)?;
        config = read_system_ini_section(&doc, &c.options.section).map_err(error)?;
    } else if c.options.charset == EngineCharset::Utf8 {
        config.charset = "UTF-8".into();
    }
    let vars = &mut c.game.vars;
    for (k, n) in [
        ("Width", c.options.width as i32),
        ("Height", c.options.height as i32),
        ("SideCut", i32::from(config.side_cut)),
        ("SurfaceCacheSize", config.surface_cache_size),
        ("FontCacheSize", config.font_cache_size),
        ("PowerSaving", config.power_saving),
        ("NoSave", i32::from(config.no_save)),
        ("DebugMode", config.debug_mode),
        ("DebugLevel", config.debug_level),
    ] {
        vars.set(&format!("ini.{k}"), n.into(), false)?;
    }
    for (k, v) in [
        ("SidePicture", config.side_picture),
        ("Boot", config.boot),
        ("Charset", config.charset),
    ] {
        vars.set(&format!("ini.{k}"), v.into(), false)?;
    }
    if let Some(save) = &c.save_path {
        vars.set("s.savepath", save.script_path().into(), false)?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn equal_writes_follow_the_actual_bank() {
        let mut v = Variables::default();
        v.set("n", "0x0C".into(), false).unwrap();
        v.set("n", 12.into(), true).unwrap();
        assert_eq!(v.main["n"], Value::Text("0x0C".into()));
        v.set("x.size", "0001".into(), false).unwrap();
        v.publish("x", indexed(vec!["item".into()]), true).unwrap();
        assert_eq!(v.main["x.size"], Value::Text("0001".into()));
        v.locals.push(v.main.clone());
        v.set("n", 12.into(), true).unwrap();
        v.publish("x", indexed(vec!["item".into()]), true).unwrap();
        assert_eq!(v.locals[0]["n"], Value::Int(12));
        assert_eq!(v.locals[0]["x.size"], Value::Int(1));
        v.set("n", "+12".into(), false).unwrap();
        v.set("n", 12.into(), false).unwrap();
        assert_eq!(v.main["n"], Value::Int(12));
    }
    #[test]
    fn scopes_and_arrays() {
        let mut v = Variables::default();
        v.set("k", 2.into(), false).unwrap();
        v.locals.push(Bank::from([("k".to_owned(), 9.into())]));
        v.locals.push(Bank::new());
        assert_eq!(v.eval("k+1").unwrap(), "3");
        v.locals.pop();
        assert_eq!(v.eval("k+1").unwrap(), "10");
        v.publish("a", indexed(split(r"x\,y,,z", ",", "\\").unwrap()), false)
            .unwrap();
        assert_eq!(v.eval("a.0").unwrap(), "x,y");
        assert_eq!(v.eval("a.size").unwrap(), "3");
        v.erase("a", false).unwrap();
        assert!(v.peek("a.0").is_none());
        assert_eq!(v.eval("missing").unwrap(), "0");
        assert!(v.peek("missing").is_some());
    }
}
