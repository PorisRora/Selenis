// SPDX-License-Identifier: GPL-3.0-or-later
//! Borrow the Activity's Surface. All acquired window, EGL and GL objects
//! stay on the render thread. The Surface may be replaced independently.
use crate::{
    gpu::Renderer,
    host::EngineHost,
    runtime::{Frame, Result},
    session::Viewport,
};
use jni::{objects::JObject, JNIEnv};
use std::{ffi::c_void, ptr::null_mut, rc::Rc};

type Ptr = *mut c_void;
const END: i32 = 0x3038;
use crate::surface_policy::{can_recover, BAD_WINDOW, CONTEXT_LOST};
enum AttachError {
    Egl(i32),
    Other(String),
}
#[link(name = "android")]
unsafe extern "C" {
    fn ANativeWindow_fromSurface(env: *mut jni::sys::JNIEnv, surface: jni::sys::jobject) -> Ptr;
    fn ANativeWindow_release(window: Ptr);
    fn ANativeWindow_getWidth(window: Ptr) -> i32;
    fn ANativeWindow_getHeight(window: Ptr) -> i32;
}
#[link(name = "EGL")]
unsafe extern "C" {
    fn eglGetDisplay(native: Ptr) -> Ptr;
    fn eglInitialize(display: Ptr, major: *mut i32, minor: *mut i32) -> u32;
    fn eglChooseConfig(
        display: Ptr,
        attribs: *const i32,
        configs: *mut Ptr,
        size: i32,
        n: *mut i32,
    ) -> u32;
    fn eglBindAPI(api: u32) -> u32;
    fn eglCreateContext(display: Ptr, config: Ptr, share: Ptr, attr: *const i32) -> Ptr;
    fn eglCreateWindowSurface(display: Ptr, config: Ptr, native: Ptr, attr: *const i32) -> Ptr;
    fn eglMakeCurrent(display: Ptr, draw: Ptr, read: Ptr, context: Ptr) -> u32;
    fn eglGetCurrentContext() -> Ptr;
    fn eglSwapBuffers(display: Ptr, surface: Ptr) -> u32;
    fn eglDestroySurface(display: Ptr, surface: Ptr) -> u32;
    fn eglDestroyContext(display: Ptr, context: Ptr) -> u32;
    fn eglTerminate(display: Ptr) -> u32;
    fn eglGetError() -> i32;
}
struct Native(Ptr);
impl Drop for Native {
    fn drop(&mut self) {
        unsafe { ANativeWindow_release(self.0) }
    }
}
struct Context {
    display: Ptr,
    context: Ptr,
    surface: Ptr,
}
impl Context {
    fn new(window: &Native) -> std::result::Result<Self, AttachError> {
        // SAFETY: window came from ANativeWindow_fromSurface; arrays are
        // terminated with EGL_NONE. Context cleans up every partial allocation.
        unsafe {
            let d = eglGetDisplay(null_mut());
            if d.is_null() || eglInitialize(d, null_mut(), null_mut()) == 0 {
                return Err(AttachError::Other("cannot initialize EGL".into()));
            }
            let mut result = Self {
                display: d,
                context: null_mut(),
                surface: null_mut(),
            };
            if eglBindAPI(0x30a0) == 0 {
                return Err(AttachError::Other("cannot select GLES".into()));
            }
            for (version, renderable) in [(3, 0x0040), (2, 0x0004)] {
                let cfg = [
                    0x3033, 0x0004, 0x3040, renderable, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8,
                    0x3031, 0, END,
                ];
                let mut config = null_mut();
                let mut count = 0;
                if eglChooseConfig(d, cfg.as_ptr(), &mut config, 1, &mut count) == 0 || count == 0 {
                    continue;
                }
                let ctx = eglCreateContext(d, config, null_mut(), [0x3098, version, END].as_ptr());
                if ctx.is_null() {
                    continue;
                }
                result.context = ctx;
                result.surface = eglCreateWindowSurface(d, config, window.0, [END].as_ptr());
                if result.surface.is_null() {
                    return Err(AttachError::Egl(eglGetError()));
                }
                result.bind().map_err(AttachError::Egl)?;
                return Ok(result);
            }
            Err(AttachError::Other(
                "no GLES 2/3 configuration for this Surface".into(),
            ))
        }
    }
    fn bind(&self) -> std::result::Result<(), i32> {
        unsafe {
            if eglGetCurrentContext() == self.context
                || eglMakeCurrent(self.display, self.surface, self.surface, self.context) != 0
            {
                Ok(())
            } else {
                Err(eglGetError())
            }
        }
    }
}
impl Drop for Context {
    fn drop(&mut self) {
        unsafe {
            if !self.context.is_null() && eglGetCurrentContext() == self.context {
                eglMakeCurrent(self.display, null_mut(), null_mut(), null_mut());
            }
            if !self.surface.is_null() {
                eglDestroySurface(self.display, self.surface);
            }
            if !self.context.is_null() {
                eglDestroyContext(self.display, self.context);
            }
            eglTerminate(self.display);
        }
    }
}
pub(crate) fn owns_graphics_context(context: usize) -> bool {
    // SAFETY: query only the calling thread. This token is never dereferenced.
    context != 0 && unsafe { eglGetCurrentContext() as usize == context }
}
struct SurfaceState {
    renderer: Renderer,
    context: Context,
}
/// The host releases all Serica resources before dropping the EGL owner.
pub(super) struct Window {
    state: Option<SurfaceState>,
    native: Rc<Native>,
    stage: [u32; 2],
    viewport: Option<Viewport>,
    lost: u8,
}
impl Window {
    pub fn new(env: &JNIEnv<'_>, object: &JObject<'_>, stage: [u32; 2], cut: bool) -> Result<Self> {
        let ptr = unsafe { ANativeWindow_fromSurface(env.get_native_interface(), object.as_raw()) };
        if ptr.is_null() {
            return Err("Surface has no native window".into());
        }
        let native = Rc::new(Native(ptr));
        let viewport = Self::measure(&native, stage, cut)?;
        Ok(Self {
            state: None,
            native,
            stage,
            viewport,
            lost: 0,
        })
    }
    fn measure(n: &Native, stage: [u32; 2], cut: bool) -> Result<Option<Viewport>> {
        let screen = unsafe { [ANativeWindow_getWidth(n.0), ANativeWindow_getHeight(n.0)] };
        if screen.iter().any(|v| *v <= 0) {
            return Ok(None);
        }
        Viewport::new(stage, screen, cut).map(Some)
    }
    pub fn view(&self) -> Option<Viewport> {
        self.viewport
    }
    pub fn identity(&self) -> (u32, String) {
        self.state
            .as_ref()
            .map(|s| (s.renderer.version(), s.renderer.identity()))
            .unwrap_or_default()
    }
    pub fn close(&mut self, host: &EngineHost) {
        if let Some(state) = self.state.take() {
            let _ = state.context.bind();
            if let Err(e) = host.detach_graphics() {
                super::log(5, &e)
            }
            drop(state);
        }
    }
    fn lost(&mut self, host: &EngineHost, error: i32) -> Result<bool> {
        self.close(host);
        self.lost = self.lost.saturating_add(1);
        if !can_recover(error, self.lost) {
            return Err(format!("could not present: EGL {error:#06x}"));
        }
        super::log(5, "Surface unavailable, rebuilding on next frame");
        Ok(false)
    }
    pub fn prepare(&mut self, cut: bool, host: &EngineHost) -> Result<bool> {
        self.viewport = Self::measure(&self.native, self.stage, cut)?;
        // A Surface can be valid before the compositor gives it an extent.
        if self.viewport.is_none() {
            return Ok(false);
        }
        if self.state.is_none() {
            let context = match Context::new(&self.native) {
                Ok(context) => context,
                Err(AttachError::Egl(code)) => return self.lost(host, code),
                Err(AttachError::Other(reason)) => return Err(reason),
            };
            let renderer = match unsafe { Renderer::attach(self.stage[0], self.stage[1]) } {
                Ok(renderer) => renderer,
                Err(e) if e.contains("0x0507") => return self.lost(host, CONTEXT_LOST),
                Err(e) => return Err(e),
            };
            host.bind_actor_surface(context.context as usize)?;
            self.state = Some(SurfaceState { renderer, context });
        }
        Ok(true)
    }
    pub fn present(&mut self, host: &EngineHost, f: &Frame) -> Result<bool> {
        let s = self.state.as_mut().ok_or("surface not prepared")?;
        if let Err(e) = s.context.bind() {
            return self.lost(host, e);
        }
        let Some(viewport) = self.viewport else {
            return self.lost(host, BAD_WINDOW);
        };
        if let Err(msg) = s.renderer.draw(host, f, viewport) {
            let err = unsafe { eglGetError() };
            if err == CONTEXT_LOST || msg.contains("0x0507") {
                return self.lost(host, CONTEXT_LOST);
            }
            return Err(msg);
        }
        if unsafe { eglSwapBuffers(s.context.display, s.context.surface) } == 0 {
            let e = unsafe { eglGetError() };
            return self.lost(host, e);
        }
        s.renderer.commit(host)?;
        self.lost = 0;
        Ok(true)
    }
}
