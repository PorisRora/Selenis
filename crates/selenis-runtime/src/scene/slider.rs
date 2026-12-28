// SPDX-License-Identifier: GPL-3.0-or-later
use super::{canonical, image::find_image, Layer, Projection, Scene};
use crate::{vm::Core, Affine, Draw, Rect, Result, Source, Tag};
use serde::{Deserialize, Serialize};
use std::sync::Arc;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub(super) struct Slider {
    pub(super) thumb: Arc<str>,
    w: f32,
    h: f32,
    horizontal: bool,
    travel: f32,
    span: i32,
    offset: f32,
    variable: String,
    last: Option<f32>,
}
impl Slider {
    pub(super) fn draw(&self, layer: &Layer, id: &str, projected: Projection) -> Option<Arc<Draw>> {
        let mut draw = layer.draw(id, &projected)?;
        let d = Arc::make_mut(&mut draw);
        d.source = Source::Image(self.thumb.clone());
        d.crop = None;
        d.bounds = Rect {
            width: self.w,
            height: self.h,
            ..Rect::default()
        };
        let offset = if self.horizontal {
            (self.offset, 0.)
        } else {
            (0., self.offset)
        };
        d.transform = d.transform.compose(Affine {
            tx: offset.0,
            ty: offset.1,
            ..Affine::default()
        });
        Some(draw)
    }
}

pub(super) fn create(c: &mut Core, t: &Tag) -> Result<()> {
    let id = canonical(t.field("id"))?;
    let horizontal = t.has("width");
    if !horizontal && !t.has("height") {
        return Err("slider needs an axis".into());
    }
    let variable = t.field("var_name").to_owned();
    if !crate::expression::name_ok(&variable) {
        return Err("invalid slider variable".into());
    }
    let min = t.num("var_min", 0);
    let span = t
        .num("var_max", 0)
        .checked_sub(min)
        .filter(|n| *n > 0)
        .ok_or("invalid slider range")?;
    let bg = find_image(c, t.field("background_path"))?.ok_or("missing slider image")?;
    let controller = find_image(c, t.field("controller_path"))?.ok_or("missing thumb image")?;
    let (width, height, background) = (bg.width, bg.height, bg.path);
    let (w, h, thumb) = (controller.width, controller.height, controller.path);
    let travel = if horizontal {
        width as f32 - w as f32
    } else {
        height as f32 - h as f32
    };
    if travel <= 0. {
        return Err("slider thumb exceeds travel".into());
    }
    let value = c
        .game
        .vars
        .main
        .get(&variable)
        .map(|v| v.int())
        .transpose()?
        .unwrap_or(0);
    let delta = value
        .checked_sub(min)
        .ok_or("slider offset outside range")?;
    let mut layer = Layer::new(Source::Image(background.into()), width, height);
    layer.left = t.float("x", 0.)?;
    layer.top = t.float("y", 0.)?;
    layer.slider = Some(Slider {
        thumb: thumb.into(),
        w: w as f32,
        h: h as f32,
        horizontal,
        travel,
        span,
        offset: travel * delta as f32 / span as f32,
        variable: variable.clone(),
        last: None,
    });
    c.game.scene.insert(id, layer)?;
    c.game.vars.main.entry(variable).or_insert_with(|| 0.into());
    Ok(())
}
impl Scene {
    pub(crate) fn slider_at(&self, x: f32, y: f32) -> Option<String> {
        for draw in self.published.iter().rev() {
            if draw.opacity <= 0. || draw.clip.is_some_and(|r| !r.contains(x, y)) {
                continue;
            }
            let Some(layer) = self.current.get(&*draw.id) else {
                continue;
            };
            let Some(slider) = &layer.slider else {
                continue;
            };
            let Some(Source::Image(bg)) = &layer.source else {
                continue;
            };
            if !matches!(&draw.source,Source::Image(path) if path==bg) {
                continue;
            }
            let Some((px, py)) = draw.transform.unproject(x, y) else {
                continue;
            };
            let (px, py) = if slider.horizontal {
                (px - slider.w / 2., py)
            } else {
                (px, py - slider.h / 2.)
            };
            if draw.bounds.contains(px, py) {
                return Some(draw.id.to_string());
            }
        }
        None
    }
    pub(crate) fn update_slider(&mut self, id: &str, x: f32, y: f32) -> Option<(String, i32)> {
        let drawn = self.published.iter().find(|d| d.id.as_ref() == id)?;
        let (px, py) = drawn.transform.unproject(x, y)?;
        let mut node = self.current.get(id)?.as_ref().clone();
        let slider = node.slider.as_mut()?;
        let sample = if slider.horizontal {
            px - slider.w / 2.
        } else {
            py - slider.h / 2.
        };
        if !sample.is_finite() || slider.last == Some(sample) || slider.travel <= 0. {
            return None;
        }
        slider.offset = sample.clamp(0., slider.travel);
        slider.last = Some(sample);
        // The observed controller reports a delta from the minimum.
        let value = ((slider.offset * slider.span as f32) / slider.travel) as i32;
        let key = slider.variable.clone();
        self.replace_live(id, Arc::new(node));
        Some((key, value))
    }
}
