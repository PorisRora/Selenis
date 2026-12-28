// SPDX-License-Identifier: GPL-3.0-or-later
//! Native BOW v1003. Unknown sections and their field offsets are retained
//! during an edit. Typed readers own no runtime, callbacks or mutable globals.
use crate::{invalid, lossless_bytes, lossless_text, require, wire::Reader, ScriptTag};
use std::{
    collections::{BTreeMap, BTreeSet},
    io::Result,
};
mod archive;
mod defaults;
mod fields;
mod stages;
mod variables;
pub use archive::*;
pub use defaults::*;
pub use fields::*;
pub use stages::*;
pub use variables::*;

pub const BOW_VERSION: u32 = 1003;
const MAX_RAW: usize = 32 << 20;
const MAX_COUNT: usize = 1 << 20;

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct BowSubframe {
    pub rel_offset: u32,
    pub tags: Vec<(u32, u32)>,
}
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct BowSaveSection {
    pub tag: u32,
    pub payload: Vec<u8>,
    pub subframes: Vec<BowSubframe>,
}
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BowSaveArchive {
    pub magic: String,
    pub version: u32,
    pub sections: Vec<BowSaveSection>,
}
impl Default for BowSaveArchive {
    fn default() -> Self {
        Self {
            magic: "BOWS".into(),
            version: BOW_VERSION,
            sections: Vec::new(),
        }
    }
}
impl BowSaveArchive {
    pub fn find_section(&self, tag: u32) -> Option<&BowSaveSection> {
        self.sections.iter().find(|s| s.tag == tag)
    }
    pub fn find_section_mut(&mut self, tag: u32) -> Option<&mut BowSaveSection> {
        self.sections.iter_mut().find(|s| s.tag == tag)
    }
    pub fn set_section(&mut self, section: BowSaveSection) {
        if let Some(old) = self.find_section_mut(section.tag) {
            *old = section;
        } else {
            self.sections.push(section);
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BowCaretSnapshot {
    pub field1: i32,
    pub already_read: i32,
    pub path: String,
    pub block_index: i32,
    pub deadline: Option<u32>,
    pub macro_blocks: Vec<ScriptTag>,
    pub macro_block_index: i32,
    pub block: ScriptTag,
}
impl Default for BowCaretSnapshot {
    fn default() -> Self {
        Self {
            field1: 0,
            already_read: 0,
            path: String::new(),
            block_index: 0,
            deadline: None,
            macro_blocks: vec![],
            macro_block_index: -1,
            block: ScriptTag::default(),
        }
    }
}
pub type BowPairs = Vec<(String, String)>;
pub type BowVariables = BTreeMap<String, String>;
pub type BowHistory = BTreeMap<String, BTreeSet<i32>>;
pub type BowLocalScope = [BowPairs; 3];
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BowVariablesSnapshot {
    pub cset: String,
    pub variables: BowPairs,
    pub local_scopes: Vec<BowLocalScope>,
}
impl Default for BowVariablesSnapshot {
    fn default() -> Self {
        Self {
            cset: "'".into(),
            variables: Vec::new(),
            local_scopes: Vec::new(),
        }
    }
}
