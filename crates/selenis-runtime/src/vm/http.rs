// SPDX-License-Identifier: GPL-3.0-or-later
//! An in-process reply for an explicitly supplied Lua invocation. No transport,
//! external input source or server is enabled by this module.
use super::{call, edit, execute, read, Runtime};
use crate::Result;
use std::sync::Arc;

const LIMIT: usize = 8 << 20;

#[derive(Clone, Debug)]
pub struct LuaPostReply {
    pub status_code: u16,
    pub keep_alive: bool,
    pub lua_loaded: bool,
    pub call_succeeded: bool,
    pub body: Arc<[u8]>,
}

pub(super) fn prefix(bytes: &[u8]) -> &[u8] {
    bytes.split(|b| *b == 0).next().unwrap_or_default()
}

pub(super) fn set(lua: &mlua::Lua, bytes: &[u8]) -> Result<()> {
    let bytes = prefix(bytes);
    if bytes.len() > LIMIT {
        return Err("HTTP response exceeds byte limit".into());
    }
    let owned = Arc::from(bytes);
    edit(lua, |c| c.http_response = owned);
    Ok(())
}
impl Runtime {
    /// Snapshot of the bytes assigned by this VM, independent of its text encoding.
    pub fn http_response(&self) -> Arc<[u8]> {
        read(&self.lua, |c| c.http_response.clone())
    }

    /// For trusted, local host code only, with the same VM limits as run_lua.
    /// The exclusive Runtime borrow also excludes nested host dispatch.
    pub fn dispatch_http_lua_post(&mut self, source: &[u8], handler: &str) -> Result<LuaPostReply> {
        let source = prefix(source);
        let handler = handler.split('\0').next().unwrap_or_default();
        if source.len() > LIMIT || handler.len() > 1024 {
            return Err("Lua POST input exceeds byte limit".into());
        }
        self.begin();
        let lua = &self.lua;
        let loaded = execute(lua, "http", source);
        let lua_loaded = loaded.is_ok();
        let result = loaded.and_then(|_| {
            set(lua, b"")?;
            if handler.split('.').any(str::is_empty) {
                return Err("invalid Lua callback path".into());
            }
            call(lua, handler, None)
        });
        edit(lua, |c| {
            c.update_glyph();
            c.refresh_frame();
        });
        if let Err(message) = &result {
            set(lua, message.as_bytes())?;
        }
        Ok(LuaPostReply {
            status_code: 200,
            keep_alive: false,
            lua_loaded,
            call_succeeded: result.is_ok(),
            body: self.http_response(),
        })
    }
}
