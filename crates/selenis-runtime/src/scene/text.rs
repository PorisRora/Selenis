// SPDX-License-Identifier: GPL-3.0-or-later
mod fonts;
mod glyph;
mod layout;
use super::{canonical, timeline::ease, Layer, Projection};
use crate::{vm::Core, Affine, Blend, Draw, Host, Rect, Result, Source, Tag, Text};
use serde::{Deserialize, Serialize};
use std::{
    collections::{BTreeMap, BTreeSet, VecDeque},
    sync::Arc,
};

#[derive(Clone, PartialEq, Serialize, Deserialize)]
struct Font {
    run: Text,
    region: Rect,
    align: String,
    alpha: f32,
    sx: f32,
    sy: f32,
    rotation: f32,
    top: f32,
    middle: f32,
    bottom: f32,
    ruby_size: f32,
    #[serde(default)]
    ruby_outline: f32,
    #[serde(default)]
    ruby_shadow: f32,
    ruby_face: String,
}
impl Default for Font {
    fn default() -> Self {
        Self {
            run: Text::default(),
            region: Rect::default(),
            align: "left".into(),
            alpha: 255.,
            sx: 100.,
            sy: 100.,
            rotation: 0.,
            top: 0.,
            middle: 0.,
            bottom: 0.,
            ruby_size: 0.,
            ruby_outline: 0.,
            ruby_shadow: 0.,
            ruby_face: String::new(),
        }
    }
}
impl Font {
    fn body_offset(&self) -> f32 {
        self.top + self.ruby_size + self.ruby_shadow + 2. * self.ruby_outline + self.middle
    }
    fn update_height(&mut self) {
        let extra = self.run.shadow.map_or(0., |s| s.1) + 2. * self.run.outline;
        self.run.line_height = (self.body_offset() + self.run.size + extra + self.bottom).max(1.);
    }
    fn apply(&mut self, t: &Tag) -> Result<()> {
        let r = &mut self.run;
        if t.has("face") {
            r.font = t.field("face").to_owned();
        }
        if t.has("rubyface") {
            self.ruby_face = t.field("rubyface").to_owned();
        }
        r.size = t.float("size", r.size)?.clamp(1., 1024.);
        r.vertical = t.flag("vertical", r.vertical);
        self.ruby_size = t.float("rubysize", self.ruby_size)?.clamp(0., 1024.);
        r.color = t.color("color", r.color)? & 0xffffff;
        r.outline_color = t.color("outlinecolor", r.outline_color)? & 0xffffff;
        r.outline = t.float("outline", r.outline)?.max(0.);
        let mut shadow = t.float("shadow", r.shadow.map_or(0., |s| s.0))?;
        let shadow_color = t.color("shadowcolor", r.shadow.map_or(0, |s| s.2))? & 0xffffff;
        self.ruby_shadow = t.float("rubyshadow", self.ruby_shadow)?.clamp(0., 64.);
        self.ruby_outline = t.float("rubyoutline", self.ruby_outline)?.clamp(0., 64.);
        if let Some(style) = t.fields.get("style") {
            r.bold = false;
            r.italic = false;
            let (mut single, mut shaded, mut edged) = (false, false, false);
            for item in style.split(',') {
                match item {
                    "bold" => r.bold = true,
                    "italic" => r.italic = true,
                    "single" => single = true,
                    "shadow" => shaded = true,
                    "outline" => edged = true,
                    "outline_shadow" => {
                        shaded = true;
                        edged = true;
                    }
                    _ => {}
                }
            }
            // Rev3294 combines decoration flags before applying them. Both
            // contribute to the advance even when kerning is negative.
            if single || shaded || edged {
                shadow = u8::from(shaded) as f32;
                r.outline = u8::from(edged) as f32;
                self.ruby_shadow = shadow;
                self.ruby_outline = r.outline;
            }
        }
        // The native glyph key includes the shadow color even for an
        // undecorated run. Zero offsets carry the color without drawing it.
        r.shadow = (shadow != 0. || shadow_color != 0).then_some((shadow, shadow, shadow_color));
        r.pitch = t.float("kerning", r.pitch)?;
        self.region.x = t.float("left", self.region.x)?;
        self.region.y = t.float("top", self.region.y)?;
        self.region.width = t.float("width", self.region.width)?;
        self.region.height = t.float("height", self.region.height)?;
        self.sx = t.float("xscale", self.sx)?;
        self.sy = t.float("yscale", self.sy)?;
        self.rotation = t.float("rotate", self.rotation)?;
        self.top = t.float("spacetop", self.top)?;
        self.middle = t.float("spacemiddle", self.middle)?;
        self.bottom = t.float("spacebottom", self.bottom)?;
        self.alpha = t.float("alpha", self.alpha)?.clamp(0., 255.);
        if t.has("align") {
            self.align = t.field("align").into();
        }
        self.update_height();
        Ok(())
    }
}

/// One contiguous link in the published text. Its first glyph survives
/// re-layout and ordinary flips, but not a replacement page.
#[derive(Clone)]
pub(crate) struct PublishedLink {
    glyphs: std::ops::Range<usize>,
    pub(crate) anchor: Arc<Text>,
    pub(crate) event: Tag,
}

#[derive(Clone, Serialize, Deserialize)]
struct Run {
    item: Arc<Text>,
    region: Rect,
    sx: f32,
    sy: f32,
    angle: f32,
    opacity: f32,
    offset: u32,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    link: Option<Tag>,
}
#[derive(Clone, Serialize, Deserialize)]
struct Effect {
    param: String,
    delta: f32,
    duration: u32,
    delay: u32,
    curve: String,
    repeat: i32,
    block: bool,
}
#[derive(Default)]
struct Playback<'a> {
    effects: &'a [Effect],
    elapsed: u64,
    reverse: bool,
    from: usize,
}

impl Effect {
    fn start(&self, index: u32) -> u64 {
        if self.block {
            0
        } else {
            self.delay as u64 * index as u64
        }
    }
    fn end(&self, index: u32) -> u64 {
        if self.repeat < 0 {
            u64::MAX
        } else {
            self.start(index)
                .saturating_add(self.duration as u64 * (self.repeat as u64 + 1))
        }
    }
    fn sample(&self, elapsed: u64, index: u32, reverse: bool) -> f32 {
        let begin = self.start(index);
        let rate = if elapsed < begin {
            0.
        } else if elapsed >= self.end(index) || self.duration == 0 {
            1.
        } else {
            ((elapsed - begin) % self.duration as u64) as f32 / self.duration as f32
        };
        let amount = ease(&self.curve, rate);
        self.delta * if reverse { amount } else { 1. - amount }
    }
}
#[derive(Clone, Default, Serialize, Deserialize)]
struct Page {
    fonts: fonts::Stack,
    runs: Vec<Run>,
    tags: Vec<Tag>,
    layered: bool,
    visible: bool,
    enabled: bool,
    cursor: f32,
    line: f32,
    max_line: f32,
    count: u32,
    start_line: usize,
    indents: Vec<f32>,
    #[serde(default)]
    rules: layout::Rules,
    configs: BTreeMap<String, Vec<Effect>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    motion: Option<(String, u64, usize)>,
    shown: usize,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pending_clear: Option<(Vec<Run>, u64, Vec<Effect>)>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    link: Option<Tag>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    ruby: Option<(String, String)>,
}
impl Page {
    fn new(font: Font) -> Self {
        Self {
            fonts: fonts::Stack::new(font),
            visible: true,
            enabled: true,
            ..Self::default()
        }
    }
    fn font(&self) -> &Font {
        self.fonts.top()
    }
    fn newline(&mut self) {
        self.max_line = self.max_line.max(self.cursor);
        self.line += if self.font().run.line_height > 0. {
            self.font().run.line_height
        } else {
            self.font().run.size
        };
        self.cursor = self.indents.last().copied().unwrap_or(0.);
        self.start_line = self.runs.len();
    }
    fn line_shift(&self, font: &Font, wrap: f32) -> f32 {
        let space = (wrap - self.cursor).max(0.);
        match font.align.as_str() {
            "center" => space * 0.5,
            "right" => space,
            _ => 0.,
        }
    }
    fn align_line(&mut self, font: &Font, wrap: f32, before: usize, previous: f32) {
        let shift = self.line_shift(font, wrap);
        if shift == 0. && previous == 0. {
            return;
        }
        // Existing runs already include the old shift. Newly appended glyphs
        // start at their logical cursor, including indentation and kerning.
        for (index, run) in self.runs[self.start_line..].iter_mut().enumerate() {
            let delta = if self.start_line + index < before {
                shift - previous
            } else {
                shift
            };
            if font.run.vertical {
                run.region.y += delta;
            } else {
                run.region.x += delta;
            }
        }
    }
    fn add(&mut self, source: &str, host: &dyn Host) -> Result<()> {
        if source.is_empty() {
            return Ok(());
        }
        if source.len() > 65536 || self.count.saturating_add(source.chars().count() as u32) > 65536
        {
            return Err("text page exceeds glyph limit".into());
        }
        let font = self.font().clone();
        let wrap = if font.run.vertical {
            font.region.height
        } else {
            font.region.width
        };
        let before = self.runs.len();
        let previous = self.line_shift(&font, wrap);
        let mut text = font.run.clone();
        for layout::Unit {
            ch: c,
            w,
            h,
            step,
            protect,
        } in self.rules.units(source, host, &font)
        {
            if c == '\n' {
                self.align_line(&font, wrap, before, previous);
                self.break_line(true);
                continue;
            }
            text.text.clear();
            text.text.push(c);
            if wrap > 0. && self.cursor > 0. && protect > 0. && self.cursor + protect > wrap {
                self.align_line(&font, wrap, before, previous);
                self.break_line(false);
            }
            let (x, y) = if text.vertical {
                (
                    font.region.x + font.region.width - self.line - w,
                    font.region.y + font.top + self.cursor,
                )
            } else {
                (
                    font.region.x + self.cursor,
                    font.region.y + font.body_offset() + self.line,
                )
            };
            self.runs.push(Run {
                item: Arc::new(text.clone()),
                region: Rect {
                    x,
                    y,
                    width: w,
                    height: h,
                },
                sx: font.sx,
                sy: font.sy,
                angle: font.rotation,
                opacity: font.alpha,
                offset: self.count,
                link: self.link.clone(),
            });
            self.count += 1;
            self.cursor += step;
            self.indent(c);
        }
        self.max_line = self.max_line.max(self.cursor);
        self.align_line(&font, wrap, before, previous);
        Ok(())
    }
    fn ruby_close(&mut self, host: &dyn Host) -> Result<()> {
        let Some((annotation, body)) = self.ruby.take() else {
            return Err("ruby not open".into());
        };
        let index = self.runs.len();
        self.add(&body, host)?;
        let Some(first) = self.runs.get(index) else {
            return Ok(());
        };
        let mut run = first.clone();
        let mut item = run.item.as_ref().clone();
        let f = self.font();
        if !f.ruby_face.is_empty() {
            item.font = f.ruby_face.clone();
        }
        item.size = if f.ruby_size > 0. {
            f.ruby_size
        } else {
            item.size * 0.5
        };
        item.outline = f.ruby_outline;
        item.shadow = (f.ruby_shadow > 0. || item.shadow.is_some_and(|v| v.2 != 0)).then_some((
            f.ruby_shadow,
            f.ruby_shadow,
            item.shadow.map_or(0, |s| s.2),
        ));
        item.text = annotation;
        let width = host
            .measure(&item)
            .map(|x| x.0)
            .unwrap_or(item.size * item.text.chars().count() as f32);
        if let Some(last) = self.runs.last() {
            let span = last.region.x + last.region.width - first.region.x;
            run.region.x += (span - width) * 0.5;
        }
        run.region.y -= if f.ruby_size > 0. {
            f.body_offset() - f.top
        } else {
            item.size
        };
        run.region.width = width;
        run.region.height = item.size;
        run.item = Arc::new(item);
        self.runs.push(run);
        Ok(())
    }
    fn motion(&mut self, kind: &str, now: u64, skip: bool) {
        let start = if kind == "in" { self.shown } else { 0 };
        self.shown = self.runs.len();
        self.visible = true;
        if !skip && self.runs.len() > start && self.configs.get(kind).is_some_and(|v| !v.is_empty())
        {
            self.motion = Some((kind.into(), now, start));
        } else {
            self.motion = None;
            self.visible = kind != "hide";
        }
    }
    fn reset(&mut self, now: u64, skip: bool) {
        let runs = std::mem::take(&mut self.runs);
        self.pending_clear = self
            .configs
            .get("out")
            .filter(|v| self.visible && !skip && !v.is_empty() && !runs.is_empty())
            .map(|spec| (runs, now, spec.clone()));
        // [sceout] hides the old page. A new page can be written while
        // another message root owns the next text-start or click wait.
        self.visible = true;
        self.motion = None;
        self.shown = 0;
        self.line = 0.;
        self.cursor = 0.;
        self.max_line = 0.;
        self.count = 0;
        self.start_line = 0;
        self.reset_indent();
        self.ruby = None;
        self.link = None;
    }
    fn advance(&mut self, now: u64) -> bool {
        let mut changed = false;
        if let Some((kind, start, from)) = &self.motion {
            changed = true;
            let n = self.runs.len().saturating_sub(*from + 1) as u32;
            if self.configs.get(kind).is_none_or(|v| {
                v.iter()
                    .all(|f| f.end(n) <= crate::persist::elapsed(now, *start).unwrap_or(0))
            }) {
                self.visible = kind != "hide";
                self.motion = None;
            }
        }
        if let Some((runs, start, fx)) = &self.pending_clear {
            changed = true;
            let n = runs.len().saturating_sub(1) as u32;
            if fx
                .iter()
                .all(|f| f.end(n) <= crate::persist::elapsed(now, *start).unwrap_or(0))
            {
                self.pending_clear = None;
            }
        }
        changed
    }
}

#[derive(Clone, Default, Serialize, Deserialize)]
pub(crate) struct Messages {
    selected: String,
    pages: BTreeMap<String, Page>,
    // Only explicit reselection of a published layered page needs a second
    // text owner. Normal printing stays live and never clones the page.
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    outgoing: BTreeMap<String, Page>,
    #[serde(skip)]
    active: BTreeSet<String>,
    stack: Vec<String>,
    default: Font,
    pub history: VecDeque<Vec<Tag>>,
    pub hidden: bool,
    pub backlog: Option<usize>,
    #[serde(default)]
    write: bool,
    #[serde(default)]
    annotations: VecDeque<String>,
    #[serde(default)]
    included_font: bool,
    #[serde(default)]
    bound: Option<String>,
    #[serde(default)]
    history_runs: VecDeque<Vec<Run>>,
    #[serde(default)]
    glyphs: glyph::Marks,
}
impl Messages {
    pub(super) fn publish(&mut self) {
        self.outgoing.clear();
    }
    fn selected(&self) -> Option<&Page> {
        self.pages.get(&self.selected)
    }
    fn page(&mut self) -> &mut Page {
        let f = &self.default;
        self.pages
            .entry(self.selected.clone())
            .or_insert_with(|| Page::new(f.clone()))
    }
    pub fn tags(&self, id: &str) -> Option<&Vec<Tag>> {
        self.pages
            .get(if id.is_empty() {
                self.selected.as_str()
            } else {
                id
            })
            .map(|p| &p.tags)
    }
    pub fn metric(&self, name: &str) -> i32 {
        let Some(p) = self.selected() else { return 0 };
        match name {
            "get_message_layer_width" => p.max_line as i32,
            "get_message_layer_height" => (p.line + p.font().run.size) as i32,
            "get_message_layer_line_width" => p.cursor as i32,
            _ => p.indents.len() as i32,
        }
    }
    pub fn validate(&self) -> Result<()> {
        if self.pages.len() > 4096
            || self.outgoing.len() > 4096
            || self.stack.len() > 256
            || self.history.len() > 4096
        {
            return Err("invalid saved messages".into());
        }
        for page in self.pages.values().chain(self.outgoing.values()) {
            if page.fonts.len() == 0
                || page.fonts.len() > selenis_content::MAX_MESSAGE_FONT_DEPTH
                || page.runs.len() > 131072
                || page.start_line > page.runs.len()
                || page.shown > page.runs.len()
                || page
                    .motion
                    .as_ref()
                    .is_some_and(|(_, _, i)| *i > page.runs.len())
            {
                return Err("invalid saved page".into());
            }
        }
        Ok(())
    }
    pub fn waiting(&self, clear: bool) -> bool {
        self.selected().is_some_and(|p| {
            if clear {
                p.pending_clear.is_some()
            } else {
                p.motion.is_some()
            }
        })
    }
    fn update_active(&mut self) {
        if self
            .selected()
            .is_some_and(|p| p.motion.is_some() || p.pending_clear.is_some())
        {
            self.active.insert(self.selected.clone());
        } else {
            self.active.remove(&self.selected);
        }
    }
    pub fn advance(&mut self, now: u64) -> bool {
        let mut changed = false;
        for page in self.outgoing.values_mut() {
            changed |= page.advance(now);
        }
        self.active.retain(|id| {
            let Some(page) = self.pages.get_mut(id) else {
                return false;
            };
            changed |= page.advance(now);
            page.motion.is_some() || page.pending_clear.is_some()
        });
        changed
    }
    fn draw_runs(
        id: &str,
        layer: Projection,
        list: &mut Vec<Arc<Draw>>,
        runs: &[Run],
        animation: Playback<'_>,
        mut links: Option<&mut Vec<PublishedLink>>,
    ) {
        let Playback {
            effects: fx,
            elapsed,
            reverse,
            from,
        } = animation;
        let base = runs.get(from).map_or(0, |r| r.offset);
        let mut link_start = 0;
        for (i, run) in runs.iter().enumerate() {
            // Keep the span's identity stable while its leading glyphs fade.
            if run.link.is_some() && (i == 0 || runs[i - 1].link != run.link) {
                link_start = i;
            }
            let Rect {
                x: mut left,
                y: mut top,
                width,
                height,
            } = run.region;
            let (mut sx, mut sy, mut angle, mut opacity) = (run.sx, run.sy, run.angle, run.opacity);
            if i >= from {
                for effect in fx {
                    let delta = effect.sample(elapsed, run.offset.saturating_sub(base), reverse);
                    match effect.param.as_str() {
                        "alpha" => opacity += delta,
                        "left" => left += delta,
                        "top" => top += delta,
                        "xscale" => sx += delta,
                        "yscale" => sy += delta,
                        "rotate" => angle += delta,
                        _ => {}
                    }
                }
            }
            if opacity <= 0. || sx <= 0. || sy <= 0. {
                continue;
            }
            let (sin, cos) = angle.to_radians().sin_cos();
            let local = Affine {
                a: cos * sx / 100.,
                b: sin * sx / 100.,
                c: -sin * sy / 100.,
                d: cos * sy / 100.,
                tx: left,
                ty: top,
            };
            if let (Some(link), Some(out)) = (run.link.as_ref(), links.as_deref_mut()) {
                let anchor = &runs[link_start].item;
                if let Some(active) = out.last_mut().filter(|span| {
                    span.glyphs.end == list.len() && Arc::ptr_eq(&span.anchor, anchor)
                }) {
                    active.glyphs.end += 1;
                } else {
                    out.push(PublishedLink {
                        glyphs: list.len()..list.len() + 1,
                        anchor: anchor.clone(),
                        event: link.clone(),
                    });
                }
            }
            list.push(Arc::new(Draw {
                id: id.into(),
                source: Source::Text(run.item.clone()),
                transform: layer.transform.compose(local),
                bounds: Rect {
                    width,
                    height,
                    ..Rect::default()
                },
                opacity: layer.alpha * (opacity / 255.).clamp(0., 1.),
                crop: None,
                clip: layer.clip,
                tint: layer.tint,
                blend: Blend::Normal,
                negative: false,
                grayscale: false,
                mask: None,
                mask_step: 0,
                mask_vague: -1,
                shader: None,
                shader_id: None,
                shader_parameters: None,
                shader_textures: None,
            }));
        }
    }
    pub(super) fn draw(
        &self,
        id: &str,
        owner: Option<&str>,
        layer: Projection,
        now: u64,
        list: &mut Vec<Arc<Draw>>,
        links: &mut Vec<PublishedLink>,
    ) {
        if self.hidden || self.backlog.is_some() {
            return;
        }
        let page = match owner {
            Some(name) => self.outgoing.get(name).or_else(|| self.pages.get(name)),
            None => self.pages.get(id),
        };
        let Some(page) = page else { return };
        if let Some((old, start, fx)) = &page.pending_clear {
            Self::draw_runs(
                id,
                layer,
                list,
                old,
                Playback {
                    effects: fx,
                    elapsed: crate::persist::elapsed(now, *start).unwrap_or(0),
                    reverse: true,
                    from: 0,
                },
                None,
            );
        }
        if !page.visible {
            return;
        }
        let links = page.enabled.then_some(links);
        if let Some((kind, start, from)) = &page.motion {
            let fx = page.configs.get(kind).map_or(&[][..], Vec::as_slice);
            Self::draw_runs(
                id,
                layer,
                list,
                &page.runs,
                Playback {
                    effects: fx,
                    elapsed: crate::persist::elapsed(now, *start).unwrap_or(0),
                    reverse: kind == "hide",
                    from: *from,
                },
                links,
            );
        } else {
            Self::draw_runs(id, layer, list, &page.runs, Playback::default(), links);
        }
    }
    pub(super) fn draw_overlay(
        &self,
        layered: &BTreeSet<&str>,
        now: u64,
        list: &mut Vec<Arc<Draw>>,
        links: &mut Vec<PublishedLink>,
    ) {
        if let Some(index) = self.backlog {
            let id = self.bound.as_deref().unwrap_or("");
            if let Some(runs) = self.history_runs.iter().rev().nth(index) {
                Self::draw_runs(
                    id,
                    Projection::default(),
                    list,
                    runs,
                    Playback::default(),
                    None,
                );
            }
            return;
        }
        for (id, page) in &self.pages {
            if !page.layered && (!layered.contains(id.as_str()) || self.outgoing.contains_key(id)) {
                self.draw(id, None, Projection::default(), now, list, links);
            }
        }
    }
}

impl super::Scene {
    pub(crate) fn link(&self, x: f32, y: f32) -> Option<&PublishedLink> {
        if self.text.hidden || self.text.backlog.is_some() {
            return None;
        }
        self.links.iter().rev().find(|span| {
            self.published
                .get(span.glyphs.clone())
                .is_some_and(|glyphs| {
                    glyphs.iter().rev().any(|draw| {
                        draw.opacity > 0.
                            && draw.clip.is_none_or(|r| r.contains(x, y))
                            && draw
                                .transform
                                .unproject(x, y)
                                .is_some_and(|(u, v)| draw.bounds.contains(u, v))
                    })
                })
        })
    }

    pub fn text_start(&mut self, now: u64, skip: bool) {
        // A timer or [stop] with no new glyphs must not cancel a pending
        // [sceout] or reveal a previously hidden dialogue behind a menu.
        let page = self.text.page();
        if page.shown < page.runs.len() {
            page.motion("in", now, skip);
            self.text.update_active();
            self.dirty = true;
        }
    }
    pub fn text_finish(&mut self) {
        let page = self.text.page();
        if let Some((kind, _, _)) = page.motion.take() {
            page.visible = kind != "hide";
        }
        page.pending_clear = None;
        self.text.update_active();
        self.dirty = true;
    }
}

pub(super) fn command(c: &mut Core, t: &Tag) -> Result<()> {
    let skip = c.game.script.skipping();
    let scene = &mut c.game.scene;
    let text = &mut scene.text;
    let mut replaced_root = None;
    match t.name.as_str() {
        "chgmsg" => {
            let id = t.field("id").to_owned();
            let stacked = t.flag("stack", true);
            if (stacked && text.stack.len() >= 256)
                || id.len() > 256
                || (!text.pages.contains_key(&id) && text.pages.len() >= 4096)
            {
                return Err("message selection exceeds bounds".into());
            }
            let was_layered = text.pages.get(&id).is_some_and(|p| p.layered);
            let layered = t.flag("layered", was_layered);
            if t.has("layered") && (was_layered || layered) {
                let key = canonical(&id)?;
                let published = was_layered
                    && scene.current.get(&key).is_some_and(|l| {
                        l.message && l.message_owner.as_deref().unwrap_or(&key) == id
                    });
                if layered {
                    scene.insert(
                        key.clone(),
                        Layer {
                            message: true,
                            message_owner: Some(id.as_str().into()),
                            ..Layer::default()
                        },
                    )?;
                } else {
                    scene.remove(&key)?;
                }
                replaced_root = Some(key);
                let text = &mut scene.text;
                if published && !text.outgoing.contains_key(&id) {
                    if let Some(old) = text.pages.get(&id) {
                        text.outgoing.insert(id.clone(), old.clone());
                    }
                }
            }
            let text = &mut scene.text;
            if stacked {
                text.stack.push(text.selected.clone());
            }
            text.selected = id;
            text.page().layered = layered;
            c.game.vars.set(
                "s.current_message_layer",
                text.selected.clone().into(),
                false,
            )?;
        }
        "/chgmsg" => {
            if let Some(prev) = text.stack.pop() {
                text.selected = prev;
                c.game.vars.set(
                    "s.current_message_layer",
                    text.selected.clone().into(),
                    false,
                )?;
            }
        }
        "fontdefault" => {
            let mut font = text.default.clone();
            font.apply(t)?;
            text.default = font;
        }
        "fontinit" => {
            let f = text.default.clone();
            text.page().fonts = fonts::Stack::new(f);
        }
        "font" => {
            let p = text.page();
            let mut next = p.font().clone();
            next.apply(t)?;
            p.fonts.put(next, t.flag("stack", true))?;
        }
        "/font" => {
            text.page().fonts.pop()?;
        }
        "print" => {
            let p = text.page();
            let s = t.field("data");
            if let Some((_, body)) = &mut p.ruby {
                if s.len() + body.len() > 65536 {
                    return Err("ruby body too long".into());
                }
                body.push_str(s);
            } else {
                p.add(s, &*c.host)?;
            }
        }
        "rt" => {
            let p = text.page();
            if !t.flag("omitblankline", false) || p.start_line < p.runs.len() {
                p.break_line(true);
            }
        }
        "rp" => {
            let record = t.flag("backlog", text.write);
            let page = text.page();
            let tags = std::mem::take(&mut page.tags);
            let runs = if record {
                page.runs.clone()
            } else {
                Vec::new()
            };
            page.reset(c.now, skip);
            if record && !tags.is_empty() {
                if text.history.len() >= 101 {
                    text.history.pop_front();
                    text.annotations.pop_front();
                    text.history_runs.pop_front();
                }
                text.history.push_back(tags);
                text.annotations.push_back(
                    c.game
                        .vars
                        .peek("s.backlog.annotation")
                        .map(|v| v.text())
                        .unwrap_or_default(),
                );
                text.history_runs.push_back(runs);
            }
        }
        "ruby" => {
            let p = text.page();
            if p.ruby.is_some() {
                return Err("nested ruby".into());
            }
            p.ruby = Some((t.field("text").into(), String::new()));
        }
        "/ruby" => text.page().ruby_close(&*c.host)?,
        "link" => text.page().link = Some(t.clone()),
        "/link" => text.page().link = None,
        "linkdisable" => text.page().enabled = false,
        "linkreset" | "linkenable" => text.page().enabled = true,
        "indent" | "indentmodify" | "prohibit" | "wordparts" => text.page().options(t),
        "glyph" => text.configure_glyph(t)?,
        "scetween" => {
            let kind = t.field("type");
            if !matches!(kind, "in" | "out" | "show" | "hide") {
                return Err("unknown scetween type".into());
            }
            let effects = text.page().configs.entry(kind.to_owned()).or_default();
            match t.field("mode") {
                "init" => effects.clear(),
                "add" if effects.len() < 64 => effects.push(Effect {
                    param: t.field("param").into(),
                    delta: t.float("diff", 0.)?,
                    duration: if t.has("time") {
                        t.ms("time")
                    } else {
                        t.ms("msec")
                    },
                    delay: t.ms("delay"),
                    curve: t.field("ease").into(),
                    repeat: t.num("repeat", 0),
                    block: t.flag("block", false),
                }),
                _ => return Err("invalid scetween operation".into()),
            }
        }
        "scein" | "sceout" => {
            text.page()
                .motion(if t.name == "scein" { "show" } else { "hide" }, c.now, skip)
        }
        "writebacklog" => text.write = t.flag("mode", false),
        "voice" | "/voice" => {
            let p = text.page();
            if p.tags.len() < 65536 {
                p.tags.push(t.clone());
            }
        }
        "backlog" | "backloglayer" => {
            if t.name == "backlog" {
                c.game.allow_backlog = t.flag("allow", true);
            }
            if t.has("write") {
                text.write = !t.field("write").is_empty() && t.flag("write", false);
            }
            if t.has("includefont") {
                text.included_font = t.flag("includefont", false);
            }
            if (t.name == "backlog" && t.flag("clear", false))
                || (t.name == "backloglayer" && t.has("clear") && text.backlog.is_none())
            {
                text.history.clear();
                text.annotations.clear();
                text.history_runs.clear();
            }
            if t.has("bind") {
                text.bound = if t.flag("bind", false) && !t.field("bind").is_empty() {
                    Some(canonical(t.field("id"))?)
                } else {
                    None
                };
            }
            let page = t.num("page", -1) as usize;
            let active = text
                .backlog
                .map_or(-1, |n| text.history.len().saturating_sub(1 + n) as i32);
            for (key, n) in [
                ("get_page_size", text.history.len() as i32),
                ("get_display_page_min", active),
                ("get_display_page_max", active),
                ("get_scroll_max", 0),
            ] {
                if t.has(key) {
                    c.game.vars.set(t.field(key), n.into(), false)?;
                }
            }
            if let Some(value) = text.annotations.get(page) {
                if t.has("get_page_annotation") {
                    c.game
                        .vars
                        .set(t.field("get_page_annotation"), value.clone().into(), false)?;
                }
            }
        }
        _ => {
            c.host
                .log(1, &format!("unsupported text command {}", t.name));
            return Ok(());
        }
    }
    if matches!(
        t.name.as_str(),
        "font"
            | "fontinit"
            | "/font"
            | "print"
            | "rt"
            | "link"
            | "/link"
            | "ruby"
            | "/ruby"
            | "indent"
            | "indentmodify"
            | "wordparts"
            | "prohibit"
    ) {
        let page = scene.text.page();
        if page.tags.len() < 65536 {
            page.tags.push(t.clone());
        }
    }
    if matches!(t.name.as_str(), "rp" | "scein" | "sceout") {
        scene.text.update_active();
    }
    if !matches!(
        t.name.as_str(),
        "voice"
            | "/voice"
            | "writebacklog"
            | "link"
            | "/link"
            | "indent"
            | "indentmodify"
            | "wordparts"
            | "prohibit"
    ) {
        scene.dirty = true;
    }
    if let Some(key) = replaced_root {
        crate::persist::erase_stage(&mut c.game, &key);
    }
    Ok(())
}

impl Font {
    fn wire(&self) -> selenis_content::BowFontProperty {
        let mut v = selenis_content::BowFontProperty::native_defaults();
        v.face = self.run.font.clone();
        v.ruby_face = self.ruby_face.clone();
        let w = &mut v.words;
        for (i, n) in [
            (3, self.region.x),
            (4, self.region.y),
            (16, self.alpha / 255.),
            (17, self.sx / 100.),
            (18, self.sy / 100.),
            (19, self.rotation),
            (22, self.top),
            (23, self.middle),
            (24, self.bottom),
            (33, self.run.pitch),
        ] {
            w[i] = n.to_bits();
        }
        if self.region.width > 0. {
            w[5] = self.region.width.to_bits();
        }
        if self.region.height > 0. {
            w[6] = self.region.height.to_bits();
        }
        w[20] = self.run.size as u32;
        w[21] = self.ruby_size as u32;
        w[25] = self.run.color;
        w[26] = self.run.shadow.map_or(0, |s| s.2);
        w[27] = self.run.outline_color;
        w[28] = match self.align.as_str() {
            "center" => 1,
            "right" => 2,
            "equalize" => 3,
            _ => 0,
        };
        w[29] = (u32::from(self.run.bold) << 3) | (u32::from(self.run.italic) << 4);
        w[30] = u32::from(self.run.vertical);
        w[37] = self.run.shadow.map_or(0, |s| s.0 as u32);
        w[38] = self.run.outline as u32;
        w[39] = self.ruby_shadow as u32;
        w[40] = self.ruby_outline as u32;
        v
    }
    fn from_wire(v: &selenis_content::BowFontProperty) -> Result<Self> {
        let mut font = Font::default();
        let w = &v.words;
        let real = |i: usize| -> Result<f32> {
            let f = f32::from_bits(w[i]);
            if !f.is_finite() || f.abs() > 1e6 {
                return Err("invalid BOW font coordinate".into());
            }
            Ok(f)
        };
        font.region = Rect {
            x: real(3)?,
            y: real(4)?,
            width: real(5)?,
            height: real(6)?,
        };
        font.alpha = real(16)? * 255.;
        font.sx = real(17)? * 100.;
        font.sy = real(18)? * 100.;
        font.rotation = real(19)?;
        font.top = real(22)?;
        font.middle = real(23)?;
        font.bottom = real(24)?;
        font.run.pitch = real(33)?;
        font.run.font = v.face.clone();
        font.ruby_face = v.ruby_face.clone();
        font.run.size = w[20].clamp(1, 1024) as f32;
        font.ruby_size = w[21] as f32;
        font.run.color = w[25] & 0xffffff;
        font.run.outline_color = w[27] & 0xffffff;
        font.run.bold = w[29] & 8 != 0;
        font.run.italic = w[29] & 16 != 0;
        font.run.vertical = w[30] != 0;
        if w[37] > 0 || w[26] & 0xffffff != 0 {
            font.run.shadow = Some((w[37] as f32, w[37] as f32, w[26] & 0xffffff));
        }
        font.run.outline = w[38] as f32;
        font.ruby_shadow = w[39] as f32;
        font.ruby_outline = w[40] as f32;
        font.update_height();
        font.align = match w[28] {
            1 => "center",
            2 => "right",
            3 => "equalize",
            _ => "left",
        }
        .into();
        Ok(font)
    }
}
impl Messages {
    pub(crate) fn export_bow(
        &self,
        archive: &mut selenis_content::BowSaveArchive,
    ) -> std::io::Result<()> {
        use selenis_content::*;
        archive.set_section(encode_bow_string_section(11, &self.selected)?);
        archive.set_section(encode_bow_string_vec_section(12, &self.stack)?);
        let mut layered = Vec::new();
        if self.pages.len() > 512
            || self
                .pages
                .values()
                .map(|page| page.fonts.len())
                .sum::<usize>()
                > MAX_MESSAGE_FONT_TOTAL
        {
            return Err(std::io::Error::new(
                std::io::ErrorKind::InvalidData,
                "BOW font table exceeds limit",
            ));
        }
        let mut fonts = BowFontTable::new();
        for (name, page) in &self.pages {
            if page.layered {
                layered.push(name.clone());
            }
            fonts.insert(name.clone(), page.fonts.iter().map(Font::wire).collect());
        }
        archive.set_section(encode_bow_block_groups(
            24,
            self.pages
                .iter()
                .map(|(name, p)| (name.as_str(), p.tags.iter().map(crate::persist::block_view))),
        )?);
        archive.set_section(encode_bow_message_fonts(&fonts)?);
        archive.set_section(encode_bow_font_defaults(&self.default.wire())?);
        archive.set_section(encode_bow_glyph_map_section(18, &self.glyphs.export())?);
        archive.set_section(encode_bow_string_vec_section(64, &layered)?);
        let common_font = [self.default.wire()];
        let history: Vec<_> = self
            .history
            .iter()
            .enumerate()
            .map(|(index, tags)| BowBacklogView {
                rectangle: [0.; 4],
                annotation: self.annotations.get(index).map_or("", String::as_str),
                fonts: &common_font,
                blocks: tags.iter().map(crate::persist::block_view).collect(),
            })
            .collect();
        archive.set_section(encode_bow_u8_section(52, u8::from(self.write))?);
        archive.set_section(encode_bow_u8_section(61, u8::from(self.included_font))?);
        archive.set_section(encode_bow_backlog_views(&history, &Default::default())?);
        Ok(())
    }
    pub(crate) fn import_bow(
        c: &mut Core,
        archive: &selenis_content::BowSaveArchive,
    ) -> crate::Result<()> {
        use crate::error;
        use selenis_content::*;
        if let Some(sec) = archive.find_section(18) {
            c.game
                .scene
                .text
                .glyphs
                .import(decode_bow_glyph_map_section(sec).map_err(error)?)?;
        }
        if let Some(sec) = archive.find_section(63) {
            c.game.scene.text.default =
                Font::from_wire(&decode_bow_font_defaults(sec).map_err(error)?)?;
        }
        if let Some(sec) = archive.find_section(25) {
            for (id, styles) in decode_bow_message_fonts(sec).map_err(error)? {
                let mut fonts = fonts::Stack::default();
                for style in &styles {
                    fonts.put(Font::from_wire(style)?, true)?;
                }
                if fonts.len() != 0 {
                    c.game.scene.text.selected = id;
                    c.game.scene.text.page().fonts = fonts;
                }
            }
        }
        if let Some(sec) = archive.find_section(64) {
            for id in decode_bow_string_vec_section(sec).map_err(error)? {
                c.game.scene.text.selected = id.clone();
                c.game.scene.text.page().layered = true;
                let key = canonical(&id)?;
                if !c.game.scene.next.contains_key(&key) {
                    c.game.scene.insert(
                        key,
                        Layer {
                            message: true,
                            message_owner: Some(id.as_str().into()),
                            ..Layer::default()
                        },
                    )?;
                }
            }
        }
        if let Some(sec) = archive.find_section(24) {
            for (id, blocks) in decode_bow_map_string_block_vec_section(sec).map_err(error)? {
                c.game.scene.text.selected = id;
                for raw in blocks {
                    let tag = Tag::from(raw);
                    if matches!(
                        tag.name.as_str(),
                        "font"
                            | "/font"
                            | "fontinit"
                            | "rt"
                            | "print"
                            | "ruby"
                            | "/ruby"
                            | "link"
                            | "/link"
                            | "indent"
                            | "indentmodify"
                            | "wordparts"
                            | "prohibit"
                    ) {
                        command(c, &tag)?;
                    } else {
                        c.game.scene.text.page().tags.push(tag);
                    }
                }
                let page = c.game.scene.text.page();
                page.shown = page.runs.len();
            }
        }
        if let Some(sec) = archive.find_section(31) {
            for p in decode_bow_backlog(sec).map_err(error)?.pages {
                let tags: Vec<_> = p.blocks.into_iter().map(Tag::from).collect();
                let font = p
                    .fonts
                    .first()
                    .map(Font::from_wire)
                    .transpose()?
                    .unwrap_or_else(|| c.game.scene.text.default.clone());
                let mut page = Page::new(font);
                for t in &tags {
                    match t.name.as_str() {
                        "print" => page.add(t.field("data"), &*c.host)?,
                        "rt" => page.newline(),
                        _ => {}
                    }
                }
                c.game.scene.text.history.push_back(tags);
                c.game.scene.text.annotations.push_back(p.annotation);
                c.game.scene.text.history_runs.push_back(page.runs);
            }
        }
        let text = &mut c.game.scene.text;
        text.write = archive
            .find_section(52)
            .map(decode_bow_u8_section)
            .transpose()
            .map_err(error)?
            .unwrap_or(0)
            != 0;
        text.included_font = archive
            .find_section(61)
            .map(decode_bow_u8_section)
            .transpose()
            .map_err(error)?
            .unwrap_or(0)
            != 0;
        text.selected = archive
            .find_section(11)
            .map(decode_bow_string_section)
            .transpose()
            .map_err(error)?
            .unwrap_or_default();
        text.stack = archive
            .find_section(12)
            .map(decode_bow_string_vec_section)
            .transpose()
            .map_err(error)?
            .unwrap_or_default();
        Ok(())
    }
}

impl Messages {
    pub(super) fn retime(&mut self, old: u64, now: u64) {
        self.active.clear();
        for (id, page) in &mut self.pages {
            if page.motion.is_some() || page.pending_clear.is_some() {
                self.active.insert(id.clone());
            }
        }
        for page in self.pages.values_mut().chain(self.outgoing.values_mut()) {
            if let Some((_, start, _)) = &mut page.motion {
                *start = crate::persist::origin(*start, old, now);
            }
            if let Some((_, start, _)) = &mut page.pending_clear {
                *start = crate::persist::origin(*start, old, now);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn style_is_a_set_and_supersedes_numeric_decoration_for_text_and_ruby() {
        for (style, shadow, outline) in [
            ("outline,shadow", 1., 1.),
            ("shadow,outline", 1., 1.),
            ("single,outline,shadow,single", 1., 1.),
            ("outline_shadow", 1., 1.),
            ("single", 0., 0.),
            ("bold,shadow", 1., 0.),
            ("italic,outline", 0., 1.),
            ("normal", 3., 2.),
        ] {
            let mut f = super::Font::default();
            let mut t = super::Tag::default();
            for (key, value) in [
                ("style", style),
                ("shadow", "3"),
                ("outline", "2"),
                ("rubyoutline", "2"),
                ("rubyshadow", "3"),
                ("kerning", "-3"),
            ] {
                t.fields.insert(key.to_string(), value.into());
            }
            f.apply(&t).unwrap();
            assert_eq!(f.run.shadow.map_or(0., |s| s.0), shadow);
            assert_eq!(f.run.outline, outline);
            assert_eq!((f.ruby_shadow, f.ruby_outline), (shadow, outline));
            let mut inherit = super::Tag::default();
            inherit.fields.insert("size".into(), "14".into());
            f.apply(&inherit).unwrap();
            let restored = super::Font::from_wire(&f.wire()).unwrap();
            assert_eq!(restored.run.pitch, -3.);
            assert_eq!(restored.run.outline, outline);
            assert_eq!(restored.run.shadow.map_or(0., |s| s.0), shadow);
        }
    }

    #[test]
    fn annotation_row_and_decorations_survive_wire_roundtrip() {
        let mut font = super::Font::default();
        let mut tag = super::Tag::default();
        for (key, value) in [
            ("size", "30"),
            ("rubysize", "11"),
            ("spacetop", "3"),
            ("spacemiddle", "-6"),
            ("spacebottom", "-1"),
            ("outline", "2"),
            ("shadow", "1"),
            ("rubyoutline", "1"),
            ("rubyshadow", "2"),
        ] {
            tag.fields.insert(key.into(), value.into());
        }
        font.apply(&tag).unwrap();
        assert_eq!(font.body_offset(), 12.);
        assert_eq!(font.run.line_height, 46.);
        let after = super::Font::from_wire(&font.wire()).unwrap();
        assert_eq!(after.body_offset(), font.body_offset());
        assert_eq!(after.run.line_height, font.run.line_height);
    }

    use super::*;
    #[test]
    fn writing_and_clear_use_distinct_clocks() {
        let mut p = Page::new(Font::default());
        let effect = Effect {
            param: "alpha".into(),
            delta: -255.,
            duration: 20,
            delay: 2,
            curve: "linear".into(),
            repeat: 0,
            block: false,
        };
        p.configs.insert("in".into(), vec![effect.clone()]);
        p.configs.insert("out".into(), vec![effect]);
        p.add("AB", &()).unwrap();
        p.motion("in", 10, false);
        p.advance(31);
        assert!(p.motion.is_some());
        p.advance(32);
        assert!(p.motion.is_none());
        p.reset(32, false);
        assert!(p.pending_clear.is_some());
        assert!(p.runs.is_empty());
        p.advance(54);
        assert!(p.pending_clear.is_none());
    }
}
