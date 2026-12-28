// SPDX-License-Identifier: GPL-3.0-or-later
//! The emergency screen is a temporary host view. It never replaces a
//! script's CURRENT/NEXT trees or moves a suspended wait's deadline.
use crate::{vm::Core, Result, Tag};
use serde::{Deserialize, Serialize};

#[derive(Default, Clone, Serialize, Deserialize)]
pub(crate) struct Config {
    pub file: String,
    pub windowbutton: i32,
}

impl Config {
    pub fn set(&mut self, t: &Tag) -> Result<()> {
        let file = t.field("file");
        if file.len() > 1024 || file.contains('\0') {
            return Err("invalid avoid image path".into());
        }
        self.file = file.to_owned();
        self.windowbutton = t.num("windowbutton", 0);
        Ok(())
    }
}

/// Return true on the entry, held and exit frames. Output muting is the
/// only fallible external publication. Keep the old view on any failure.
pub fn intercept(c: &mut Core) -> Result<bool> {
    let enter = c.cover.is_none();
    if enter {
        if c.game.avoid.file.is_empty()
            || !c.input.role(&c.game.bindings, 15)
            || !c.input.focused
            || c.dialog.is_some()
            || c.game.script.fullscreen.is_some()
            || c.game.scene.transition.is_some()
            || c.game.script.debug_target.is_some()
            || !matches!(c.game.script.active.status, 0 | 1 | 3 | 4)
        {
            return Ok(false);
        }
        if c.game.avoid.windowbutton != 0 {
            c.host
                .log(1, "avoid with a native window button is unavailable");
            return Ok(true);
        }
    } else if !c.input.focused || !c.input.role(&c.game.bindings, 16) {
        return Ok(true);
    }
    let overlay = if enter {
        let Some(draws) = crate::scene::cover(c, &c.game.avoid.file)? else {
            c.host.log(1, "avoid image is unavailable");
            return Ok(true);
        };
        Some(draws)
    } else {
        None
    };
    let mut vars = c.game.vars.clone();
    vars.set("s.status.avoid", i32::from(enter).into(), false)?;
    c.host.set_output_muted(enter)?;
    c.game.vars = vars;
    c.cover = overlay;
    c.game.scene.revision = c.game.scene.revision.wrapping_add(1);
    c.input.cancel();
    c.input.mouse = (-1., -1.);
    Ok(true)
}
