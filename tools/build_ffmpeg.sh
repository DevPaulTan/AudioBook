#!/bin/bash
# Builds a tiny audio-only FFmpeg (static libavformat/libavcodec/libswresample/libavutil,
# LGPL, no network, no programs) for the PC and for the handheld (aarch64).
# Run inside WSL Ubuntu-22.04:  bash tools/build_ffmpeg.sh
# Result: third_party/ffmpeg/{pc,rg}/{include,lib}
set -e
VER=6.1.2
PROJ="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$HOME/abs-build"
mkdir -p "$WORK"
cd "$WORK"
[ -f ffmpeg-$VER.tar.xz ] || wget -q https://ffmpeg.org/releases/ffmpeg-$VER.tar.xz
[ -d ffmpeg-$VER ] || tar xf ffmpeg-$VER.tar.xz

COMMON="--disable-everything --disable-programs --disable-doc --disable-network --disable-autodetect
 --disable-avdevice --disable-avfilter --disable-swscale --disable-postproc
 --enable-static --disable-shared --enable-pic --disable-debug
 --enable-avformat --enable-avcodec --enable-swresample --enable-protocol=file
 --enable-demuxer=mov,mp3,ogg,flac,wav,aac,matroska,asf,aiff
 --enable-decoder=aac,aac_latm,mp3,mp3float,mp2,mp2float,flac,vorbis,opus,alac,wmav1,wmav2,pcm_s16le,pcm_s24le,pcm_s32le,pcm_f32le,pcm_s16be,pcm_u8
 --enable-parser=aac,aac_latm,mpegaudio,flac,vorbis,opus"

build() { # name extra-args...
    local name=$1; shift
    rm -rf "$WORK/b-$name"; mkdir -p "$WORK/b-$name"; cd "$WORK/b-$name"
    "$WORK/ffmpeg-$VER/configure" --prefix="$PROJ/third_party/ffmpeg/$name" $COMMON "$@" > configure.log
    make -j"$(nproc)" > make.log
    make install > install.log
    cd "$WORK"
}
build pc --disable-x86asm
build rg --enable-cross-compile --arch=aarch64 --target-os=linux --cross-prefix=aarch64-linux-gnu- --extra-cflags=-mcpu=cortex-a53
ls -la "$PROJ/third_party/ffmpeg/rg/lib"
echo done
