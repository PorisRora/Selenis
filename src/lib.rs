// SPDX-License-Identifier: GPL-3.0-or-later
//! Cross-platform host for a single Selenis runtime.
pub use selenis_content as content;
pub use selenis_runtime as runtime;
#[cfg(target_os = "android")]
mod android;
#[cfg(any(target_os = "android", test))]
mod android_input;
pub mod audio;
mod cache;
#[cfg(any(target_os = "android", feature = "gles"))]
pub mod gpu;
pub mod host;
pub mod image;
pub mod model;
#[cfg(any(target_os = "android", test))]
#[path = "android/movie_state.rs"]
mod movie_state;
pub mod paint;
pub mod session;
#[cfg(any(target_os = "android", test))]
#[path = "android/surface_policy.rs"]
mod surface_policy;
mod text;
