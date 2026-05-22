#!/usr/bin/env bash
#
# EKA2L1 libretro core: FFmpeg iOS cross-compile helper.
#
# Adapted from Vita3K/external/ffmpeg/build_ios_ffmpeg.sh. Fetches an FFmpeg
# tarball, configures it with the component set EKA2L1's video / audio code
# actually uses (h264 / mp4 / aac decoding etc.) and drops the resulting
# static libs under ${BINARY_DIR}/external/ffmpeg/lib so the top-level
# CMakeLists picks them up via the `IOS` branch in
# src/external/ffmpeg/CMakeLists.txt.
#
# This script is idempotent — if the expected libraries already exist it
# exits with code 0 without re-downloading or rebuilding anything.
#
# Usage:
#   build_ffmpeg_ios.sh <binary_dir>
#       binary_dir : CMAKE_BINARY_DIR passed from cmake
#
# Environment overrides:
#   FFMPEG_VERSION   FFmpeg tag (default: n6.1.1)
#   FFMPEG_ARCH      iOS arch (default: arm64)
#   FFMPEG_SDK       iphoneos | iphonesimulator (default: iphoneos)
#   FFMPEG_MIN       minimum iOS deployment (default: 13.0)
#   FFMPEG_JOBS      parallel make jobs (default: sysctl hw.ncpu)

set -euo pipefail

if [[ $# -lt 1 ]]; then
    echo "Usage: $0 <binary_dir>" >&2
    exit 2
fi

BINARY_DIR="$1"

FFMPEG_VERSION="${FFMPEG_VERSION:-n6.1.1}"
FFMPEG_ARCH="${FFMPEG_ARCH:-arm64}"
FFMPEG_SDK="${FFMPEG_SDK:-iphoneos}"
FFMPEG_MIN="${FFMPEG_MIN:-13.0}"
FFMPEG_JOBS="${FFMPEG_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"

OUT_DIR="${BINARY_DIR}/external/ffmpeg"
OUT_LIB_DIR="${OUT_DIR}/lib"
WORK_DIR="${OUT_DIR}/_ios_build"
SRC_DIR="${WORK_DIR}/FFmpeg-${FFMPEG_VERSION}"
PREFIX_DIR="${WORK_DIR}/install"

REQUIRED_LIBS=(libavcodec.a libavformat.a libavutil.a libswresample.a libswscale.a)

# ---------------------------------------------------------------------------
# Short-circuit: the libs already exist.
# ---------------------------------------------------------------------------
missing=0
for l in "${REQUIRED_LIBS[@]}"; do
    [[ -f "${OUT_LIB_DIR}/${l}" ]] || { missing=1; break; }
done
if [[ $missing -eq 0 ]]; then
    echo "[eka2l1-ffmpeg] All iOS libraries already present in ${OUT_LIB_DIR}"
    exit 0
fi

mkdir -p "${WORK_DIR}" "${OUT_LIB_DIR}"

TARBALL="${WORK_DIR}/FFmpeg-${FFMPEG_VERSION}.tar.gz"
if [[ ! -d "${SRC_DIR}" ]]; then
    if [[ ! -f "${TARBALL}" ]]; then
        URL="https://github.com/FFmpeg/FFmpeg/archive/refs/tags/${FFMPEG_VERSION}.tar.gz"
        echo "[eka2l1-ffmpeg] Downloading ${URL}"
        curl -L --fail --retry 3 -o "${TARBALL}" "${URL}"
    fi
    echo "[eka2l1-ffmpeg] Extracting ${TARBALL}"
    tar -xzf "${TARBALL}" -C "${WORK_DIR}"
fi

SDKROOT="$(xcrun --sdk "${FFMPEG_SDK}" --show-sdk-path)"
CC_BIN="$(xcrun --sdk "${FFMPEG_SDK}" --find clang)"
AR_BIN="$(xcrun --sdk "${FFMPEG_SDK}" --find ar)"
AS_BIN="${CC_BIN}"
STRIP_BIN="$(xcrun --sdk "${FFMPEG_SDK}" --find strip)"
RANLIB_BIN="$(xcrun --sdk "${FFMPEG_SDK}" --find ranlib)"

MIN_FLAG="-miphoneos-version-min=${FFMPEG_MIN}"
if [[ "${FFMPEG_SDK}" == "iphonesimulator" ]]; then
    MIN_FLAG="-mios-simulator-version-min=${FFMPEG_MIN}"
fi

case "${FFMPEG_ARCH}" in
    arm64)     FF_ARCH="aarch64" ;;
    x86_64)    FF_ARCH="x86_64"  ;;
    *)         FF_ARCH="${FFMPEG_ARCH}" ;;
esac

COMMON_FLAGS="-arch ${FFMPEG_ARCH} -isysroot ${SDKROOT} ${MIN_FLAG} -fvisibility=hidden -O2 -DNDEBUG"

cd "${SRC_DIR}"

# Component selection covers EKA2L1's Symbian video/audio decoding needs:
#   - AAC / MP3 / AMR for ringtones & app audio
#   - H.264 / MPEG-4 / MJPEG for N-Gage cutscenes & app video
#   - MOV / 3GP / AVI demuxers (Symbian commonly packages those)
echo "[eka2l1-ffmpeg] Configuring FFmpeg ${FFMPEG_VERSION} for ${FFMPEG_SDK}/${FFMPEG_ARCH}"

./configure \
    --prefix="${PREFIX_DIR}" \
    --target-os=darwin \
    --arch="${FF_ARCH}" \
    --cpu=generic \
    --enable-cross-compile \
    --cc="${CC_BIN}" \
    --as="${AS_BIN}" \
    --ar="${AR_BIN}" \
    --ranlib="${RANLIB_BIN}" \
    --strip="${STRIP_BIN}" \
    --sysroot="${SDKROOT}" \
    --extra-cflags="${COMMON_FLAGS}" \
    --extra-cxxflags="${COMMON_FLAGS}" \
    --extra-ldflags="${COMMON_FLAGS}" \
    --pkg-config-flags="--static" \
    \
    --disable-shared \
    --enable-static \
    --enable-pic \
    --enable-runtime-cpudetect \
    --disable-autodetect \
    --disable-debug \
    --disable-doc \
    --disable-programs \
    --disable-ffmpeg \
    --disable-ffplay \
    --disable-ffprobe \
    --disable-network \
    --disable-videotoolbox \
    --disable-audiotoolbox \
    --disable-iconv \
    --disable-bzlib \
    --disable-lzma \
    --enable-zlib \
    \
    --disable-everything \
    \
    --enable-decoder=aac \
    --enable-decoder=aac_latm \
    --enable-decoder=amrnb \
    --enable-decoder=amrwb \
    --enable-decoder=mp3 \
    --enable-decoder=pcm_s16le \
    --enable-decoder=pcm_s8 \
    --enable-decoder=h264 \
    --enable-decoder=mpeg4 \
    --enable-decoder=mpeg2video \
    --enable-decoder=mjpeg \
    --enable-decoder=mjpegb \
    \
    --enable-encoder=pcm_s16le \
    --enable-encoder=mpeg4 \
    --enable-encoder=mjpeg \
    \
    --enable-demuxer=h264 \
    --enable-demuxer=m4v \
    --enable-demuxer=mp3 \
    --enable-demuxer=mpegvideo \
    --enable-demuxer=mpegps \
    --enable-demuxer=mjpeg \
    --enable-demuxer=mov \
    --enable-demuxer=avi \
    --enable-demuxer=aac \
    --enable-demuxer=amr \
    --enable-demuxer=pcm_s16le \
    --enable-demuxer=pcm_s8 \
    --enable-demuxer=wav \
    \
    --enable-parser=h264 \
    --enable-parser=mpeg4video \
    --enable-parser=mpegaudio \
    --enable-parser=mpegvideo \
    --enable-parser=mjpeg \
    --enable-parser=aac \
    --enable-parser=aac_latm \
    \
    --enable-protocol=file \
    --enable-bsf=mjpeg2jpeg \
    \
    --enable-avcodec \
    --enable-avformat \
    --enable-swresample \
    --enable-swscale

echo "[eka2l1-ffmpeg] Building FFmpeg (-j${FFMPEG_JOBS})"
make -j"${FFMPEG_JOBS}"
make install

echo "[eka2l1-ffmpeg] Installing libraries to ${OUT_LIB_DIR}"
for l in "${REQUIRED_LIBS[@]}"; do
    src="${PREFIX_DIR}/lib/${l}"
    if [[ ! -f "${src}" ]]; then
        echo "[eka2l1-ffmpeg] ERROR: expected artefact ${src} was not produced" >&2
        exit 1
    fi
    cp -f "${src}" "${OUT_LIB_DIR}/${l}"
done

echo "[eka2l1-ffmpeg] Done. Artefacts:"
ls -la "${OUT_LIB_DIR}"
