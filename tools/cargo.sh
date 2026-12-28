#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Use the preinstalled Linux/NDK toolchains. Keep intermediate files with the project.
set -eu
cd -- "$(dirname -- "$0")/.."
root="$PWD"
tc="$HOME/.rustup/toolchains/stable-x86_64-unknown-linux-gnu"
if test -x "$tc/bin/cargo"; then export PATH="$tc/bin:$PATH"; fi
export TMPDIR="$root/build/tmp" TEMP="$root/build/tmp" TMP="$root/build/tmp"
export CARGO_TARGET_DIR="$root/build/target" CARGO_HOME="$root/build/cargo" XDG_CACHE_HOME="$root/build/cache"
mkdir -p "$TMPDIR" "$CARGO_HOME" "$XDG_CACHE_HOME"
export CARGO_BUILD_JOBS=2 CARGO_NET_RETRY=2 CARGO_HTTP_TIMEOUT=20
if test -z "${ANDROID_NDK_HOME:-}"; then
  ANDROID_NDK_HOME="$HOME/.local/selenis-toolchain/android/sdk/ndk/28.0.13004108"
fi
export ANDROID_NDK_HOME
ndk="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin"
if test -x "$ndk/aarch64-linux-android28-clang"; then
  export CC_aarch64_linux_android="$ndk/aarch64-linux-android28-clang" CXX_aarch64_linux_android="$ndk/aarch64-linux-android28-clang++"
  export AR_aarch64_linux_android="$ndk/llvm-ar" CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER="$CC_aarch64_linux_android"
fi
if test -z "${CARGO_TARGET_AARCH64_LINUX_ANDROID_RUSTFLAGS:-}"; then
  export CARGO_TARGET_AARCH64_LINUX_ANDROID_RUSTFLAGS='-C link-arg=-Wl,-z,max-page-size=16384 -C link-arg=-Wl,-z,origin -C link-arg=-Wl,-rpath,$ORIGIN'
fi
# Keep the build root out of Android panic locations and compiled C sources.
# Cargo's encoded flags also preserve spaces in the workspace path.
if [[ " $* " == *aarch64-linux-android* && -z "${CARGO_ENCODED_RUSTFLAGS:-}" && -z "${RUSTFLAGS:-}" ]]; then
  sep=$'\x1f'
  flags="${CARGO_TARGET_AARCH64_LINUX_ANDROID_RUSTFLAGS// /$sep}"
  export CARGO_ENCODED_RUSTFLAGS="$flags$sep--remap-path-prefix=${root%/*}=/src$sep--remap-path-prefix=$HOME=/builder"
  export CFLAGS_aarch64_linux_android="${CFLAGS_aarch64_linux_android:-} '-ffile-prefix-map=${root%/*}=/src' '-ffile-prefix-map=$HOME=/builder'"
  export CC_SHELL_ESCAPED_FLAGS=1
fi
exec cargo "$@"
