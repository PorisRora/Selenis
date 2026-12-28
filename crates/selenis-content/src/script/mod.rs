// SPDX-License-Identifier: GPL-3.0-or-later
use crate::{EngineCharset, IniDocument};
use std::collections::BTreeMap;
use std::io::Result;

mod asb;
mod iet;
pub use asb::*;
pub use iet::*;

pub const CONDITIONAL_GOTO_NAME: &str = "\u{b}goto";
pub const CONDITIONAL_INDEX_KEY: &str = "\u{b}index";

/// Lua entry points are executed directly, including on a script reset.
pub fn is_lua_entry(path: &str) -> bool {
    path.rsplit_once('.')
        .is_some_and(|(_, suffix)| suffix.eq_ignore_ascii_case("lua"))
}

/// Script lookup order. The selected filename is also the script cache key.
pub fn script_candidates(name: String) -> [String; 2] {
    let fallback = format!("{name}.iet");
    [name, fallback]
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ScriptTag {
    pub name: String,
    pub parameters: BTreeMap<String, String>,
    pub source: String,
    pub line: i32,
    pub loader_lua_complete: bool,
    pub event_handler_command: bool,
    pub string_charset: EngineCharset,
}
impl Default for ScriptTag {
    fn default() -> Self {
        Self {
            name: String::new(),
            parameters: BTreeMap::new(),
            source: String::new(),
            line: -1,
            loader_lua_complete: false,
            event_handler_command: false,
            string_charset: EngineCharset::Utf8,
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct IetWarning {
    pub line: i32,
    pub byte_offset: usize,
    pub code: String,
    pub message: String,
}
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ScriptDocument {
    pub source: String,
    pub serialized_record_count: usize,
    pub blocks: Vec<ScriptTag>,
    pub record_offsets: Vec<usize>,
    pub labels: BTreeMap<String, usize>,
    pub warnings: Vec<IetWarning>,
}
pub type AsbDocument = ScriptDocument;
pub type IetDocument = ScriptDocument;

pub fn decode_script(bytes: &[u8], source: &str, charset: EngineCharset) -> Result<ScriptDocument> {
    decode_script_with_ini(bytes, source, charset, None)
}

pub fn decode_script_with_ini(
    bytes: &[u8],
    source: &str,
    charset: EngineCharset,
    tag_configuration: Option<&IniDocument>,
) -> Result<ScriptDocument> {
    if bytes.starts_with(b"ASB") && bytes.get(4) == Some(&0) {
        decode_asb_preserving_identifiers(bytes, source)
    } else {
        decode_iet_with_config(bytes, source, charset, tag_configuration)
    }
}
