#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
: "${2:?Supply the corresponding-source directory containing ffmpeg-6.1.1.tar.xz}"
src="$(cd -- "$2" && pwd)"
: "${ANDROID_NDK_HOME:?Set ANDROID_NDK_HOME to Android NDK 28.0.13004108}"
: "${1:?Supply a fresh output directory}"
mkdir -p -- "$1"
out="$(cd -- "$1" && pwd)"
if [[ -n "$(ls -A -- "$out")" ]]; then echo "Use an empty output directory" >&2; exit 1; fi
export PATH="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin:$PATH"
export LC_ALL=C TZ=UTC
(cd "$src" && sha256sum -c SHA256SUMS)
cd "$out"
mkdir -p tmp arm64-v8a
export TMPDIR="$out/tmp" TEMP="$out/tmp" TMP="$out/tmp"
tar -xf "$src/ffmpeg-6.1.1.tar.xz"
mapfile -t options < "$src/ffmpeg-options.txt"
cd ffmpeg-6.1.1
./configure "${options[@]}" --target-os=android --arch=aarch64 --enable-cross-compile \
    --prefix=/usr --cc=aarch64-linux-android28-clang --cxx=aarch64-linux-android28-clang++ \
    --ar=llvm-ar --ranlib=llvm-ranlib --nm=llvm-nm --strip=llvm-strip \
    --extra-ldflags=-Wl,-z,max-page-size=16384
make -j"${JOBS:-2}"
make install DESTDIR=../sysroot
for av in avcodec avformat avutil swresample swscale; do
    cp -L "../sysroot/usr/lib/lib$av.so" "../arm64-v8a/"
done
