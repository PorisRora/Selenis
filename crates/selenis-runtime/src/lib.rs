// SPDX-License-Identifier: GPL-3.0-or-later
//! Selenis single-owner script and scene runtime.
#![forbid(unsafe_code)]

mod api;
mod avoid;
mod commands;
mod expression;
mod input;
mod media;
mod persist;
mod scene;
mod script;
mod services;
mod vars;
mod vm;

pub use api::*;
pub use vm::{EmoteFloat, FontAtlas, FontCacheStats, LuaPostReply, RestoredGlyph, Runtime};

use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;

fn error(reason: impl std::fmt::Display) -> String {
    reason.to_string()
}
type Fields = BTreeMap<String, String>;

// Ephemeral dispatch context. In particular, a restored script queue cannot
// revive a touch that belonged to the previous scene.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
enum HandlerOrigin {
    #[default]
    Script,
    Tap,
    Tween,
}

#[derive(Clone, Default, Debug, PartialEq, Eq, Serialize, Deserialize)]
struct Tag {
    name: String,
    fields: Fields,
    source: String,
    line: i32,
    loaded: bool,
    event: bool,
    #[serde(default)]
    cp932: bool,
    #[serde(skip)]
    origin: HandlerOrigin,
}

impl From<selenis_content::ScriptTag> for Tag {
    fn from(t: selenis_content::ScriptTag) -> Self {
        Self {
            name: t.name,
            fields: t.parameters,
            source: t.source,
            line: t.line,
            loaded: t.loader_lua_complete,
            event: t.event_handler_command,
            origin: HandlerOrigin::Script,
            cp932: t.string_charset == selenis_content::EngineCharset::Cp932,
        }
    }
}

impl Tag {
    fn field(&self, k: &str) -> &str {
        self.fields.get(k).map_or("", String::as_str)
    }
    fn has(&self, k: &str) -> bool {
        self.fields.contains_key(k)
    }
    fn num(&self, k: &str, default: i32) -> i32 {
        self.fields.get(k).map_or(default, |s| expression::atoi(s))
    }
    fn flag(&self, k: &str, default: bool) -> bool {
        self.fields.get(k).map_or(default, |s| s != "0")
    }
    fn float(&self, k: &str, default: f32) -> Result<f32> {
        let Some(raw) = self.fields.get(k) else {
            return Ok(default);
        };
        let n = raw
            .trim()
            .parse::<f32>()
            .map_err(|_| format!("{}: invalid {k}", self.name))?;
        if !n.is_finite() || n.abs() > 1_000_000. {
            return Err(format!("{}: {k} outside bounds", self.name));
        }
        Ok(n)
    }
    fn ms(&self, k: &str) -> u32 {
        self.num(k, 0).max(0) as u32
    }
    fn color(&self, k: &str, default: u32) -> Result<u32> {
        let Some(raw) = self.fields.get(k) else {
            return Ok(default);
        };
        let s = raw
            .strip_prefix("0x")
            .or_else(|| raw.strip_prefix("0X"))
            .unwrap_or(raw);
        u32::from_str_radix(s, 16).map_err(|_| format!("{}: invalid {k} color", self.name))
    }
    fn size(&self) -> usize {
        self.name.len()
            + self.source.len()
            + self
                .fields
                .iter()
                .map(|(k, v)| k.len() + v.len())
                .sum::<usize>()
    }
}
