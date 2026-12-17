#!/bin/sh
# Builds x264 with the GamePad patch (third_party/x264-drh-mode.patch) as a static library in build/x264-drh.
# The emulated GamePad host chip's video encoder block uses it to produce the stream the GamePad's decoder takes.
# x264 is GPL; the patch is from wup-homebrew (GPL-3.0-or-later). Needs git, make and a C compiler.
set -e
export MACOSX_DEPLOYMENT_TARGET=${MACOSX_DEPLOYMENT_TARGET:-27.0}
cd "$(dirname "$0")/.."
X=build/x264-drh
[ -f $X/libx264.a ] && { echo "$X/libx264.a is already built"; exit 0; }
mkdir -p $X
git -C $X init -q 2>/dev/null || true
git -C $X fetch -q --depth 1 https://code.videolan.org/videolan/x264.git b35605ace3ddf7c1a5d67a2eb553f034aef41d55
git -C $X checkout -q FETCH_HEAD
git -C $X apply "$PWD/third_party/x264-drh-mode.patch"
(cd $X && ./configure --enable-static --disable-cli --disable-opencl --bit-depth=8 >/dev/null && make -j8 libx264.a >/dev/null 2>&1)
ls -la $X/libx264.a
