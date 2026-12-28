// SPDX-License-Identifier: GPL-3.0-or-later
//! EGL is owned by the platform. This module owns names only while that
//! context is current. No device or GL resource is Send.
use crate::{image, session::Viewport};
use glow::{
    self as gl, HasContext, NativeBuffer as Buffer, NativeProgram as Program, NativeTexture as Tex,
    NativeUniformLocation as Loc,
};
use libloading::Library;
use selenis_runtime::{Bitmap, Blend, Rect, Result};
use std::{ffi::c_void, rc::Rc, thread::ThreadId};
// This context is private to this renderer. Resolve only the GLES calls
// used here and by glow during context discovery. Desktop-only lookups
// otherwise run on the first draw. Update this set when adding GL calls.
fn renderer_symbol(name: &std::ffi::CStr) -> bool {
    matches!(
        name.to_bytes(),
        b"glActiveTexture"
            | b"glAttachShader"
            | b"glBindAttribLocation"
            | b"glBindBuffer"
            | b"glBindFramebuffer"
            | b"glBindSampler"
            | b"glBindTexture"
            | b"glBindVertexArray"
            | b"glBindVertexArrayAPPLE"
            | b"glBindVertexArrayOES"
            | b"glBlendEquation"
            | b"glBlendFuncSeparate"
            | b"glBufferData"
            | b"glCheckFramebufferStatus"
            | b"glClear"
            | b"glClearColor"
            | b"glColorMask"
            | b"glCompileShader"
            | b"glCopyTexSubImage2D"
            | b"glCreateProgram"
            | b"glCreateShader"
            | b"glDeleteBuffers"
            | b"glDeleteFramebuffers"
            | b"glDeleteProgram"
            | b"glDeleteSamplers"
            | b"glDeleteShader"
            | b"glDeleteTextures"
            | b"glDisable"
            | b"glDisableVertexAttribArray"
            | b"glDrawArrays"
            | b"glEnable"
            | b"glEnableVertexAttribArray"
            | b"glFramebufferTexture2D"
            | b"glGenBuffers"
            | b"glGenFramebuffers"
            | b"glGenSamplers"
            | b"glGenTextures"
            | b"glGetActiveUniform"
            | b"glGetError"
            | b"glGetIntegerv"
            | b"glGetProgramInfoLog"
            | b"glGetProgramiv"
            | b"glGetShaderInfoLog"
            | b"glGetShaderiv"
            | b"glGetString"
            | b"glGetStringi"
            | b"glGetUniformLocation"
            | b"glLinkProgram"
            | b"glPixelStorei"
            | b"glReadPixels"
            | b"glSamplerParameteri"
            | b"glScissor"
            | b"glShaderSource"
            | b"glTexImage2D"
            | b"glTexSubImage2D"
            | b"glTexParameteri"
            | b"glUniform1f"
            | b"glUniform1fv"
            | b"glUniform1i"
            | b"glUniform1iv"
            | b"glUniform2f"
            | b"glUniform2fv"
            | b"glUniform2iv"
            | b"glUniform3fv"
            | b"glUniform3iv"
            | b"glUniform4f"
            | b"glUniform4fv"
            | b"glUniform4iv"
            | b"glUniformMatrix2fv"
            | b"glUniformMatrix3fv"
            | b"glUniformMatrix4fv"
            | b"glUseProgram"
            | b"glVertexAttribPointer"
            | b"glViewport"
    )
}

type Current = unsafe extern "C" fn() -> *mut c_void;
type GetProc = unsafe extern "C" fn(*const i8) -> *const c_void;

pub(super) struct Device {
    pub gl: gl::Context,
    context: usize,
    current: Current,
    owner: ThreadId,
    _libs: [Library; 2],
}
impl Device {
    /// # Safety
    /// A live EGL/GLES context must be current on the rendering thread.
    pub unsafe fn attach() -> Result<Rc<Self>> {
        #[cfg(target_os = "android")]
        let names = ["libEGL.so", "libGLESv2.so"];
        #[cfg(not(target_os = "android"))]
        let names = ["libEGL.so.1", "libGLESv2.so.2"];
        let egl = Library::new(names[0]).map_err(|e| e.to_string())?;
        let gles = Library::new(names[1]).map_err(|e| e.to_string())?;
        let current = *egl
            .get::<Current>(b"eglGetCurrentContext\0")
            .map_err(|e| e.to_string())?;
        let get = *egl
            .get::<GetProc>(b"eglGetProcAddress\0")
            .map_err(|e| e.to_string())?;
        let context = current() as usize;
        if context == 0 {
            return Err("missing EGL context".into());
        }
        let gl = gl::Context::from_loader_function_cstr(|name| {
            if !renderer_symbol(name) {
                return std::ptr::null();
            }
            gles.get::<*const c_void>(name.to_bytes_with_nul())
                .map(|s| *s)
                .unwrap_or_else(|_| get(name.as_ptr().cast()))
        });
        Ok(Rc::new(Self {
            gl,
            context,
            current,
            owner: std::thread::current().id(),
            _libs: [egl, gles],
        }))
    }
    pub fn current(&self) -> bool {
        self.owner == std::thread::current().id()
            && unsafe { (self.current)() as usize } == self.context
    }
    pub fn check(&self, site: &str) -> Result<()> {
        let e = unsafe { self.gl.get_error() };
        if e != gl::NO_ERROR {
            Err(format!("{site}: GL error {e:#06x}"))
        } else {
            Ok(())
        }
    }
    pub fn normalize(&self) {
        let g = &self.gl;
        unsafe {
            if g.version().major >= 3 {
                g.bind_vertex_array(None);
                g.disable(gl::RASTERIZER_DISCARD);
                g.bind_buffer(gl::PIXEL_UNPACK_BUFFER, None);
                g.bind_buffer(gl::PIXEL_PACK_BUFFER, None);
                for param in [
                    gl::UNPACK_ROW_LENGTH,
                    gl::UNPACK_SKIP_PIXELS,
                    gl::UNPACK_SKIP_ROWS,
                    gl::PACK_ROW_LENGTH,
                    gl::PACK_SKIP_PIXELS,
                    gl::PACK_SKIP_ROWS,
                ] {
                    g.pixel_store_i32(param, 0)
                }
                for i in 0..3 {
                    g.bind_sampler(i, None);
                }
            }
            g.pixel_store_i32(gl::UNPACK_ALIGNMENT, 1);
            g.pixel_store_i32(gl::PACK_ALIGNMENT, 1);
            for cap in [
                gl::CULL_FACE,
                gl::DITHER,
                gl::SCISSOR_TEST,
                gl::DEPTH_TEST,
                gl::STENCIL_TEST,
            ] {
                g.disable(cap)
            }
            g.color_mask(true, true, true, true);
            g.blend_equation(gl::FUNC_ADD);
        }
    }
}
pub(super) struct Texture {
    pub dev: Rc<Device>,
    pub raw: Tex,
    pub w: u32,
    pub h: u32,
}
impl Texture {
    pub fn new(dev: &Rc<Device>, w: u32, h: u32, data: Option<&[u8]>) -> Result<Self> {
        let size = image::length(w, h)?;
        if data.is_some_and(|s| s.len() != size) {
            return Err("texture size mismatch".into());
        }
        let g = &dev.gl;
        unsafe {
            let raw = g.create_texture()?;
            let this = Self {
                dev: dev.clone(),
                raw,
                w,
                h,
            };
            g.active_texture(gl::TEXTURE0);
            g.bind_texture(gl::TEXTURE_2D, Some(raw));
            for param in [gl::TEXTURE_MIN_FILTER, gl::TEXTURE_MAG_FILTER] {
                g.tex_parameter_i32(gl::TEXTURE_2D, param, gl::LINEAR as i32)
            }
            for param in [gl::TEXTURE_WRAP_S, gl::TEXTURE_WRAP_T] {
                g.tex_parameter_i32(gl::TEXTURE_2D, param, gl::CLAMP_TO_EDGE as i32)
            }
            g.tex_image_2d(
                gl::TEXTURE_2D,
                0,
                gl::RGBA as i32,
                w as i32,
                h as i32,
                0,
                gl::RGBA,
                gl::UNSIGNED_BYTE,
                gl::PixelUnpackData::Slice(data),
            );
            dev.check("allocate texture")?;
            Ok(this)
        }
    }
    pub fn replace(&mut self, image: &Bitmap) -> Result<()> {
        if (self.w, self.h) != (image.width, image.height)
            || image.rgba.len() != image::length(self.w, self.h)?
        {
            return Err("texture size mismatch".into());
        }
        let g = &self.dev.gl;
        // SAFETY: same current context, dimensions and RGBA8 storage as upload.
        unsafe {
            g.active_texture(gl::TEXTURE0);
            g.bind_texture(gl::TEXTURE_2D, Some(self.raw));
            g.tex_sub_image_2d(
                gl::TEXTURE_2D,
                0,
                0,
                0,
                self.w as i32,
                self.h as i32,
                gl::RGBA,
                gl::UNSIGNED_BYTE,
                gl::PixelUnpackData::Slice(Some(&image.rgba)),
            );
        }
        self.dev.check("refresh video texture")
    }
    pub fn upload(dev: &Rc<Device>, image: &Bitmap) -> Result<Self> {
        Self::new(dev, image.width, image.height, Some(&image.rgba))
    }
}
impl Drop for Texture {
    fn drop(&mut self) {
        if self.dev.current() {
            unsafe { self.dev.gl.delete_texture(self.raw) }
        }
    }
}
pub(super) unsafe fn clip(g: &gl::Context, bounds: Option<Rect>, height: u32) {
    if let Some(c) = bounds {
        let [l, t, r, b] = crate::paint::clip_edges(c);
        g.enable(gl::SCISSOR_TEST);
        g.scissor(
            l,
            (height as i32).saturating_sub(b),
            r.saturating_sub(l).max(0),
            b.saturating_sub(t).max(0),
        );
    } else {
        g.disable(gl::SCISSOR_TEST)
    }
}

struct Params {
    limits: Option<Loc>,
    premultiplied: Option<Loc>,
    linear: Option<Loc>,
    origin: Option<Loc>,
    rect: Option<Loc>,
    tint: Option<Loc>,
    image: Option<Loc>,
    flip: Option<Loc>,
    masked: Option<Loc>,
    range: Option<Loc>,
    negative: Option<Loc>,
    gray: Option<Loc>,
    blend: Option<Loc>,
    key: Option<Loc>,
    transition: Option<Loc>,
    opacity: Option<Loc>,
}
pub(super) struct Shader {
    dev: Rc<Device>,
    program: Program,
    buffer: Buffer,
    u: Params,
}
pub(super) struct Quad {
    pub xy: [(f32, f32); 3],
    pub uv: Rect,
    pub image: Option<Tex>,
    pub flipped: bool,
    pub limits: Option<[f32; 4]>,
    pub premultiplied: bool,
    pub transparent_target: bool,
    pub tint: [f32; 4],
    pub negative: bool,
    pub gray: bool,
    pub blend: Blend,
    pub clip: Option<Rect>,
    pub mask: Option<Tex>,
    pub range: [f32; 2],
    pub from: Option<Tex>,
    pub opacity: f32,
}
impl Quad {
    pub fn screen(t: Tex, flipped: bool) -> Self {
        Self {
            xy: [(-1., 1.), (-1., -1.), (1., 1.)],
            uv: Rect {
                x: 0.,
                y: 0.,
                width: 1.,
                height: 1.,
            },
            image: Some(t),
            flipped,
            limits: None,
            premultiplied: false,
            transparent_target: false,
            tint: [1.; 4],
            negative: false,
            gray: false,
            blend: Blend::Normal,
            clip: None,
            mask: None,
            range: [0.; 2],
            from: None,
            opacity: 1.,
        }
    }
}
impl Shader {
    pub fn new(dev: Rc<Device>) -> Result<Self> {
        let g = &dev.gl;
        unsafe {
            let program = g.create_program()?;
            let build = || -> Result<Buffer> {
                for (kind, source) in [
                    (gl::VERTEX_SHADER, include_str!("quad.vert")),
                    (gl::FRAGMENT_SHADER, include_str!("quad.frag")),
                ] {
                    let shader = g.create_shader(kind)?;
                    g.shader_source(shader, source);
                    g.compile_shader(shader);
                    if !g.get_shader_compile_status(shader) {
                        let reason = g.get_shader_info_log(shader);
                        g.delete_shader(shader);
                        return Err(format!("scene shader: {reason}"));
                    }
                    g.attach_shader(program, shader);
                    g.delete_shader(shader);
                }
                g.bind_attrib_location(program, 0, "corner");
                g.link_program(program);
                if !g.get_program_link_status(program) {
                    return Err(g.get_program_info_log(program));
                }
                g.create_buffer()
            };
            let buffer = match build() {
                Ok(b) => b,
                Err(e) => {
                    g.delete_program(program);
                    return Err(e);
                }
            };
            g.bind_buffer(gl::ARRAY_BUFFER, Some(buffer));
            g.buffer_data_u8_slice(gl::ARRAY_BUFFER, &[0, 0, 0, 1, 1, 0, 1, 1], gl::STATIC_DRAW);
            g.use_program(Some(program));
            let u = |k: &str| g.get_uniform_location(program, k);
            for (i, k) in ["image", "maskImage", "previous"].into_iter().enumerate() {
                g.uniform_1_i32(u(k).as_ref(), i as i32)
            }
            let params = Params {
                limits: u("sampleLimits"),
                premultiplied: u("premultiplied"),
                linear: u("linear"),
                origin: u("origin"),
                rect: u("uvRect"),
                tint: u("tint"),
                image: u("isTextured"),
                flip: u("flipY"),
                masked: u("masked"),
                range: u("maskRange"),
                negative: u("invert"),
                gray: u("grey"),
                blend: u("blend"),
                key: u("colorKey"),
                transition: u("transition"),
                opacity: u("opacity"),
            };
            let this = Self {
                dev,
                program,
                buffer,
                u: params,
            };
            this.dev.check("scene setup")?;
            Ok(this)
        }
    }
    pub fn begin(&self, blend: bool) {
        self.dev.normalize();
        let g = &self.dev.gl;
        unsafe {
            g.use_program(Some(self.program));
            g.bind_buffer(gl::ARRAY_BUFFER, Some(self.buffer));
            g.enable_vertex_attrib_array(0);
            g.disable_vertex_attrib_array(1);
            g.disable_vertex_attrib_array(2);
            g.vertex_attrib_pointer_f32(0, 2, gl::UNSIGNED_BYTE, false, 2, 0);
            if blend {
                g.enable(gl::BLEND)
            } else {
                g.disable(gl::BLEND)
            }
        }
    }
    pub fn screen(&self, v: Viewport, quad: &Quad) {
        let g = &self.dev.gl;
        self.begin(false);
        unsafe {
            g.bind_framebuffer(gl::FRAMEBUFFER, None);
            g.clear_color(0., 0., 0., 1.);
            g.clear(gl::COLOR_BUFFER_BIT);
            g.viewport(v.left, v.screen[1] - v.top - v.height, v.width, v.height);
        }
        // A scene is already composited. The final window is opaque even
        // when a custom pass preserved low alpha for later stage samplers.
        self.draw_mode(quad, v.height as u32, Some(5));
    }
    pub fn unpremultiply(&self, source: Tex, height: u32) {
        let mut quad = Quad::screen(source, true);
        quad.premultiplied = true;
        self.draw_mode(&quad, height, Some(6));
    }
    pub fn draw(&self, q: &Quad, height: u32) {
        self.draw_mode(q, height, None);
    }
    fn draw_mode(&self, q: &Quad, height: u32, copy: Option<i32>) {
        let g = &self.dev.gl;
        let p = &self.u;
        unsafe {
            let [(x, y), (bx, by), (cx, cy)] = q.xy;
            g.uniform_2_f32(p.origin.as_ref(), x, y);
            g.uniform_4_f32(p.linear.as_ref(), cx - x, cy - y, bx - x, by - y);
            g.uniform_4_f32(p.rect.as_ref(), q.uv.x, q.uv.y, q.uv.width, q.uv.height);
            g.uniform_4_f32_slice(p.tint.as_ref(), &q.tint);
            g.uniform_1_i32(p.image.as_ref(), q.image.is_some() as i32);
            g.uniform_1_i32(p.flip.as_ref(), q.flipped as i32);
            g.uniform_1_i32(p.premultiplied.as_ref(), q.premultiplied as i32);
            let limits = q.limits.unwrap_or([0., 0., 1., 1.]);
            g.uniform_4_f32_slice(p.limits.as_ref(), &limits);
            g.uniform_1_i32(p.masked.as_ref(), q.mask.is_some() as i32);
            g.uniform_2_f32(p.range.as_ref(), q.range[0], q.range[1]);
            g.uniform_1_i32(p.negative.as_ref(), q.negative as i32);
            g.uniform_1_i32(p.gray.as_ref(), q.gray as i32);
            g.uniform_1_i32(p.transition.as_ref(), q.from.is_some() as i32);
            g.uniform_1_f32(p.opacity.as_ref(), q.opacity);
            let (mode, src, dst) = match q.blend {
                Blend::Normal => (0, gl::ONE, gl::ONE_MINUS_SRC_ALPHA),
                Blend::Add => (1, gl::ONE, gl::ONE),
                Blend::Multiply => (2, gl::DST_COLOR, gl::ZERO),
                Blend::Screen => (4, gl::ONE, gl::ONE_MINUS_SRC_COLOR),
                Blend::ColorKey(c) => {
                    g.uniform_3_f32_slice(p.key.as_ref(), &crate::paint::rgb(c));
                    (3, gl::ONE, gl::ONE_MINUS_SRC_ALPHA)
                }
            };
            if q.transparent_target {
                g.blend_func_separate(src, dst, gl::ONE, gl::ONE_MINUS_SRC_ALPHA);
            } else {
                g.blend_func_separate(src, dst, gl::ZERO, gl::ONE);
            }
            g.uniform_1_i32(p.blend.as_ref(), copy.unwrap_or(mode));
            clip(g, q.clip, height);
            for (i, id) in [q.image, q.mask, q.from].into_iter().enumerate() {
                g.active_texture(gl::TEXTURE0 + i as u32);
                g.bind_texture(gl::TEXTURE_2D, id)
            }
            g.draw_arrays(gl::TRIANGLE_STRIP, 0, 4);
        }
    }
}
impl Drop for Shader {
    fn drop(&mut self) {
        if self.dev.current() {
            unsafe {
                self.dev.gl.delete_buffer(self.buffer);
                self.dev.gl.delete_program(self.program)
            }
        }
    }
}
