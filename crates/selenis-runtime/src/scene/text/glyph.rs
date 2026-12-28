// SPDX-License-Identifier: GPL-3.0-or-later
//! The click indicator is a real layer subtree. Suppress both configured
//! roots until a completed text page owns the wait. The following block
//! determines which root and offset to select.
use super::{canonical, BTreeMap, Deserialize, Messages, Serialize, Tag};
use crate::{script::Reason, vm::Core, Result};
use selenis_content::{BowGlyphMap, BowGlyphSnapshot};

#[derive(Default, Clone, Serialize, Deserialize)]
struct Config {
    normal: Option<String>,
    clear: Option<String>,
    homing: bool,
    left: i32,
    top: i32,
    rp_left: i32,
    rp_top: i32,
}
impl Config {
    fn from_tag(t: &Tag, old: Option<&Config>) -> Result<Self> {
        let mut cfg = old.cloned().unwrap_or_default();
        cfg.normal = t.fields.get("layer").map(|id| canonical(id)).transpose()?;
        cfg.homing = t.flag("homing", cfg.homing);
        cfg.left = t.num("left", cfg.left);
        cfg.top = t.num("top", cfg.top);
        if let Some(id) = t.fields.get("rplayer") {
            cfg.clear = Some(canonical(id)?);
            cfg.rp_left = t.num("rpleft", cfg.rp_left);
            cfg.rp_top = t.num("rptop", cfg.rp_top);
        } else {
            cfg.clear = cfg.normal.clone();
            cfg.rp_left = cfg.left;
            cfg.rp_top = cfg.top;
        }
        Ok(cfg)
    }
}

#[derive(Default, Clone, Serialize, Deserialize)]
pub(super) struct Marks {
    configs: BTreeMap<String, Config>,
    active: Option<(String, Option<(f32, f32)>)>,
}
impl Marks {
    pub(super) fn export(&self) -> BowGlyphMap {
        self.configs
            .iter()
            .map(|(name, g)| {
                (
                    name.clone(),
                    BowGlyphSnapshot {
                        enabled: g.normal.is_some(),
                        rp_enabled: g.clear.is_some(),
                        homing: g.homing,
                        layer: g.normal.clone().unwrap_or_default(),
                        rp_layer: g.clear.clone().unwrap_or_default(),
                        left: g.left,
                        top: g.top,
                        rp_left: g.rp_left,
                        rp_top: g.rp_top,
                    },
                )
            })
            .collect()
    }
    pub(super) fn import(&mut self, wire: BowGlyphMap) -> Result<()> {
        let mut map = BTreeMap::new();
        for (name, g) in wire {
            map.insert(
                name,
                Config {
                    normal: if g.enabled {
                        Some(canonical(&g.layer)?)
                    } else {
                        None
                    },
                    clear: if g.rp_enabled {
                        Some(canonical(&g.rp_layer)?)
                    } else {
                        None
                    },
                    homing: g.homing,
                    left: g.left,
                    top: g.top,
                    rp_left: g.rp_left,
                    rp_top: g.rp_top,
                },
            );
        }
        self.configs = map;
        self.active = None;
        Ok(())
    }
}
impl Messages {
    pub(super) fn configure_glyph(&mut self, t: &Tag) -> Result<()> {
        let config = Config::from_tag(t, self.glyphs.configs.get(&self.selected))?;
        self.glyphs.configs.insert(self.selected.clone(), config);
        Ok(())
    }
    pub(in crate::scene) fn glyph(&self, id: &str) -> Option<(bool, Option<(f32, f32)>)> {
        if let Some((target, offset)) = &self.glyphs.active {
            if target == id {
                return Some((!self.hidden && self.backlog.is_none(), *offset));
            }
        }
        self.glyphs
            .configs
            .values()
            .find(|c| c.normal.as_deref() == Some(id) || c.clear.as_deref() == Some(id))
            .map(|_| (false, None))
    }
    fn select_glyph(&self, rp: bool) -> Option<(String, Option<(f32, f32)>)> {
        let cfg = self.glyphs.configs.get(&self.selected)?;
        let id = if rp {
            cfg.clear.as_ref()?
        } else {
            cfg.normal.as_ref()?
        };
        if id.is_empty() {
            return None;
        }
        let position = if cfg.homing {
            let page = self.selected()?;
            let f = page.font();
            let (dx, dy) = if rp {
                (cfg.rp_left, cfg.rp_top)
            } else {
                (cfg.left, cfg.top)
            };
            let (x, y) = if f.run.vertical {
                (
                    f.region.x + f.region.width - page.line - f.run.size,
                    f.region.y + page.cursor,
                )
            } else {
                (f.region.x + page.cursor, f.region.y + page.line + f.top)
            };
            Some((x + dx as f32, y + dy as f32))
        } else {
            None
        };
        Some((id.to_owned(), position))
    }
}
impl Core {
    pub(crate) fn update_glyph(&mut self) {
        let pos = &self.game.script.active;
        let scene = &mut self.game.scene;
        let ready = matches!(pos.status, 1 | 3)
            && matches!(pos.reason, Reason::None | Reason::Auto(_))
            && !scene.text.waiting(false);
        let next = if ready {
            let rp = self
                .programs
                .get(&pos.file)
                .and_then(|p| p.blocks.get(pos.index))
                .is_some_and(|t| t.name == "rp");
            scene.text.select_glyph(rp)
        } else {
            None
        };
        if scene.text.glyphs.active != next {
            scene.text.glyphs.active = next;
            scene.dirty = true;
        }
    }
}
