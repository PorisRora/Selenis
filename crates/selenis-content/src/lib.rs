// SPDX-License-Identifier: GPL-3.0-or-later
//! Read-only game mounts, script decoding and isolated native-format save storage.
//! All parser results are owned. Neither loading nor inspection executes scripts.
#![forbid(unsafe_code)]

mod bow;
mod encoding;
mod font_cache;
mod game;
mod image;
mod ini;
mod inspect;
mod paths;
mod pluto;
mod resources;
mod script;
mod store;
mod wire;

pub use bow::*;
pub use encoding::*;
pub use font_cache::*;
pub use game::*;
pub use image::*;
pub use ini::*;
pub use inspect::*;
pub use paths::*;
pub use pluto::*;
pub use resources::*;
pub use script::*;
pub use store::*;

pub const MAX_SCRIPT_BYTES: usize = 64 * 1024 * 1024;
pub const MAX_BLOCKS: usize = 262_144;
pub const MAX_LABELS: usize = 65_536;
pub const MAX_REGISTRY_BYTES: usize = 256 * 1024 * 1024;

fn invalid(message: impl Into<String>) -> std::io::Error {
    std::io::Error::new(std::io::ErrorKind::InvalidData, message.into())
}
fn require(ok: bool, message: &'static str) -> std::io::Result<()> {
    if ok {
        Ok(())
    } else {
        Err(invalid(message))
    }
}
fn c_prefix(input: &[u8]) -> &[u8] {
    input.split(|&b| b == 0).next().unwrap_or_default()
}
fn c_str(s: &str) -> &str {
    s.split('\0').next().unwrap_or_default()
}
