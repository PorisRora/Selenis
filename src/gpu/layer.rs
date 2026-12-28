// SPDX-License-Identifier: GPL-3.0-or-later
//! Runtime resource fragment programs. The table is local to an EGL owner.
//! Bind all reflected inputs each draw, including absent samplers and masks.
use super::{
    device::{Device, Quad, Texture},
    hlsl,
};
use crate::{
    host::EngineHost,
    paint::{Item, SourceData},
    runtime::{Blend, Draw, Host, Result},
};
use glow::{
    self as gl, HasContext, NativeProgram as Program, NativeTexture as Tex,
    NativeUniformLocation as Loc,
};
use std::{collections::HashMap, rc::Rc, sync::Arc};
enum Kind {
    Float(u32),
    Int(u32),
    Matrix(u32),
    Image(i32),
}
struct Variable {
    location: Loc,
    kind: Kind,
    name: String,
    n: usize,
    point: bool,
}
struct Pass {
    dev: Rc<Device>,
    program: Program,
    params: Vec<Variable>,
    background: bool,
    composite: hlsl::Composite,
}
impl Drop for Pass {
    fn drop(&mut self) {
        if self.dev.current() {
            unsafe { self.dev.gl.delete_program(self.program) }
        }
    }
}
impl Pass {
    fn new(dev: &Rc<Device>, src: &str, translated: Option<&hlsl::Translation>) -> Result<Self> {
        let g = &dev.gl;
        let program = unsafe { g.create_program()? };
        let mut result = Self {
            dev: dev.clone(),
            program,
            params: vec![],
            background: false,
            composite: translated.map_or(hlsl::Composite::Layer, |p| p.composite),
        };
        unsafe {
            for (typ, source) in [
                (gl::VERTEX_SHADER, include_str!("layer.vert")),
                (gl::FRAGMENT_SHADER, src),
            ] {
                let shader = g.create_shader(typ)?;
                g.shader_source(shader, source);
                g.compile_shader(shader);
                if !g.get_shader_compile_status(shader) {
                    let message = g.get_shader_info_log(shader);
                    g.delete_shader(shader);
                    return Err(format!("fragment compilation: {message}"));
                }
                g.attach_shader(program, shader);
                g.delete_shader(shader);
            }
            g.bind_attrib_location(program, 0, "corner");
            g.link_program(program);
            if !g.get_program_link_status(program) {
                return Err(g.get_program_info_log(program));
            }
            let count = g.get_active_uniforms(program);
            if count > 256 {
                return Err("shader uniform budget".into());
            }
            let limit = g.get_parameter_i32(gl::MAX_TEXTURE_IMAGE_UNITS).min(11);
            let mut unit = 3;
            for i in 0..count {
                let u = g
                    .get_active_uniform(program, i)
                    .ok_or("cannot reflect fragment")?;
                let name = u.name.trim_end_matches("[0]").to_owned();
                let Some(location) = g.get_uniform_location(program, &u.name) else {
                    continue;
                };
                let mut point = false;
                let kind = match u.utype {
                    gl::SAMPLER_2D if u.size == 1 => {
                        let n = match name.as_str() {
                            "textureBack" => {
                                result.background = true;
                                0
                            }
                            "textureFore" => 1,
                            "textureMask" => 2,
                            _ => {
                                if unit >= limit {
                                    return Err("layer sampler budget".into());
                                }
                                unit += 1;
                                unit - 1
                            }
                        };
                        if let Some(pass) = translated {
                            point = pass.point_filter(&name)?;
                        }
                        Kind::Image(n)
                    }
                    gl::FLOAT => Kind::Float(1),
                    gl::FLOAT_VEC2 => Kind::Float(2),
                    gl::FLOAT_VEC3 => Kind::Float(3),
                    gl::FLOAT_VEC4 => Kind::Float(4),
                    gl::BOOL | gl::INT => Kind::Int(1),
                    gl::INT_VEC2 | gl::BOOL_VEC2 => Kind::Int(2),
                    gl::INT_VEC3 | gl::BOOL_VEC3 => Kind::Int(3),
                    gl::INT_VEC4 | gl::BOOL_VEC4 => Kind::Int(4),
                    gl::FLOAT_MAT2 => Kind::Matrix(2),
                    gl::FLOAT_MAT3 => Kind::Matrix(3),
                    gl::FLOAT_MAT4 => Kind::Matrix(4),
                    _ => return Err("unsupported shader uniform".into()),
                };
                let width = match kind {
                    Kind::Float(k) | Kind::Int(k) => k,
                    Kind::Matrix(k) => k * k,
                    Kind::Image(_) => 1,
                };
                let n = u.size as usize * width as usize;
                if n == 0 || n > 256 {
                    return Err("layer uniform size".into());
                }
                result.params.push(Variable {
                    location,
                    kind,
                    name,
                    n,
                    point,
                });
            }
        }
        Ok(result)
    }
}

struct PointSampler {
    dev: Rc<Device>,
    raw: gl::Sampler,
}
impl PointSampler {
    fn new(dev: &Rc<Device>) -> Result<Self> {
        let g = &dev.gl;
        unsafe {
            let raw = g.create_sampler()?;
            let sampler = Self {
                dev: dev.clone(),
                raw,
            };
            for param in [gl::TEXTURE_MIN_FILTER, gl::TEXTURE_MAG_FILTER] {
                g.sampler_parameter_i32(raw, param, gl::NEAREST as i32);
            }
            for param in [gl::TEXTURE_WRAP_S, gl::TEXTURE_WRAP_T] {
                g.sampler_parameter_i32(raw, param, gl::CLAMP_TO_EDGE as i32);
            }
            dev.check("layer point sampler")?;
            Ok(sampler)
        }
    }
}
impl Drop for PointSampler {
    fn drop(&mut self) {
        if self.dev.current() {
            unsafe { self.dev.gl.delete_sampler(self.raw) };
        }
    }
}

#[derive(Default)]
pub(super) struct Layers {
    programs: HashMap<Arc<str>, Option<Pass>>,
    sampler: Option<PointSampler>,
    white: Option<Texture>,
    back: Option<Texture>,
    bytes: usize,
}
/// Some shader resources are ASCII programs with non-UTF8 comments. Only
/// blank high bytes inside comments. Never substitute identifiers or literals.
fn shader_text(bytes: &mut [u8]) -> Result<&str> {
    if bytes.contains(&0) {
        return Err("embedded NUL in layer source".into());
    }
    let offset = if bytes.starts_with(b"\xef\xbb\xbf") {
        3
    } else {
        0
    };
    let src = &mut bytes[offset..];
    if !src.is_ascii() {
        #[derive(Clone, Copy)]
        enum State {
            Code,
            Line,
            Block,
            Quoted(u8),
        }
        let mut state = State::Code;
        let mut i = 0;
        while i < src.len() {
            let c = src[i];
            let next = src.get(i + 1).copied();
            match state {
                State::Code => {
                    if c == b'/' && next == Some(b'/') {
                        state = State::Line;
                        i += 1;
                    } else if c == b'/' && next == Some(b'*') {
                        state = State::Block;
                        i += 1;
                    } else if matches!(c, b'"' | b'\'') {
                        state = State::Quoted(c)
                    }
                }
                State::Quoted(q) => {
                    if c == b'\\' {
                        i += 1;
                    } else if c == q {
                        state = State::Code;
                    }
                }
                State::Block if c == b'*' && next == Some(b'/') => {
                    state = State::Code;
                    i += 1;
                }
                State::Line if c == b'\n' || c == b'\r' => state = State::Code,
                State::Line | State::Block => {
                    if !c.is_ascii() {
                        src[i] = b' ';
                    }
                }
            }
            i += 1;
        }
    }
    std::str::from_utf8(src).map_err(|_| "fragment encoding".into())
}
/// A few desktop shader compilers allow scalar zero to clear a vector.
/// Retry only after the original failed and only for an unambiguous local
/// vector in the same straight-line block. Do not infer other conversions.
fn explicit_vector_zero(src: &str) -> Option<String> {
    let mut declared = HashMap::new();
    let mut edits = Vec::new();
    let mut at = 0;
    let mut block = false;
    for line in src.split_inclusive('\n') {
        let code = line.split_once("//").map_or(line, |v| v.0);
        if block || code.contains("/*") {
            block = !code.contains("*/");
            declared.clear();
        } else if code.contains(['{', '}', '#']) {
            declared.clear();
        } else if let Some((lhs, rhs)) = code.split_once('=') {
            let mut tokens = lhs.split_ascii_whitespace();
            match (tokens.next(), tokens.next(), tokens.next()) {
                (Some(ty @ ("vec2" | "vec3" | "vec4")), Some(name), None)
                    if name
                        .as_bytes()
                        .first()
                        .is_some_and(|c| c.is_ascii_alphabetic() || *c == b'_')
                        && name.bytes().all(|c| c.is_ascii_alphanumeric() || c == b'_') =>
                {
                    declared.insert(name, ty);
                }
                (Some(name), None, None) => {
                    let value = rhs.trim().strip_suffix(';').map(str::trim);
                    if let (Some(&ty), Some(zero @ ("0.0" | "0." | ".0"))) =
                        (declared.get(name), value)
                    {
                        let pos = at + lhs.len() + 1 + rhs.len() - rhs.trim_start().len();
                        edits.push((pos, zero.len(), ty));
                    }
                }
                _ => {}
            }
        }
        at += line.len();
    }
    if edits.is_empty() {
        return None;
    }
    let mut out = String::with_capacity(src.len() + edits.len() * 6);
    let mut start = 0;
    for (pos, len, ty) in edits {
        out.push_str(&src[start..pos]);
        out.push_str(ty);
        out.push_str("(0.0)");
        start = pos + len;
    }
    out.push_str(&src[start..]);
    Some(out)
}
impl Layers {
    fn load(&mut self, dev: &Rc<Device>, host: &EngineHost, name: &Arc<str>) -> Result<()> {
        if self.programs.contains_key(name) {
            return Ok(());
        }
        if self.programs.len() >= 256 {
            return Err("too many layer programs".into());
        }
        let mut data = host
            .resources
            .read_bounded(name, 256 << 10)
            .map_err(|e| e.to_string())?
            .ok_or("missing layer shader")?;
        if self.bytes + data.len() > 8 << 20 {
            return Err("layer program source limit".into());
        }
        self.bytes += data.len();
        let mut compile = || -> Result<Pass> {
            let src = shader_text(&mut data)?;
            if name.to_ascii_lowercase().ends_with(".hlsl") {
                let out = hlsl::translate(src)?;
                Pass::new(dev, &out.fragment, Some(&out))
            } else {
                Pass::new(dev, src, None).or_else(|initial| {
                    if !initial.starts_with("fragment compilation:") {
                        return Err(initial);
                    }
                    let fixed = explicit_vector_zero(src).ok_or(initial)?;
                    let pass = Pass::new(dev, &fixed, None)?;
                    host.log(0, &format!("explicit vector zero in {name}"));
                    Ok(pass)
                })
            }
        };
        let pass = match compile() {
            Ok(p) => Some(p),
            Err(e) => {
                host.log(1, &format!("layer program {name} unavailable: {e}"));
                None
            }
        };
        self.programs.insert(name.clone(), pass);
        Ok(())
    }
    /// On ES3 a sampler belongs to its unit. On ES2 the filter belongs to
    /// the shared texture, so split only aliases that request both filters.
    /// Slots 0 and 1 are foreground and mask, followed by script textures.
    pub fn prepare(
        &mut self,
        dev: &Rc<Device>,
        host: &EngineHost,
        item: &Item,
    ) -> Result<[bool; 10]> {
        let d = &item.cmd;
        let mut split = [false; 10];
        let Some(name) = &d.shader else {
            return Ok(split);
        };
        self.load(dev, host, name)?;
        let Some(pass) = self.programs.get(name).and_then(Option::as_ref) else {
            return Ok(split);
        };
        if !pass.params.iter().any(|p| p.point) {
            return Ok(split);
        }
        if dev.gl.version().major >= 3 {
            if self.sampler.is_none() {
                self.sampler = Some(PointSampler::new(dev)?);
            }
            return Ok(split);
        }
        let mut modes = [None; 10];
        for param in &pass.params {
            let slot = match param.kind {
                Kind::Image(1) => Some(0),
                Kind::Image(2) => Some(1),
                Kind::Image(n) if n >= 3 => d
                    .shader_textures
                    .as_deref()
                    .and_then(|entries| entries.iter().rposition(|(k, _)| *k == param.name))
                    .map(|i| i + 2),
                _ => None,
            };
            if let Some(index) = slot {
                modes[index] = Some(param.point);
            }
        }
        let mut inputs = [None; 10];
        if let SourceData::Bitmap(image) = &item.data {
            inputs[0] = Some(image);
        }
        inputs[1] = item.mask.as_ref();
        if let Some(images) = item.samplers.as_deref() {
            for (slot, image) in inputs[2..].iter_mut().zip(images) {
                *slot = Some(image);
            }
        }
        for (i, input) in inputs.iter().enumerate() {
            if let Some(image) = input.filter(|_| modes[i] == Some(true)) {
                split[i] = inputs.iter().zip(modes).any(|(candidate, mode)| {
                    mode == Some(false) && candidate.is_some_and(|p| Arc::ptr_eq(p, image))
                });
            }
        }
        Ok(split)
    }
    pub fn draw(
        &mut self,
        dev: &Rc<Device>,
        d: &Draw,
        q: &Quad,
        textures: &[Option<Tex>; 8],
        [w, h]: [u32; 2],
    ) -> Result<bool> {
        let Some(name) = &d.shader else {
            return Ok(false);
        };
        let Some(pass) = self.programs.get(name).and_then(Option::as_ref) else {
            return Ok(false);
        };
        if self.white.is_none() {
            self.white = Some(Texture::new(dev, 1, 1, Some(&[255; 4]))?)
        }
        let white = self.white.as_ref().unwrap().raw;
        let g = &dev.gl;
        unsafe {
            if pass.background {
                if self.back.as_ref().is_none_or(|b| b.w != w || b.h != h) {
                    self.back = Some(Texture::new(dev, w, h, None)?)
                }
                g.active_texture(gl::TEXTURE0);
                g.bind_texture(gl::TEXTURE_2D, self.back.as_ref().map(|t| t.raw));
                g.copy_tex_sub_image_2d(gl::TEXTURE_2D, 0, 0, 0, 0, 0, w as i32, h as i32);
            }
            g.use_program(Some(pass.program));
            let [(x, y), (bx, by), (cx, cy)] = q.xy;
            let mut restore = [None; 11];
            let mut count = 0;
            for p in &pass.params {
                let at = Some(&p.location);
                if let Kind::Image(n) = p.kind {
                    let image = match n {
                        0 => self.back.as_ref().map(|t| t.raw),
                        1 => q.image,
                        2 => q.mask,
                        _ => d
                            .shader_textures
                            .as_deref()
                            .unwrap_or(&[])
                            .iter()
                            .zip(textures)
                            .rev()
                            .find(|((key, _), _)| *key == p.name)
                            .and_then(|(_, tex)| *tex),
                    }
                    .unwrap_or(white);
                    g.active_texture(gl::TEXTURE0 + n as u32);
                    g.bind_texture(gl::TEXTURE_2D, Some(image));
                    if p.point {
                        if let Some(sampler) = &self.sampler {
                            g.bind_sampler(n as u32, Some(sampler.raw));
                        } else {
                            for a in [gl::TEXTURE_MIN_FILTER, gl::TEXTURE_MAG_FILTER] {
                                g.tex_parameter_i32(gl::TEXTURE_2D, a, gl::NEAREST as i32)
                            }
                        }
                        restore[count] = Some((n as u32, image));
                        count += 1;
                    }
                    g.uniform_1_i32(at, n);
                    continue;
                }
                let values: &[f32] = match p.name.as_str() {
                    "selenisOrigin" => &[x, y],
                    "selenisQuad" => &[cx - x, cy - y, bx - x, by - y],
                    "selenisRect" => &[q.uv.x, q.uv.y, q.uv.width, q.uv.height],
                    "selenisFlip" => &[if q.flipped { 1. } else { 0. }],
                    "alpha" => &q.tint[3..],
                    "colorMultiply" => &q.tint[..3],
                    "maskTransitionStep" => &[if q.mask.is_some() { q.range[0] } else { 1. }],
                    "maskTransitionVague" => &[if q.mask.is_some() {
                        q.range[1].max(0.)
                    } else {
                        0.
                    }],
                    key => d
                        .shader_parameters
                        .as_deref()
                        .and_then(|values| {
                            values
                                .iter()
                                .rev()
                                .find(|(k, _)| k == key)
                                .map(|(_, v)| v.as_slice())
                        })
                        .unwrap_or_default(),
                };
                let mut tmp = [0.; 256];
                let n = p.n.min(values.len());
                tmp[..n].copy_from_slice(&values[..n]);
                let f = &tmp[..p.n];
                match p.kind {
                    Kind::Float(1) => g.uniform_1_f32_slice(at, f),
                    Kind::Float(2) => g.uniform_2_f32_slice(at, f),
                    Kind::Float(3) => g.uniform_3_f32_slice(at, f),
                    Kind::Float(4) => g.uniform_4_f32_slice(at, f),
                    Kind::Matrix(2) => g.uniform_matrix_2_f32_slice(at, false, f),
                    Kind::Matrix(3) => g.uniform_matrix_3_f32_slice(at, false, f),
                    Kind::Matrix(4) => g.uniform_matrix_4_f32_slice(at, false, f),
                    Kind::Int(components) => {
                        let mut a = [0i32; 256];
                        for (d, x) in a.iter_mut().zip(f) {
                            *d = *x as i32
                        }
                        let v = &a[..p.n];
                        match components {
                            1 => g.uniform_1_i32_slice(at, v),
                            2 => g.uniform_2_i32_slice(at, v),
                            3 => g.uniform_3_i32_slice(at, v),
                            _ => g.uniform_4_i32_slice(at, v),
                        }
                    }
                    _ => unreachable!(),
                }
            }
            let (a, b) = match q.blend {
                Blend::Add => (gl::SRC_ALPHA, gl::ONE),
                Blend::Multiply => (gl::ZERO, gl::SRC_COLOR),
                Blend::Screen => (gl::ONE_MINUS_DST_COLOR, gl::ONE),
                _ => (gl::SRC_ALPHA, gl::ONE_MINUS_SRC_ALPHA),
            };
            if q.transparent_target {
                g.blend_func_separate(a, b, gl::ONE, gl::ONE_MINUS_SRC_ALPHA);
            } else {
                g.blend_func_separate(a, b, gl::ZERO, gl::ONE);
            }
            super::device::clip(g, q.clip, h);
            // overlay() enters with blending enabled. A replace pass has
            // already computed the destination RGBA, including its alpha.
            let replace = pass.composite == hlsl::Composite::Replace;
            if replace {
                if q.transparent_target {
                    // A transparent group retains an associated-alpha buffer.
                    g.blend_func_separate(gl::SRC_ALPHA, gl::ZERO, gl::ONE, gl::ZERO);
                } else {
                    g.disable(gl::BLEND);
                }
            }
            g.draw_arrays(gl::TRIANGLE_STRIP, 0, 4);
            if replace && !q.transparent_target {
                g.enable(gl::BLEND);
            }
            for (unit, image) in restore.into_iter().flatten() {
                if self.sampler.is_some() {
                    g.bind_sampler(unit, None);
                } else {
                    g.bind_texture(gl::TEXTURE_2D, Some(image));
                    for a in [gl::TEXTURE_MIN_FILTER, gl::TEXTURE_MAG_FILTER] {
                        g.tex_parameter_i32(gl::TEXTURE_2D, a, gl::LINEAR as i32)
                    }
                }
            }
        }
        Ok(true)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn only_rewrite_local_zero_not_scalars_or_other_blocks() {
        let src = "vec4 v = vec4(1.);\n v = 0.0; // clear\nfloat s=1.;\ns = 0.0;\n}\nv = 0.0;\n";
        assert_eq!(
            explicit_vector_zero(src).unwrap(),
            src.replacen(" v = 0.0;", " v = vec4(0.0);", 1)
        );
        assert_eq!(explicit_vector_zero("vec2 v=vec2(1.);\nv=1.0;"), None);
        assert_eq!(explicit_vector_zero("// vec4 v = vec4(1.);\nv=0.0;"), None);
    }
    #[test]
    fn shader_comments_do_not_change_the_language_or_line_numbers() {
        assert_eq!(
            shader_text(&mut b"\xef\xbb\xbf// \x82\xa0\r\nx/*\x81\x90*/\n".to_vec()).unwrap(),
            "//   \r\nx/*  */\n"
        );
        assert!(shader_text(&mut b"//ok\n\x80".to_vec()).is_err());
        assert!(shader_text(&mut b"\"//\x81\"".to_vec()).is_err());
        assert!(shader_text(&mut b"//\0\n".to_vec()).is_err());
    }
}
