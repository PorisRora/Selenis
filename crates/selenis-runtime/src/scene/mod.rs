// SPDX-License-Identifier: GPL-3.0-or-later
//! CURRENT and NEXT initially share one tree. A staged write forks only the
//! tree index and its affected nodes. A flip is a pointer publication. No
//! resource bytes are retained in commands, except edited bitmap snapshots.
mod image;
mod restore;
pub(crate) use restore::SavedScene;
mod shader;
mod slider;
mod text;
mod thumbnail;
mod timeline;
mod video;
use crate::{vars::Bank, vm::Core, Affine, Blend, Draw, Rect, Result, Source, Tag, Transition};
pub(crate) use image::{available_image, find_image, image_size, surface};
use serde::{Deserialize, Serialize};
use std::{
    cmp::Ordering,
    collections::{BTreeMap, BTreeSet},
    sync::Arc,
};
pub(crate) use text::Messages;
pub(crate) use thumbnail::{Restore as ThumbnailRestore, Thumbnails};
use timeline::{Film, Tween};

type Tree = BTreeMap<String, Arc<Layer>>;
type Draws = Arc<[Arc<Draw>]>;

fn disabled(flag: &bool) -> bool {
    !*flag
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub(crate) struct Layer {
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pending_image: Option<Arc<Tag>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub source: Option<Source>,
    pub width: f32,
    pub height: f32,
    pub left: f32,
    pub top: f32,
    pub ax: f32,
    pub ay: f32,
    pub sx: f32,
    pub sy: f32,
    pub rotation: f32,
    pub rx: bool,
    pub ry: bool,
    pub visible: bool,
    pub alpha: f32,
    pub source_alpha: f32,
    pub tint: u32,
    pub blend: Blend,
    pub negative: bool,
    pub gray: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub crop: Option<Rect>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub mask: Option<Arc<str>>,
    pub mask_step: i32,
    pub mask_vague: i32,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub shader: Option<Arc<str>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub shader_parameters: Option<crate::ShaderParameters>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub shader_textures: Option<crate::ShaderTextures>,
    pub threshold: i32,
    pub draggable: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub drag_area: Option<Rect>,
    events: Arc<BTreeMap<String, Tag>>,
    pub disabled: BTreeSet<String>,
    tweens: BTreeMap<String, Tween>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    film: Option<Film>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    slider: Option<slider::Slider>,
    pub message: bool,
    // The script page is keyed by its literal name. The layer tree uses
    // numeric path aliases and can be renamed without renaming that page.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    message_owner: Option<Arc<str>>,
    #[serde(default, skip_serializing_if = "disabled")]
    intermediate: bool,
    // A log seek round-trips through the in-memory supplement before
    // resolving dimensions. A zero anchor on either axis may be explicit.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub(crate) pending_extent: Option<(bool, bool)>,
}

impl Default for Layer {
    fn default() -> Self {
        Self {
            pending_image: None,
            source: None,
            width: 0.,
            height: 0.,
            left: 0.,
            top: 0.,
            ax: 0.,
            ay: 0.,
            sx: 100.,
            sy: 100.,
            rotation: 0.,
            rx: false,
            ry: false,
            visible: true,
            alpha: 255.,
            source_alpha: 1.,
            tint: 0xffffff,
            blend: Blend::Normal,
            negative: false,
            gray: false,
            crop: None,
            mask: None,
            mask_step: 0,
            mask_vague: -1,
            shader: None,
            shader_parameters: None,
            shader_textures: None,
            threshold: 0,
            draggable: false,
            drag_area: None,
            events: Arc::default(),
            disabled: BTreeSet::new(),
            tweens: BTreeMap::new(),
            film: None,
            slider: None,
            message: false,
            message_owner: None,
            intermediate: false,
            pending_extent: None,
        }
    }
}

pub(crate) fn rectangle(raw: &str) -> Result<Rect> {
    let mut values = raw.split(',').map(str::trim);
    let mut component = || -> Result<f32> {
        let v: f32 = values
            .next()
            .ok_or("missing rectangle component")?
            .parse()
            .map_err(crate::error)?;
        if !v.is_finite() || v.abs() > 1e6 {
            return Err("rectangle outside bounds".into());
        }
        Ok(v)
    };
    let rect = Rect {
        x: component()?,
        y: component()?,
        width: component()?,
        height: component()?,
    };
    if values.next().is_some() {
        return Err("extra rectangle components".into());
    }
    Ok(rect)
}

pub(crate) fn canonical(path: &str) -> Result<String> {
    canonical_view(path).map(std::borrow::Cow::into_owned)
}

/// Most menu ids are already canonical. Only spelling changes such as
/// "01.-0" need a second string; raw tag fields are never modified.
pub(crate) fn canonical_view(path: &str) -> Result<std::borrow::Cow<'_, str>> {
    use std::{borrow::Cow, fmt::Write};
    if path.len() > 767 || path.split('.').count() > 64 {
        return Err("layer path exceeds budget".into());
    }
    let mut normalized = None::<String>;
    let mut start = 0;
    for segment in path.split('.') {
        let mut replacement = None;
        if !segment.is_empty() {
            let mut symbolic = false;
            let ordinary = segment.bytes().all(|b| {
                symbolic |= b.is_ascii_alphabetic() || b == b'_';
                b.is_ascii_alphanumeric() || b == b'_'
            });
            if !ordinary || !symbolic {
                if segment.starts_with('+') {
                    return Err("invalid layer segment".into());
                }
                let n = segment
                    .parse::<i32>()
                    .map_err(|_| format!("invalid layer segment {segment}"))?;
                if segment.len() > 1 && segment.starts_with('0') || segment.starts_with("-0") {
                    replacement = Some(n);
                }
            }
        }
        if let Some(n) = replacement {
            let text = normalized.get_or_insert_with(|| {
                let mut out = String::with_capacity(path.len());
                out.push_str(&path[..start]);
                out
            });
            let _ = write!(text, "{n}");
        } else if let Some(text) = &mut normalized {
            text.push_str(segment);
        }
        start += segment.len();
        if start < path.len() {
            if let Some(text) = &mut normalized {
                text.push('.');
            }
            start += 1;
        }
    }
    Ok(normalized.map_or(Cow::Borrowed(path), Cow::Owned))
}

fn key(segment: &str) -> (u8, i32, &str) {
    if segment.is_empty() {
        return (0, 0, "");
    }
    if let Ok(n) = segment.parse::<i32>() {
        return (1, n, "");
    }
    let d = segment.bytes().take_while(u8::is_ascii_digit).count();
    if let Ok(n) = segment[..d].parse::<i32>() {
        return (1, n, segment);
    }
    (2, 0, segment)
}
fn z_order(a: &str, b: &str) -> Ordering {
    a.split('.').map(key).cmp(b.split('.').map(key))
}
fn descendant(id: &str, root: &str) -> bool {
    id == root
        || id
            .strip_prefix(root)
            .is_some_and(|tail| tail.starts_with('.'))
}
/// A subtree is its root plus the lexicographic interval [root., root/).
/// '/' is the byte immediately after '.', including for the empty root.
/// Removing "2" cannot remove a sibling named "20" or "2a".
pub(crate) fn descendants(id: &str) -> std::ops::Range<String> {
    format!("{id}.")..format!("{id}/")
}

fn remove_subtree(tree: &mut Tree, id: &str) {
    if tree.remove(id).is_none() {
        return;
    }
    let range = descendants(id);
    tree.extract_if(range, |_, _| true).for_each(drop);
}
fn missing_parents(tree: &Tree, id: &str) -> Vec<String> {
    id.match_indices('.')
        .map(|(n, _)| &id[..n])
        .filter(|p| !tree.contains_key(*p))
        .map(str::to_owned)
        .collect()
}

impl Affine {
    pub(crate) fn compose(self, local: Affine) -> Self {
        let (tx, ty) = self.point(local.tx, local.ty);
        Self {
            a: self.a * local.a + self.c * local.b,
            b: self.b * local.a + self.d * local.b,
            c: self.a * local.c + self.c * local.d,
            d: self.b * local.c + self.d * local.d,
            tx,
            ty,
        }
    }
    pub(crate) fn unproject(self, x: f32, y: f32) -> Option<(f32, f32)> {
        let det = self.a * self.d - self.b * self.c;
        if det == 0. || !det.is_finite() {
            return None;
        }
        let (x, y) = (x - self.tx, y - self.ty);
        Some((
            (self.d * x - self.c * y) / det,
            (self.a * y - self.b * x) / det,
        ))
    }
}

impl Rect {
    pub(crate) fn contains(self, x: f32, y: f32) -> bool {
        x >= self.x && y >= self.y && x < self.x + self.width && y < self.y + self.height
    }
    fn intersect(self, other: Rect) -> Rect {
        let (x, y) = (self.x.max(other.x), self.y.max(other.y));
        Rect {
            x,
            y,
            width: ((self.x + self.width).min(other.x + other.width) - x).max(0.),
            height: ((self.y + self.height).min(other.y + other.height) - y).max(0.),
        }
    }
}

impl Layer {
    pub(crate) fn new(source: Source, w: u32, h: u32) -> Self {
        Self {
            source: Some(source),
            width: w as f32,
            height: h as f32,
            ax: w as f32 / 2.,
            ay: h as f32 / 2.,
            ..Self::default()
        }
    }
    fn matrix(&self) -> Affine {
        let (sin, cos) = (self.rotation % 360.).to_radians().sin_cos();
        let sx = self.sx / if self.rx { -100. } else { 100. };
        let sy = self.sy / if self.ry { -100. } else { 100. };
        let (a, b, c, d) = (cos * sx, sin * sx, -sin * sy, cos * sy);
        Affine {
            a,
            b,
            c,
            d,
            tx: self.left + self.ax - a * self.ax - c * self.ay,
            ty: self.top + self.ay - b * self.ax - d * self.ay,
        }
    }
    fn apply(&mut self, t: &Tag) -> Result<()> {
        if let Some((x, y)) = &mut self.pending_extent {
            *x &= !t.has("anchorx");
            *y &= !t.has("anchory");
        }
        for (key, field) in [
            ("left", &mut self.left),
            ("top", &mut self.top),
            ("anchorx", &mut self.ax),
            ("anchory", &mut self.ay),
            ("xscale", &mut self.sx),
            ("yscale", &mut self.sy),
            ("rotate", &mut self.rotation),
            ("alpha", &mut self.alpha),
        ] {
            *field = t.float(key, *field)?;
        }
        self.rotation %= 360.;
        self.visible = t.flag("visible", self.visible);
        self.rx = t.flag("reversex", self.rx);
        self.ry = t.flag("reversey", self.ry);
        self.negative = t.flag("negative", self.negative);
        self.gray = t.flag("grayscale", self.gray);
        self.draggable = t.flag("draggable", self.draggable);
        self.threshold = t.num("clickablethreshold", self.threshold);
        self.tint = t.color("colormultiply", self.tint)? & 0xffffff;
        self.intermediate = t.flag("intermediate_render", self.intermediate);
        if t.has("shader") {
            self.shader = (!t.field("shader").is_empty()).then(|| t.field("shader").into());
        }
        if t.has("dragarea") {
            self.drag_area = Some(rectangle(t.field("dragarea"))?);
        }
        if t.has("clip") {
            let crop = rectangle(t.field("clip"))?;
            self.crop = (crop.width > 0. && crop.height > 0.).then_some(crop);
        }
        self.blend = match t.field("layermode") {
            "normal" => Blend::Normal,
            "add" => Blend::Add,
            "multiply" => Blend::Multiply,
            "screen" => Blend::Screen,
            _ => self.blend,
        };
        Ok(())
    }
    fn draw(&self, name: &str, parent: &Projection) -> Option<Arc<Draw>> {
        let source = self.source.as_ref()?.clone();
        let full = Rect {
            width: self.width,
            height: self.height,
            ..Rect::default()
        };
        let crop = self.crop.map(|r| r.intersect(full));
        let bounds = crop.map_or(full, |r| Rect {
            width: r.width,
            height: r.height,
            ..Rect::default()
        });
        if bounds.width <= 0. || bounds.height <= 0. {
            return None;
        }
        Some(Arc::new(Draw {
            id: name.into(),
            source,
            bounds,
            transform: parent.transform,
            crop,
            clip: parent.clip,
            opacity: (parent.alpha * self.source_alpha).clamp(0., 1.),
            tint: parent.tint,
            blend: self.blend,
            negative: self.negative,
            grayscale: self.gray,
            mask: self.mask.clone(),
            mask_step: self.mask_step,
            mask_vague: self.mask_vague,
            shader: None,
            shader_id: self.shader.clone(),
            shader_parameters: self.shader_parameters.clone(),
            shader_textures: self.shader_textures.clone(),
        }))
    }
    fn composite(&self, name: &str, projection: &Projection) -> Draw {
        Draw {
            id: name.into(),
            source: Source::Group(0),
            bounds: Rect::default(),
            transform: Affine::default(),
            crop: None,
            clip: projection.clip,
            opacity: projection.alpha,
            tint: projection.tint,
            blend: self.blend,
            negative: self.negative,
            grayscale: self.gray,
            mask: self.mask.clone(),
            mask_step: self.mask_step,
            mask_vague: self.mask_vague,
            shader: None,
            shader_id: self.shader.clone(),
            shader_parameters: self.shader_parameters.clone(),
            shader_textures: self.shader_textures.clone(),
        }
    }
    fn is_group(&self) -> bool {
        self.source.is_none()
            && self.pending_image.is_none()
            && self.film.is_none()
            && self.slider.is_none()
            && !self.message
    }

    fn write_listener(current: &mut Arc<Tree>, id: &str, next: &mut Arc<Self>, t: &Tag) {
        let kind = t.field("type");
        let mode = t.field("mode");
        if matches!(mode, "enable" | "disable")
            && (!next.events.contains_key(kind)
                || next.disabled.contains(kind) == (mode == "disable"))
        {
            return;
        }
        // A property fork still shares its listener bank. A replacement at
        // the very same path does not. Never publish pending geometry here.
        let live = current.get(id);
        let same_node = live.is_some_and(|v| Arc::ptr_eq(v, next));
        let same_bank = same_node || live.is_some_and(|v| Arc::ptr_eq(&v.events, &next.events));
        let layer = Arc::make_mut(next);
        match mode {
            "init" => {
                Arc::make_mut(&mut layer.events).insert(kind.to_owned(), t.clone());
                layer.disabled.remove(kind);
            }
            "reset" => {
                Arc::make_mut(&mut layer.events).remove(kind);
                layer.disabled.remove(kind);
            }
            "enable" => {
                layer.disabled.remove(kind);
            }
            _ => {
                layer.disabled.insert(kind.into());
            }
        }
        if same_bank {
            if let Some(live) = Arc::make_mut(current).get_mut(id) {
                if same_node {
                    *live = Arc::clone(next);
                } else {
                    let live = Arc::make_mut(live);
                    live.events = Arc::clone(&next.events);
                    live.disabled.clone_from(&next.disabled);
                }
            }
        }
    }
    fn info(&self) -> Bank {
        let mut result = Bank::new();
        for (name, v) in [
            ("left", self.left),
            ("top", self.top),
            ("width", self.width),
            ("height", self.height),
            ("anchorx", self.ax),
            ("anchory", self.ay),
            ("xscale", self.sx),
            ("yscale", self.sy),
            ("rotate", self.rotation),
            ("alpha", self.alpha),
        ] {
            result.insert(name.into(), (v as i32).into());
        }
        for (name, v) in [
            ("visible", self.visible),
            ("reversex", self.rx),
            ("reversey", self.ry),
            ("negative", self.negative),
            ("grayscale", self.gray),
            ("draggable", self.draggable),
        ] {
            result.insert(name.into(), i32::from(v).into());
        }
        for (name, rect) in [("clip", self.crop), ("dragarea", self.drag_area)] {
            let r = rect.unwrap_or_default();
            result.insert(
                name.into(),
                format!("{},{},{},{}", r.x, r.y, r.width, r.height).into(),
            );
        }
        let mode: i32 = match self.blend {
            Blend::Normal => 0,
            Blend::Add => 1,
            Blend::Multiply => 2,
            Blend::ColorKey(_) => 3,
            Blend::Screen => 4,
        };
        result.insert("layermode".into(), mode.into());
        result.insert("colormultiply".into(), (self.tint as i32).into());
        result.insert("clickablethreshold".into(), self.threshold.into());
        result.insert("shader".into(), self.shader.as_deref().unwrap_or("").into());
        result.insert(
            "shaderconstant.size".into(),
            self.shader_parameters
                .as_ref()
                .map_or(0, |p| p.len() as i32)
                .into(),
        );
        if self.source.is_some() {
            result.insert("surfacewidth".into(), (self.width as i32).into());
            result.insert("surfaceheight".into(), (self.height as i32).into());
        }
        result
    }
}

#[derive(Clone, Copy)]
struct Projection {
    transform: Affine,
    alpha: f32,
    tint: u32,
    clip: Option<Rect>,
}
impl Default for Projection {
    fn default() -> Self {
        Self {
            transform: Affine::default(),
            alpha: 1.,
            tint: 0xffffff,
            clip: None,
        }
    }
}

fn multiply(a: u32, b: u32) -> u32 {
    let mut out = 0;
    for i in [0, 8, 16] {
        out |= ((((a >> i) & 255) * ((b >> i) & 255) + 127) / 255) << i;
    }
    out
}

fn ordinary_surface(s: &Source) -> bool {
    matches!(
        s,
        Source::Image(_) | Source::Solid(_) | Source::Pixels(_) | Source::SavedImage(..)
    )
}

impl Projection {
    fn project(mut self, layer: &Layer, glyph: Option<(bool, Option<(f32, f32)>)>) -> Option<Self> {
        if !glyph.map_or(layer.visible, |v| v.0)
            || layer.sx <= 0.
            || layer.sy <= 0.
            || layer.alpha < 0.
        {
            return None;
        }
        let mut local = layer.matrix();
        if let Some((_, Some((x, y)))) = glyph {
            local.tx += x - layer.left;
            local.ty += y - layer.top;
        }
        self.transform = self.transform.compose(local);
        let a = self.transform;
        if ![a.a, a.b, a.c, a.d, a.tx, a.ty]
            .iter()
            .all(|v| v.is_finite())
        {
            return None;
        }
        self.alpha *= (layer.alpha / 255.).clamp(0., 1.);
        self.tint = multiply(self.tint, layer.tint);
        if layer.source.is_none() {
            if let Some(r) = layer.crop {
                let corners = [
                    (r.x, r.y),
                    (r.x + r.width, r.y),
                    (r.x, r.y + r.height),
                    (r.x + r.width, r.y + r.height),
                ];
                let mut p = [f32::MAX, f32::MAX, f32::MIN, f32::MIN];
                for (x, y) in corners.map(|(x, y)| a.point(x, y)) {
                    p[0] = p[0].min(x);
                    p[1] = p[1].min(y);
                    p[2] = p[2].max(x);
                    p[3] = p[3].max(y);
                }
                let clip = Rect {
                    x: p[0],
                    y: p[1],
                    width: p[2] - p[0],
                    height: p[3] - p[1],
                };
                self.clip = Some(self.clip.map_or(clip, |r| r.intersect(clip)));
            }
        }
        Some(self)
    }
}

#[derive(Clone, Serialize, Deserialize)]
pub(crate) struct TransitionState {
    previous: Draws,
    start: u64,
    duration: u32,
    rule: Option<Arc<str>>,
    vague: i32,
    pub status: i32,
}

/// An outgoing screen is transient; neither the screen nor its delay belongs in BOWS.
#[derive(Clone)]
struct LoadOrigin {
    draws: Draws,
    wait_until: Option<u64>,
}

#[derive(Clone, Default, Serialize, Deserialize)]
pub(crate) struct Scene {
    current: Arc<Tree>,
    next: Arc<Tree>,
    pub transition: Option<TransitionState>,
    pub text: Messages,
    pub revision: u64,
    pub sequence: Option<(Tag, Vec<Tag>)>,
    #[serde(default)]
    shaders: BTreeMap<String, Arc<str>>,
    #[serde(skip)]
    published: Draws,
    /// Before the first publication after a named load, the outgoing image
    /// belongs to the live game. The slot may have been saved inside a menu.
    #[serde(skip)]
    load_origin: Option<LoadOrigin>,
    #[serde(skip)]
    input_only: Arc<[(usize, Arc<Draw>)]>,
    #[serde(skip)]
    ordered: Vec<String>,
    #[serde(skip)]
    dirty: bool,
    #[serde(skip)]
    sort_dirty: bool,
    #[serde(skip)]
    running: BTreeSet<String>,
    #[serde(skip)]
    actor_roster: Option<BTreeSet<u64>>,
    #[serde(skip)]
    progress_ids: Vec<u64>,
    #[serde(skip)]
    links: Vec<text::PublishedLink>,
    #[serde(skip)]
    pub(crate) awaiting_extents: bool,
}

impl Scene {
    pub fn invalidate(&mut self) {
        self.actor_roster = None;
        self.sort_dirty = true;
        self.dirty = true;
        self.running.clear();
        self.running.extend(
            self.current
                .iter()
                .filter(|(_, v)| v.running())
                .map(|(id, _)| id.clone()),
        );
    }
    pub fn frame(&self) -> Draws {
        self.published.clone()
    }
    pub fn transition_frame(&self, now: u64) -> Option<Transition> {
        let stage = self.transition.as_ref()?;
        Some(Transition {
            previous: stage.previous.clone(),
            rule: stage.rule.clone(),
            vague: stage.vague,
            progress: ((crate::persist::elapsed(now, stage.start).unwrap_or(0) as f32)
                / stage.duration.max(1) as f32)
                .min(1.),
        })
    }
    pub fn finish_transition(&mut self, now: u64, skip: bool) -> Option<i32> {
        let active = self.transition.as_ref()?;
        if skip || crate::persist::elapsed(now, active.start).unwrap_or(0) >= active.duration as u64
        {
            self.dirty = true;
            self.actor_roster = None;
            return self.transition.take().map(|s| s.status);
        }
        None
    }
    pub fn info(&self, id: &str) -> Option<Bank> {
        Some(self.next.get(&canonical(id).ok()?)?.info())
    }
    /// Commands address NEXT by layer name. The mixer channel, unlike the
    /// lookup path, remains stable when the owning subtree is renamed.
    pub(crate) fn next_video(&self, id: &str) -> Option<&str> {
        let layer = self.next.get(&canonical(id).ok()?)?;
        match layer.source.as_ref()? {
            Source::Video(channel) => Some(channel.as_ref()),
            _ => None,
        }
    }

    /// A pending deletion cannot retire the decoder backing a visible frame.
    /// Match the channel, not just the layer name. Rename moves a whole subtree.
    pub(crate) fn video_owner(&self, key: &str) -> Option<&str> {
        let id = key.strip_prefix("video:")?;
        let owns =
            |l: &Layer| matches!(&l.source,Some(Source::Video(channel)) if channel.as_ref()==key);
        for tree in [&self.next, &self.current] {
            if let Some((name, node)) = tree.get_key_value(id) {
                if owns(node) {
                    return Some(name.as_str());
                }
            }
            if let Some((name, _)) = tree.iter().find(|(_, node)| owns(node)) {
                return Some(name.as_str());
            }
        }
        None
    }
    pub fn actor(&self, id: &str, pending: bool) -> Option<u64> {
        let tree = if pending { &self.next } else { &self.current };
        if let Source::Emote(n) = tree.get(&canonical(id).ok()?)?.source.as_ref()? {
            Some(*n)
        } else {
            None
        }
    }
    /// A key which has not been sampled yet owns its actor, but does not
    /// request a progress call. A frozen transition owns the old frame too.
    pub fn actors(&self) -> BTreeSet<u64> {
        let mut actors = BTreeSet::new();
        for layer in self.current.values().chain(self.next.values()) {
            for src in layer
                .source
                .iter()
                .chain(layer.film.iter().flat_map(Film::sources))
            {
                if let Source::Emote(n) = src {
                    actors.insert(*n);
                }
            }
        }
        if let Some(stage) = &self.transition {
            for d in stage.previous.iter() {
                if let Source::Emote(n) = &d.source {
                    actors.insert(*n);
                }
            }
        }
        actors
    }
    pub(crate) fn live_actors(&mut self) -> &BTreeSet<u64> {
        if self.actor_roster.is_none() {
            self.actor_roster = Some(self.actors());
        }
        self.actor_roster
            .as_ref()
            .expect("actor roster initialized")
    }
    pub(crate) fn progress_ids(&self) -> &[u64] {
        &self.progress_ids
    }
    // Work on the decoded candidate before publication. Recreate only the
    // surface: positioning, events, visibility and bank membership were already
    // determined by script order. Deleted layers incur no decode.
    pub(crate) fn finish_debug_images(&mut self, c: &Core) -> Result<()> {
        for tree in [&mut self.current, &mut self.next] {
            for node in Arc::make_mut(tree).values_mut() {
                if node.pending_image.is_none() {
                    continue;
                }
                let layer = Arc::make_mut(node);
                if let Some(tag) = layer.pending_image.take() {
                    let image = image::create(c, &tag)?;
                    layer.source = image.source;
                    layer.source_alpha = image.source_alpha;
                    layer.width = image.width;
                    layer.height = image.height;
                    if let Some((x, y)) = layer.pending_extent.take() {
                        if x {
                            layer.ax = image.ax;
                        }
                        if y {
                            layer.ay = image.ay;
                        }
                    }
                    layer.mask = image.mask;
                }
            }
        }
        Ok(())
    }

    fn layer_has_pixels(layer: &Layer) -> bool {
        let has_pixels = |s: &Source| matches!(s, Source::Pixels(_));
        layer.source.as_ref().is_some_and(has_pixels)
            || layer
                .film
                .as_ref()
                .is_some_and(|f| f.sources().any(has_pixels))
    }
    pub(crate) fn has_edited_pixels(&self) -> bool {
        self.current
            .values()
            .chain(self.next.values())
            .any(|v| Self::layer_has_pixels(v))
            || self.transition.as_ref().is_some_and(|t| {
                t.previous
                    .iter()
                    .any(|d| matches!(d.source, Source::Pixels(_)))
            })
    }
    /// Walk only the edited parts of a private save candidate. Unmodified
    /// banks share their nodes with the live scene until publication.
    pub(crate) fn visit_pixels(
        &mut self,
        mut visit: impl FnMut(&mut Arc<crate::Bitmap>) -> Result<()>,
    ) -> Result<()> {
        let is_pixel = |s: &Source| matches!(s, Source::Pixels(_));
        let mut remap = |s: &mut Source| match s {
            Source::Pixels(p) => visit(p),
            _ => Ok(()),
        };
        for tree in [&mut self.current, &mut self.next] {
            if !tree.values().any(|l| Self::layer_has_pixels(l)) {
                continue;
            }
            for layer in Arc::make_mut(tree)
                .values_mut()
                .filter(|l| Self::layer_has_pixels(l))
            {
                let l = Arc::make_mut(layer);
                if let Some(s) = &mut l.source {
                    remap(s)?;
                }
                if let Some(film) = &mut l.film {
                    film.restore_sources(&mut remap)?;
                }
            }
        }
        if let Some(stage) = &mut self.transition {
            if stage.previous.iter().any(|d| is_pixel(&d.source)) {
                for d in Arc::make_mut(&mut stage.previous)
                    .iter_mut()
                    .filter(|v| is_pixel(&v.source))
                {
                    remap(&mut Arc::make_mut(d).source)?;
                }
            }
        }
        Ok(())
    }

    /// A tree proven to have one owner on the wire must not be forked just
    /// to replace its handles or rebase a clock twice.
    fn edit_saved_trees(&mut self, mut visit: impl FnMut(&mut Tree) -> Result<()>) -> Result<()> {
        if Arc::ptr_eq(&self.current, &self.next) {
            self.next = Arc::default();
            let status = visit(Arc::make_mut(&mut self.current));
            self.next = self.current.clone();
            status
        } else {
            visit(Arc::make_mut(&mut self.current))?;
            visit(Arc::make_mut(&mut self.next))
        }
    }

    fn distinct_trees(&self) -> impl Iterator<Item = &Tree> {
        std::iter::once(self.current.as_ref())
            .chain((!Arc::ptr_eq(&self.current, &self.next)).then_some(self.next.as_ref()))
    }

    pub fn restore_sources(
        &mut self,
        mapping: &BTreeMap<u64, u64>,
        mut thumbnails: ThumbnailRestore<'_>,
    ) -> Result<()> {
        let mut remap = |s: &mut Source| -> Result<()> {
            if let Source::SavedImage(key, pixels) = s {
                thumbnails.bind(key, pixels)?;
            }
            if let Source::Emote(n) = s {
                *n = *mapping.get(n).ok_or("missing saved actor")?;
            }
            Ok(())
        };
        self.edit_saved_trees(|tree| {
            for l in tree.values_mut() {
                if l.film.is_none()
                    && !matches!(l.source, Some(Source::SavedImage(..) | Source::Emote(_)))
                {
                    continue;
                }
                let layer = Arc::make_mut(l);
                if let Some(s) = &mut layer.source {
                    remap(s)?;
                }
                if let Some(film) = &mut layer.film {
                    film.restore_sources(&mut remap)?;
                }
            }
            Ok(())
        })?;
        if let Some(stage) = &mut self.transition {
            for d in Arc::make_mut(&mut stage.previous) {
                remap(&mut Arc::make_mut(d).source)?;
            }
        }
        self.invalidate();
        Ok(())
    }
    pub(crate) fn begin_load_output(&mut self, live: &Scene, host: &dyn crate::Host) {
        if self.transition.is_none() {
            self.load_origin = Some(LoadOrigin {
                draws: live.freeze_previous(|key| host.video_still(key)),
                wait_until: None,
            });
        }
    }
    // Only a wait executed after the load can defer publication. A timer
    // deserialized from a slot is not a request to keep the previous screen.
    pub(crate) fn defer_load_output(&mut self, until: u64) {
        if let Some(origin) = &mut self.load_origin {
            origin.wait_until = Some(until);
        }
    }
    pub(crate) fn load_wait(&self) -> Option<u64> {
        self.load_origin.as_ref()?.wait_until
    }
    pub(crate) fn deferred_output(&self) -> Option<&Draws> {
        let origin = self.load_origin.as_ref()?;
        origin.wait_until.map(|_| &origin.draws)
    }
    pub(crate) fn display_frame(&self) -> Draws {
        self.deferred_output()
            .cloned()
            .unwrap_or_else(|| self.frame())
    }
    pub(crate) fn end_load_output(&mut self) {
        self.load_origin = None;
    }
    pub(crate) fn outgoing_actors(&self) -> impl Iterator<Item = u64> + '_ {
        self.load_origin
            .as_ref()
            .map(|origin| &origin.draws)
            .or_else(|| self.transition.as_ref().map(|stage| &stage.previous))
            .into_iter()
            .flat_map(|draws| draws.iter())
            .filter_map(|d| match d.source {
                Source::Emote(id) => Some(id),
                _ => None,
            })
    }
    pub fn flip(&mut self) {
        self.end_load_output();
        if Arc::ptr_eq(&self.current, &self.next) {
            return;
        }
        self.current = self.next.clone();
        self.text.publish();
        self.invalidate();
    }
    pub(crate) fn insertion(&self, id: &str) -> Result<(String, Vec<String>)> {
        self.plan_canonical(canonical(id)?)
    }
    fn plan_canonical(&self, id: String) -> Result<(String, Vec<String>)> {
        let parents = missing_parents(&self.next, &id);
        if self.next.len() + parents.len() + usize::from(!self.next.contains_key(&id)) > 8192 {
            return Err("layer count exceeds budget".into());
        }
        Ok((id, parents))
    }
    pub fn insert(&mut self, id: String, layer: Layer) -> Result<()> {
        let plan = self.insertion(&id)?;
        self.insert_ready(plan, layer);
        Ok(())
    }
    pub(crate) fn insert_ready(&mut self, (id, parents): (String, Vec<String>), layer: Layer) {
        self.actor_roster = None;
        let tree = Arc::make_mut(&mut self.next);
        for p in parents {
            tree.insert(p, Arc::new(Layer::default()));
        }
        remove_subtree(tree, &id);
        tree.insert(id, Arc::new(layer));
    }
    pub fn remove(&mut self, id: &str) -> Result<()> {
        let id = canonical(id)?;
        if self.next.contains_key(&id) {
            self.actor_roster = None;
            remove_subtree(Arc::make_mut(&mut self.next), &id);
        }
        Ok(())
    }
    pub(crate) fn in_next(&self, key: &str) -> bool {
        self.next.contains_key(key)
    }

    fn rename(&mut self, root: &str, dest: &str) -> Result<bool> {
        if root == dest || !self.next.contains_key(root) {
            return Ok(false);
        }
        if dest.is_empty() || descendant(dest, root) || descendant(root, dest) {
            return Err("invalid subtree rename".into());
        }
        let mut changes = Vec::new();
        for (k, v) in self
            .next
            .get_key_value(root)
            .into_iter()
            .chain(self.next.range(descendants(root)))
        {
            let new_name = format!("{}{}", dest, &k[root.len()..]);
            canonical(&new_name)?;
            changes.push((new_name, v.clone()));
        }
        let parents = missing_parents(&self.next, dest);
        if self.next.len() + parents.len() > 8192 {
            return Err("layer count exceeds budget".into());
        }
        let tree = Arc::make_mut(&mut self.next);
        remove_subtree(tree, root);
        remove_subtree(tree, dest);
        for p in parents {
            tree.insert(p, Arc::new(Layer::default()));
        }
        tree.extend(changes);
        Ok(true)
    }

    fn change_event(&mut self, id: &str, t: &Tag) -> Result<()> {
        let kind = t.field("type");
        if !matches!(
            kind,
            "click" | "rollover" | "rollout" | "dragin" | "drag" | "dragout"
        ) {
            return Err(format!("unknown layer event type {kind}"));
        }
        let mode = t.field("mode");
        if !matches!(mode, "init" | "reset" | "enable" | "disable") {
            return Err(format!("unknown layer event mode {mode}"));
        }
        let Some(target) = self.next.get(id) else {
            return Ok(());
        };
        // Only enable/disable propagate through an implicit group. Listener
        // registration and reset belong to exactly the requested node.
        let group = target.is_group() && matches!(mode, "enable" | "disable");
        let tree = Arc::make_mut(&mut self.next);
        if group {
            for (key, node) in tree.range_mut(descendants(id)) {
                if !node.is_group() {
                    Layer::write_listener(&mut self.current, key, node, t);
                }
            }
        } else if let Some(next) = tree.get_mut(id) {
            Layer::write_listener(&mut self.current, id, next, t);
        }
        Ok(())
    }
    pub(crate) fn listeners(&self) -> impl Iterator<Item = (&str, &Tag, bool)> {
        self.next.iter().flat_map(|(id, layer)| {
            layer
                .events
                .iter()
                .map(move |(kind, listener)| (id.as_str(), listener, layer.disabled.contains(kind)))
        })
    }
    pub(crate) fn shared_listeners(&self) -> Vec<String> {
        self.current
            .iter()
            .filter_map(|(id, live)| {
                self.next
                    .get(id)
                    .filter(|v| !Arc::ptr_eq(v, live) && Arc::ptr_eq(&v.events, &live.events))
                    .map(|_| id.clone())
            })
            .collect()
    }
    pub(crate) fn reconnect_listeners(&mut self, keys: Vec<String>) -> Result<()> {
        if keys.len() > self.current.len() {
            return Err("invalid listener bank count".into());
        }
        for id in keys {
            let live = self
                .current
                .get(&id)
                .ok_or("missing current listener bank")?;
            let next = Arc::make_mut(&mut self.next)
                .get_mut(&id)
                .ok_or("missing pending listener bank")?;
            if live.events != next.events || live.disabled != next.disabled {
                return Err("inconsistent shared listener bank".into());
            }
            Arc::make_mut(next).events = Arc::clone(&live.events);
        }
        Ok(())
    }
    fn next_mutate(&mut self, id: &str, value: Arc<Layer>) {
        // Property-only edits and key changes within a film retain the
        // same owners. Replacing the image or the key table may not.
        let tree = Arc::make_mut(&mut self.next);
        if let Some(old) = tree.get_mut(id) {
            if self.actor_roster.is_some() && !old.same_owners(&value) {
                self.actor_roster = None;
            }
            *old = value;
        } else {
            self.actor_roster = None;
            tree.insert(id.to_owned(), value);
        }
    }
    pub(crate) fn listener_bank(&self, id: &str) -> Option<std::sync::Weak<BTreeMap<String, Tag>>> {
        self.current
            .get(id)
            .map(|node| Arc::downgrade(&node.events))
    }
    pub fn event(&self, id: &str, kind: &str) -> Option<Tag> {
        self.listener(id, kind).cloned()
    }
    pub(crate) fn listener(&self, id: &str, kind: &str) -> Option<&Tag> {
        let l = self.current.get(id)?;
        if l.disabled.contains(kind) {
            return None;
        }
        l.events.get(kind)
    }
    pub fn draggable(&self, id: &str) -> bool {
        self.current.get(id).is_some_and(|l| l.draggable)
    }
    pub fn drag(&mut self, id: &str, dx: f32, dy: f32) {
        let Some(old) = self.current.get(id) else {
            return;
        };
        if !old.draggable {
            return;
        }
        let mut layer = old.as_ref().clone();
        layer.left = (layer.left + dx).clamp(-1e6, 1e6);
        layer.top = (layer.top + dy).clamp(-1e6, 1e6);
        if let Some(area) = layer.drag_area {
            layer.left = layer
                .left
                .clamp(area.x, area.x + (area.width - layer.width).max(0.));
            layer.top = layer
                .top
                .clamp(area.y, area.y + (area.height - layer.height).max(0.));
        }
        self.replace_live(id, Arc::new(layer));
    }
    fn replace_live(&mut self, id: &str, value: Arc<Layer>) {
        if value.running() {
            if !self.running.contains(id) {
                self.running.insert(id.to_owned());
            }
        } else {
            self.running.remove(id);
        }
        let shared = self
            .current
            .get(id)
            .zip(self.next.get(id))
            .is_some_and(|(a, b)| Arc::ptr_eq(a, b));
        if shared {
            self.next_mutate(id, value.clone());
        }
        if self.actor_roster.is_some()
            && self
                .current
                .get(id)
                .is_none_or(|old| !old.same_owners(&value))
        {
            self.actor_roster = None;
        }
        Arc::make_mut(&mut self.current).insert(id.to_owned(), value);
        self.dirty = true;
    }
    // An input surface sits just before the next published draw. Merge back to
    // front without disturbing text-link indices, transition snapshots or GPU work.
    fn hit_surfaces(&self) -> impl Iterator<Item = &Draw> {
        let mut painted = self.published.iter().rev();
        let mut extra = self.input_only.iter().rev().peekable();
        std::iter::from_fn(move || {
            if extra.peek().is_some_and(|(at, _)| *at == painted.len()) {
                extra.next().map(|(_, d)| d.as_ref())
            } else {
                painted.next().map(Arc::as_ref)
            }
        })
    }

    pub fn hits(&self, host: &dyn crate::Host, x: f32, y: f32) -> Vec<String> {
        let mut result = Vec::new();
        let mut seen = BTreeSet::new();
        for d in self.hit_surfaces() {
            if d.clip.is_some_and(|r| !r.contains(x, y))
                || (d.opacity <= 0. && !ordinary_surface(&d.source))
            {
                continue;
            }
            let Some((lx, ly)) = d.transform.unproject(x, y) else {
                continue;
            };
            if !d.bounds.contains(lx, ly) {
                continue;
            }
            let mut id: &str = &d.id;
            if let Some(l) = self.current.get(id) {
                if l.threshold != 0 {
                    let Ok(threshold) = u8::try_from(l.threshold) else {
                        continue;
                    };
                    let pixels = match &d.source {
                        Source::Image(file) => {
                            let Ok(Some(bitmap)) = host.image_pixels(file) else {
                                continue;
                            };
                            Some(bitmap)
                        }
                        Source::Pixels(image) | Source::SavedImage(_, image) => Some(image.clone()),
                        Source::Solid(_) => {
                            if ((l.source_alpha * 255.) as u8) < threshold {
                                continue;
                            }
                            None
                        }
                        _ => None,
                    };
                    if let Some(image) = pixels {
                        let px = (lx - d.bounds.x + d.crop.unwrap_or_default().x) as usize;
                        let py = (ly - d.bounds.y + d.crop.unwrap_or_default().y) as usize;
                        if px >= image.width as usize || py >= image.height as usize {
                            continue;
                        }
                        let idx = (py * image.width as usize + px) * 4 + 3;
                        if image.rgba.get(idx).copied().unwrap_or(0) < threshold {
                            continue;
                        }
                    }
                }
            }
            loop {
                if let Some(l) = self.current.get(id) {
                    if (!l.events.is_empty() || l.draggable) && seen.insert(id.to_owned()) {
                        result.push(id.to_owned());
                    }
                }
                let Some((p, _)) = id.rsplit_once('.') else {
                    break;
                };
                id = p;
            }
        }
        result
    }
    pub fn refresh(&mut self, now: u64) {
        if !self.dirty {
            return;
        }
        if self.sort_dirty {
            self.ordered = self.current.keys().cloned().collect();
            self.ordered.sort_unstable_by(|a, b| z_order(a, b));
            self.sort_dirty = false;
        }
        self.links.clear();
        let mut list = Vec::with_capacity(self.published.len());
        let mut input_only = Vec::new();
        let mut projections: BTreeMap<&str, Option<Projection>> = BTreeMap::new();
        let mut layered = BTreeSet::new();
        // Dotted paths sort in depth-first order. Closing a span only writes
        // its length, so hit testing, text links and shared ownership continue
        // to use a single, stable sequence of world-space draws.
        let mut groups: Vec<(&str, usize)> = Vec::new();
        let close = |list: &mut Vec<Arc<Draw>>, index: usize| {
            let count = list.len() - index - 1;
            Arc::make_mut(&mut list[index]).source = Source::Group(count);
        };
        for id in &self.ordered {
            while groups.last().is_some_and(|(name, _)| !descendant(id, name)) {
                if let Some((_, start)) = groups.pop() {
                    close(&mut list, start);
                }
            }
            let Some(l) = self.current.get(id) else {
                continue;
            };
            let parent = match id.rsplit_once('.') {
                Some((p, _)) => projections.get(p).copied().flatten(),
                None => Some(Projection::default()),
            };
            let mut projected = parent.and_then(|p| p.project(l, self.text.glyph(id)));
            if l.intermediate && l.is_group() {
                if let Some(p) = &mut projected {
                    // A plain identity group needs no extra surface.
                    if p.alpha > 0.
                        && (p.alpha < 1.
                            || p.tint != 0xffffff
                            || l.blend != Blend::Normal
                            || l.negative
                            || l.gray
                            || l.mask.is_some()
                            || l.shader.is_some())
                    {
                        let mut draw = l.composite(id, p);
                        draw.shader = l
                            .shader
                            .as_ref()
                            .and_then(|key| self.shaders.get(&**key))
                            .cloned();
                        groups.push((id, list.len()));
                        list.push(Arc::new(draw));
                        p.alpha = 1.;
                        p.tint = 0xffffff;
                    }
                }
            }
            projections.insert(id, projected);
            if l.message {
                layered.insert(l.message_owner.as_deref().unwrap_or(id));
            }
            let Some(projected) = projected else { continue };
            // Visibility gates the whole branch. Display alpha only affects drawing.
            // Event bindings can change on a shared listener bank without a flip.
            if projected.alpha == 0. {
                if l.slider.is_none()
                    && !l.message
                    && l.source.as_ref().is_some_and(ordinary_surface)
                {
                    if let Some(surface) = l.draw(id, &projected) {
                        input_only.push((list.len(), surface));
                    }
                }
                continue;
            }
            if let Some(mut draw) = l.draw(id, &projected) {
                if let Some(path) = l.shader.as_ref().and_then(|id| self.shaders.get(&**id)) {
                    Arc::make_mut(&mut draw).shader = Some(path.clone());
                }
                list.push(draw);
            }
            if let Some(slider) = &l.slider {
                if let Some(draw) = slider.draw(l, id, projected) {
                    list.push(draw);
                }
            }
            if l.message {
                let owner = l.message_owner.as_deref().unwrap_or(id);
                self.text
                    .draw(id, Some(owner), projected, now, &mut list, &mut self.links);
            }
        }
        for (_, start) in groups.into_iter().rev() {
            close(&mut list, start);
        }
        if !input_only.is_empty() || !self.input_only.is_empty() {
            self.input_only = input_only.into();
        }
        self.text
            .draw_overlay(&layered, now, &mut list, &mut self.links);
        // Preserve object identity across insertions and deletions. Reuse only
        // after checking the full draw, including parent projection and masks.
        // A shifted run aligns at the far edge, without a hash map per frame.
        let old = &self.published;
        let mut changed = list.len() != old.len();
        let delta = old.len() as isize - list.len() as isize;
        for (i, new) in list.iter_mut().enumerate() {
            let equal = |d: &&Arc<Draw>| {
                match (&d.source, &new.source) {
                    (Source::Pixels(a), Source::Pixels(b))
                    | (Source::SavedImage(_, a), Source::SavedImage(_, b))
                        if !Arc::ptr_eq(a, b) =>
                    {
                        return false
                    }
                    _ => {}
                }
                d.as_ref() == new.as_ref()
            };
            let matched = old.get(i).filter(equal).or_else(|| {
                if delta == 0 {
                    return None;
                }
                old.get(i.checked_add_signed(delta)?).filter(equal)
            });
            if let Some(draw) = matched {
                *new = draw.clone()
            } else {
                changed = true
            }
        }
        if changed {
            self.progress_ids.clear();
            for draw in &list {
                if let Source::Emote(id) = &draw.source {
                    if !self.progress_ids.contains(id) {
                        self.progress_ids.push(*id);
                    }
                }
            }
            self.published = list.into();
            self.revision = self.revision.wrapping_add(1);
        }
        self.dirty = false;
    }
    pub fn validate(&self) -> Result<()> {
        for tree in self.distinct_trees() {
            if tree.len() > 8192 {
                return Err("too many saved layers".into());
            }
            for (id, l) in tree.iter() {
                if canonical(id)? != *id || !missing_parents(tree, id).is_empty() {
                    return Err("invalid saved tree".into());
                }
                if !(0.0..=16384.0).contains(&l.width) || !(0.0..=16384.0).contains(&l.height) {
                    return Err("invalid saved geometry".into());
                }
                if let Some(Source::Pixels(bitmap)) = &l.source {
                    image::validate(bitmap)?;
                }
                l.validate_tracks()?;
            }
        }
        self.text.validate()
    }
}

pub(crate) fn cover(c: &Core, file: &str) -> Result<Option<Draws>> {
    let Some(image) = image::find_image(c, file)? else {
        return Ok(None);
    };
    let layer = Layer::new(Source::Image(image.path.into()), image.width, image.height);
    let mut draws = c.game.scene.frame().to_vec();
    draws.push(
        layer
            .draw("@avoid", &Projection::default())
            .ok_or("empty avoid image")?,
    );
    Ok(Some(draws.into()))
}

/// Named loads run the same transition after onLoad. Their outgoing draw
/// belongs to the previous owner, not the decoder bank under construction.
pub(crate) fn transition(c: &mut Core, t: &Tag, outgoing: Option<&Scene>) -> Result<()> {
    if c.game.scene.transition.is_some() {
        return Err("nested transition".into());
    }
    let kind = t.field("type");
    if !matches!(kind, "0" | "1" | "2") {
        return Ok(());
    }
    let rule: Option<Arc<str>> = if kind == "2" {
        let Some(image) = image::find_image(c, t.field("rule"))? else {
            if outgoing.is_some() {
                return Err("load transition rule unavailable".into());
            }
            c.host.log(1, "transition rule unavailable");
            return Ok(());
        };
        Some(image.path.into())
    } else {
        None
    };
    let scene = &mut c.game.scene;
    let script = &mut c.game.script;
    scene.refresh(c.now);
    if kind == "0" {
        scene.flip();
        script
            .active
            .wait(false, crate::script::Reason::Time(c.now));
        return Ok(());
    }
    let previous = match outgoing {
        Some(live) => live.freeze_previous(|key| c.host.video_still(key)),
        None => scene.freeze_previous(|key| match &c.restore_bank {
            Some(bank) => bank.still(key),
            None if !c.restoring => c.host.video_still(key),
            _ => None,
        }),
    };
    scene.flip();
    let allow_input = t.flag("input", true) && (t.field("input") != "2" || script.skipping());
    scene.actor_roster = None;
    scene.transition = Some(TransitionState {
        previous,
        rule,
        status: script.active.status,
        start: c.now,
        duration: t.ms("time"),
        vague: t.num("vague", 1).clamp(1, 999745),
    });
    script.active.status = if allow_input { 2 } else { 4 };
    Ok(())
}

pub(crate) fn command(c: &mut Core, t: &Tag) -> Result<()> {
    let raw_id = t.field("id");
    match t.name.as_str() {
        // History seeks still build NEXT. Publication belongs to the script
        // after the in-memory restore and onDebugSkipOut.
        "flip" | "trans" if c.game.script.debug_target.is_some() => return Ok(()),
        "flip" => c.game.scene.flip(),
        "trans" => transition(c, t, None)?,
        "lyc" => {
            let id = canonical(raw_id)?;
            let layer = if c.game.script.debug_target.is_some() {
                Layer {
                    pending_image: Some(Arc::new(t.clone())),
                    pending_extent: Some((true, true)),
                    ..Layer::default()
                }
            } else {
                image::create(c, t)?
            };
            let plan = c.game.scene.plan_canonical(id)?;
            c.game.scene.insert_ready(plan, layer);
        }
        "lydel" | "animedel" => {
            if t.has("id") {
                c.game.scene.remove(raw_id)?;
            }
        }
        "lyrename" => {
            let (src, dst) = (canonical(raw_id)?, canonical(t.field("to"))?);
            if c.game.scene.rename(&src, &dst)? {
                crate::persist::move_stage(&mut c.game, &src, &dst);
            }
        }
        "lyprop" => {
            let id = canonical_view(raw_id)?;
            let Some(old) = c.game.scene.next.get(id.as_ref()) else {
                return Ok(());
            };
            let mut candidate = old.as_ref().clone();
            candidate.apply(t)?;
            shader::properties(c, &mut candidate, t)?;
            if candidate.is_group() && t.has("intermediate_render_mask") {
                candidate.mask = image::find_image(c, t.field("intermediate_render_mask"))?
                    .map(|v| v.path.into());
            } else if t.has("mask") {
                candidate.mask = image::find_image(c, t.field("mask"))?.map(|v| v.path.into());
            }
            c.game.scene.next_mutate(&id, Arc::new(candidate));
        }
        "lyevent" => c.game.scene.change_event(&canonical_view(raw_id)?, t)?,
        "lyshader" => shader::register(c, t)?,
        "lyedit" => image::pixel_edit(c, t)?,
        "slider" => slider::create(c, t)?,
        "anime" | "lytween" | "tweenset" | "/tweenset" | "lytweendel" => timeline::command(c, t)?,
        _ => text::command(c, t)?,
    }
    Ok(())
}

impl Scene {
    pub(crate) fn snapshot_reserve(&self) -> usize {
        // Just a capacity estimate. Pixel data and the archive's hard
        // limits are accounted for separately by the writer.
        self.current
            .len()
            .saturating_add(self.next.len())
            .saturating_mul(768)
    }
    pub(crate) fn shared_nodes(&self) -> Vec<String> {
        self.current
            .iter()
            .filter_map(|(id, v)| {
                self.next
                    .get(id)
                    .filter(|other| Arc::ptr_eq(v, other))
                    .map(|_| id.clone())
            })
            .collect()
    }
    pub(crate) fn reconnect(&mut self, ids: Vec<String>, old: u64, now: u64) -> Result<()> {
        self.validate()?;
        self.retime(old, now)?;
        if let Some(stage) = &mut self.transition {
            stage.start = crate::persist::origin(stage.start, old, now);
        }
        self.text.retime(old, now);
        if ids.len() > self.current.len() {
            return Err("invalid shared node count".into());
        }
        if !Arc::ptr_eq(&self.current, &self.next) || !self.current.keys().eq(&ids) {
            for id in ids {
                let node = self
                    .current
                    .get(&id)
                    .ok_or("shared layer missing from CURRENT")?
                    .clone();
                *Arc::make_mut(&mut self.next)
                    .get_mut(&id)
                    .ok_or("shared layer missing from NEXT")? = node;
            }
        }
        self.invalidate();
        self.refresh(now);
        Ok(())
    }
    /// A deferred history seek can still create an image outside the tree.
    pub(crate) fn image_holds(&self) -> Option<BTreeSet<Arc<str>>> {
        if self
            .distinct_trees()
            .flat_map(Tree::values)
            .any(|layer| layer.pending_image.is_some())
        {
            return None;
        }
        Some(self.resources())
    }

    /// Restore must validate every image a retained draw can select, not just
    /// the current film sample. Store thumbnails are rebound by restore_sources.
    pub(crate) fn resources(&self) -> BTreeSet<Arc<str>> {
        let mut paths = BTreeSet::new();
        for layer in self.distinct_trees().flat_map(Tree::values) {
            if let Some(Source::Image(path)) = &layer.source {
                paths.insert(path.clone());
            }
            if let Some(film) = &layer.film {
                paths.extend(film.image_keys().cloned());
            }
            if let Some(slider) = &layer.slider {
                paths.insert(slider.thumb.clone());
            }
            paths.extend(layer.mask.iter().cloned());
            if let Some(textures) = &layer.shader_textures {
                paths.extend(textures.iter().map(|(_, path)| path.clone()));
            }
        }
        if let Some(transition) = &self.transition {
            paths.extend(transition.rule.iter().cloned());
            for draw in transition.previous.iter() {
                if let Source::Image(path) = &draw.source {
                    paths.insert(path.clone());
                }
                paths.extend(draw.mask.iter().cloned());
                if let Some(textures) = &draw.shader_textures {
                    paths.extend(textures.iter().map(|(_, path)| path.clone()));
                }
            }
        }
        paths
    }

    /// Section 26 stores shader IDs. Their definitions are registered by boot.
    pub(crate) fn inherit_shaders(&mut self, live: &Scene) {
        self.shaders.clone_from(&live.shaders);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn borrowed_ids_preserve_validation_normalization_and_empty_segments() {
        use std::borrow::Cow;
        for key in [
            "",
            ".",
            "01a_.7.-2147483648.2147483647",
            "0..-3.but.123.",
            "...",
        ] {
            assert!(matches!(canonical_view(key).unwrap(),Cow::Borrowed(v) if v==key));
        }
        for (src, expected) in [
            ("1.009.-0.z.0", "1.9.0.z.0"),
            ("00.-007.2..", "0.-7.2.."),
            (".010..a0..-0.", ".10..a0..0."),
            ("-00009", "-9"),
        ] {
            assert_eq!(canonical_view(src).unwrap(), expected);
        }
        for raw in [
            "1.+0",
            "-3abc",
            "2.2147483648",
            "..-2147483649",
            "0. 1",
            "a.b/#",
            "03.1.-",
        ] {
            assert!(canonical_view(raw).is_err());
        }
        assert!(canonical_view(&".".repeat(64)).is_err());
        assert!(canonical_view(&"X".repeat(768)).is_err());
    }
    #[test]
    fn transparent_surfaces_keep_input_order_and_clip_without_affecting_pixels() {
        let mut s = Scene::default();
        for id in ["1", "2.3", "2.4", "3", "4"] {
            let mut l = Layer::new(Source::Solid(1), 12, 12);
            l.draggable = true;
            if id == "4" {
                l.alpha = 0.;
            }
            s.insert(id.into(), l).unwrap();
        }
        let mut parent = Layer {
            alpha: 0.,
            left: 3.,
            ..Layer::default()
        };
        parent.crop = Some(Rect {
            x: 1.,
            y: 0.,
            width: 5.,
            height: 10.,
        });
        s.next_mutate("2", Arc::new(parent.clone()));
        s.flip();
        s.refresh(1);
        let visible = s.frame();
        assert_eq!(visible.len(), 2);
        assert_eq!(s.hits(&(), 4., 3.), ["4", "3", "2.4", "2.3", "1"]);
        assert_eq!(s.hits(&(), 9., 3.), ["4", "3", "1"]);
        parent.visible = false;
        s.next_mutate("2", Arc::new(parent.clone()));
        assert_eq!(s.hits(&(), 4., 3.), ["4", "3", "2.4", "2.3", "1"]);
        s.flip();
        s.refresh(2);
        assert_eq!(s.hits(&(), 4., 3.), ["4", "3", "1"]);
        s.remove("4").unwrap();
        parent.visible = true;
        parent.sx = 0.;
        s.next_mutate("2", Arc::new(parent));
        s.flip();
        s.refresh(3);
        assert_eq!(s.hits(&(), 4., 3.), ["3", "1"]);
        assert!(Arc::ptr_eq(&visible, &s.frame()));
    }

    #[test]
    fn transparent_thumbnail_uses_crop_and_texel_alpha_for_hits() {
        let mut s = Scene::default();
        let img = Arc::new(crate::Bitmap {
            width: 3,
            height: 1,
            rgba: Arc::from([0, 0, 0, 255, 0, 0, 0, 63, 0, 0, 0, 64]),
        });
        let mut node = Layer::new(Source::SavedImage("slot.png".into(), img), 3, 1);
        node.crop = Some(Rect {
            x: 1.,
            y: 0.,
            width: 2.,
            height: 1.,
        });
        node.draggable = true;
        node.alpha = 0.;
        node.threshold = 64;
        s.insert("7".into(), node.clone()).unwrap();
        s.flip();
        s.refresh(1);
        assert!(s.frame().is_empty());
        assert!(s.hits(&(), 0., 0.).is_empty());
        assert_eq!(s.hits(&(), 1., 0.), ["7"]);
        assert!(s.hits(&(), 2., 0.).is_empty());
        let rev = s.revision;
        node.threshold = 0;
        node.left = 10.;
        s.next_mutate("7", Arc::new(node));
        s.flip();
        s.refresh(2);
        assert!(s.hits(&(), 1., 0.).is_empty());
        assert_eq!(s.hits(&(), 10., 0.), ["7"]);
        assert_eq!(s.revision, rev);
        s.drag("7", 2., 0.);
        s.refresh(3);
        assert!(s.hits(&(), 10., 0.).is_empty());
        assert_eq!(s.hits(&(), 12., 0.), ["7"]);
    }

    #[test]
    fn fully_transparent_fill_is_hittable_only_without_a_pixel_threshold() {
        let mut s = Scene::default();
        let mut node = Layer::new(Source::Solid(0), 3, 1);
        node.source_alpha = 0.;
        node.draggable = true;
        for (tick, threshold, expected) in [(1, 0, true), (2, 1, false)] {
            node.threshold = threshold;
            s.insert("1".into(), node.clone()).unwrap();
            s.flip();
            s.refresh(tick);
            assert_eq!(!s.hits(&(), 0., 0.).is_empty(), expected);
        }
    }

    #[test]
    fn staged_order_and_visibility() {
        let mut s = Scene::default();
        s.insert("10".into(), Layer::new(Source::Solid(1), 1, 1))
            .unwrap();
        s.insert("02.3".into(), Layer::new(Source::Solid(2), 3, 4))
            .unwrap();
        s.refresh(1);
        assert!(s.frame().is_empty());
        s.flip();
        s.refresh(2);
        assert_eq!(s.frame()[0].id.as_ref(), "2.3");
        let first = s.frame();
        s.remove("2").unwrap();
        s.refresh(3);
        assert!(Arc::ptr_eq(&first, &s.frame()));
        s.flip();
        s.refresh(4);
        assert_eq!(s.frame().len(), 1);
        assert_eq!(first.len(), 2);
        assert!(Arc::ptr_eq(&first[1], &s.frame()[0]));
    }
    #[test]
    fn neighbouring_prefixes_survive_removal_and_replacement() {
        let mut s = Scene::default();
        for key in ["2.child", "2.child.10", "20", "2a", "3", "20.a"] {
            s.insert(key.into(), Layer::new(Source::Solid(1), 2, 2))
                .unwrap();
        }
        s.flip();
        s.refresh(1);
        let old = s.frame();
        s.remove("02").unwrap();
        s.flip();
        s.refresh(2);
        assert_eq!(s.frame().len(), 4);
        for d in s.frame().iter() {
            assert!(old.iter().any(|p| Arc::ptr_eq(p, d)));
        }
        s.insert("20".into(), Layer::new(Source::Solid(2), 2, 2))
            .unwrap();
        s.flip();
        s.refresh(3);
        assert_eq!(s.frame().len(), 3);
        assert!(s.frame().iter().any(|d| d.id.as_ref() == "2a"));
    }
    #[test]
    fn rotation_keeps_anchor() {
        let l = Layer {
            left: 4.,
            top: 9.,
            ax: 5.,
            ay: 3.,
            rotation: 90.,
            sx: 150.,
            ..Layer::default()
        };
        let m = l.matrix();
        let (x, y) = m.point(5., 3.);
        assert!((x - 9.).abs() < 1e-4 && (y - 12.).abs() < 1e-4);
        assert!((m.unproject(x, y).unwrap().0 - 5.).abs() < 1e-4);
    }
}
