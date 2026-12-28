// SPDX-License-Identifier: GPL-3.0-or-later
use std::{env, path::PathBuf};
fn main() {
    println!("cargo:rustc-check-cfg=cfg(selenis_ffmpeg)");
    println!("cargo:rerun-if-env-changed=SELENIS_FFMPEG_PREFIX");
    println!("cargo:rerun-if-env-changed=SELENIS_FFMPEG_LIB_DIR");
    println!("cargo:rerun-if-changed=native/av_bridge.c");
    let Some(prefix) = env::var_os("SELENIS_FFMPEG_PREFIX").filter(|p| !p.is_empty()) else {
        return;
    };
    let prefix = PathBuf::from(prefix);
    let headers = prefix.join("include");
    let libs = env::var_os("SELENIS_FFMPEG_LIB_DIR")
        .filter(|p| !p.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(|| prefix.join("lib"));
    assert!(
        headers.join("libavformat/avformat.h").is_file(),
        "missing target FFmpeg headers"
    );
    assert!(libs.is_dir(), "missing target FFmpeg libraries");
    cc::Build::new()
        .file("native/av_bridge.c")
        .include(&headers)
        .flag_if_supported("-std=c11")
        .flag_if_supported("-fvisibility=hidden")
        .compile("selenis_av_bridge");
    println!("cargo:rustc-link-search=native={}", libs.display());
    for name in ["avformat", "avcodec", "swscale", "swresample", "avutil"] {
        println!("cargo:rustc-link-lib=dylib={name}");
    }
    println!("cargo:rustc-cfg=selenis_ffmpeg");
}
