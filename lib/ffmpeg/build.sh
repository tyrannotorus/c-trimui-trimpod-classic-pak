#!/bin/sh
# Build the vendored FFmpeg as minimal static LGPL libraries for the in-app
# video player: container readers, audio decoders, and software video decoders
# as the fallback where the chip has no hardware decoder.
# Runs inside the toolchain container (build.sh); output in $1/install.
# The tarball is the signed release: re-verify with
#   gpg --import ffmpeg-devel.asc && gpg --verify ffmpeg-9.0.3.tar.xz.asc
set -eu

VER=9.0.3
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="$1"
STAMP="$OUT/install/.stamp"

# Rebuild only when the tarball or this script changes.
want="$(cat "$HERE/ffmpeg-$VER.tar.xz.sha256" "$0" | sha256sum | cut -d' ' -f1)"
[ -f "$STAMP" ] && [ "$(cat "$STAMP")" = "$want" ] && exit 0

(cd "$HERE" && sha256sum -c "ffmpeg-$VER.tar.xz.sha256")

rm -rf "$OUT" && mkdir -p "$OUT"
tar -xJf "$HERE/ffmpeg-$VER.tar.xz" -C "$OUT"
cd "$OUT/ffmpeg-$VER"

./configure \
    --prefix="$OUT/install" \
    --enable-cross-compile --cross-prefix="$CROSS_COMPILE" \
    --arch=aarch64 --target-os=linux --sysroot="$SYSROOT" \
    --pkg-config=false --disable-iconv \
    --enable-static --disable-shared --enable-pic --disable-debug \
    --disable-autodetect --disable-everything \
    --disable-programs --disable-doc --disable-network \
    --disable-avdevice --disable-avfilter --disable-swscale \
    --enable-protocol=file \
    --enable-demuxer=matroska,mov,avi,mpegts,mpegps,asf \
    --enable-parser=h264,hevc,mpeg4video,mpegvideo,vc1,vp8,vp9 \
    --enable-parser=aac,aac_latm,ac3,dca,mpegaudio,opus,vorbis,flac \
    --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb \
    --enable-decoder=aac,aac_latm,ac3,eac3,dca,mp1,mp2,mp3,opus,vorbis,flac \
    --enable-decoder=wmav1,wmav2,pcm_s16le,pcm_s16be,pcm_s24le,pcm_u8 \
    --enable-decoder=h264,hevc,mpeg4,mpeg1video,mpeg2video,vc1,wmv3,vp8,vp9 \
    > "$OUT/configure.log" 2>&1 || { tail -20 "$OUT/configure.log"; exit 1; }

make -j"$(nproc)" > "$OUT/make.log" 2>&1 || { tail -40 "$OUT/make.log"; exit 1; }
make install > /dev/null
cp COPYING.LGPLv2.1 "$OUT/install/"
echo "$want" > "$STAMP"
