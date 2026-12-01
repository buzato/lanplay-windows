#!/bin/bash
# Cross-compiles, from macOS, everything LANPlay for Windows links against, into deps/prefix:
# Mbed TLS, Opus, json-c, miniupnpc, libevent, curl (Schannel: Windows' own TLS and certificates),
# a minimal FFmpeg (H.264/HEVC decoders with D3D11VA/DXVA2 hardware decoding), plus the
# prebuilt SDL3 and the Dear ImGui sources. Needs Homebrew's mingw-w64.
#
# Sources are downloaded into deps/downloads (not in git) and checked against their SHA-256. libchiaki and
# the C bridge come from the LANPlay submodule in lanplay/ (pinned to a commit of buzato/lanplay);
# LANPLAY_DIR=../lanplay builds from another checkout instead, for local tests only.
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD
D=$ROOT/deps/downloads
SRC=$ROOT/deps/src
OUT=$ROOT/deps/build
PREFIX=$ROOT/deps/prefix
LANPLAY_DIR=${LANPLAY_DIR:-$ROOT/lanplay}
[ -f "$LANPLAY_DIR/Sources/CChiaki/bridge.c" ] || { echo "Falta o LANPlay em $LANPLAY_DIR: rode git submodule update --init"; exit 1; }
"$LANPLAY_DIR/scripts/fetch-chiaki.sh"
HOST=x86_64-w64-mingw32
JOBS=$(sysctl -n hw.ncpu)
mkdir -p "$SRC" "$OUT" "$PREFIX"

mkdir -p "$D"
# Each source: downloaded once from its official address, then always checked against its SHA-256.
fetch() { # file url
  [ -f "$D/$1" ] && return
  echo "baixando $1"
  curl -fsSL -o "$D/$1" "$2"
}
fetch mbedtls-3.6.8.tar.bz2 https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2
fetch opus-1.6.1.tar.gz https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz
fetch json-c-0.19-nodoc.tar.gz https://github.com/json-c/json-c/releases/download/json-c-0.19-20260627/json-c-0.19-nodoc.tar.gz
fetch miniupnpc-2.3.5.tar.gz https://github.com/miniupnp/miniupnp/releases/download/miniupnpc_2_3_5/miniupnpc-2.3.5.tar.gz
fetch libevent-2.1.13-stable.tar.gz https://github.com/libevent/libevent/releases/download/release-2.1.13-stable/libevent-2.1.13-stable.tar.gz
fetch SDL3-devel-3.4.20-mingw.tar.gz https://github.com/libsdl-org/SDL/releases/download/release-3.4.20/SDL3-devel-3.4.20-mingw.tar.gz
fetch ffmpeg-9.1.tar.xz https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz
fetch imgui-1.93.1.tar.gz https://github.com/ocornut/imgui/archive/refs/tags/v1.93.1.tar.gz

check() { echo "$2  $D/$1" | shasum -a 256 -c --quiet; }
check mbedtls-3.6.8.tar.bz2 bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
check opus-1.6.1.tar.gz 6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1
check json-c-0.19-nodoc.tar.gz 704927172443309a8efeb162060bb215548e1286e5568514007dd2cc35a0a164
check miniupnpc-2.3.5.tar.gz b9a1e57233216c5f62572de6d628e73e910f50cdb71e9c0eb89b169ce154d256
check libevent-2.1.13-stable.tar.gz f7e9383b8c0baa81b687e5b5eecc01beefaf1b19b64151d95ed61647fe7a315c
check SDL3-devel-3.4.20-mingw.tar.gz d2d3bf3fb97a90b22e908a306d7362631ef1bab229d988fe6669595dc29cd9ed
check ffmpeg-9.1.tar.xz 1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433
check imgui-1.93.1.tar.gz ab054563b427b32d3096a1bd975813d355aaabecfeb537f13cfda9d1dedfe2af

unpack() { [ -d "$SRC/$2" ] || tar -xf "$D/$1" -C "$SRC"; }
unpack mbedtls-3.6.8.tar.bz2 mbedtls-3.6.8
unpack opus-1.6.1.tar.gz opus-1.6.1
unpack json-c-0.19-nodoc.tar.gz json-c-0.19
unpack miniupnpc-2.3.5.tar.gz miniupnpc-2.3.5
unpack libevent-2.1.13-stable.tar.gz libevent-2.1.13-stable
unpack SDL3-devel-3.4.20-mingw.tar.gz SDL3-3.4.20
unpack ffmpeg-9.1.tar.xz ffmpeg-9.1
unpack imgui-1.93.1.tar.gz imgui-1.93.1

common=(-DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/mingw-w64-x86_64.cmake" -DLP_PREFIX="$PREFIX" -DCMAKE_BUILD_TYPE=Release
  -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DBUILD_SHARED_LIBS=OFF
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5)
cm() { # name source-dir extra-args…
  local name=$1 src=$2; shift 2
  [ -f "$OUT/$name/.done" ] && return
  echo "== $name"
  cmake -S "$src" -B "$OUT/$name" "${common[@]}" "$@" >"$OUT/$name.log" 2>&1
  cmake --build "$OUT/$name" -j"$JOBS" --target install >>"$OUT/$name.log" 2>&1 || { tail -30 "$OUT/$name.log"; exit 1; }
  touch "$OUT/$name/.done"
}

# Same ECDH layout libchiaki expects (see core/mbedtls_compat.h).
cm mbedtls "$SRC/mbedtls-3.6.8" -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
  -DUSE_STATIC_MBEDTLS_LIBRARY=ON -DCMAKE_C_FLAGS=-DMBEDTLS_ECP_RESTARTABLE
cm opus "$SRC/opus-1.6.1" -DOPUS_BUILD_TESTING=OFF -DOPUS_BUILD_PROGRAMS=OFF -DOPUS_INSTALL_PKG_CONFIG_MODULE=OFF
cm json-c "$SRC/json-c-0.19" -DBUILD_STATIC_LIBS=ON -DBUILD_TESTING=OFF -DBUILD_APPS=OFF -DDISABLE_EXTRA_LIBS=ON
cm miniupnpc "$SRC/miniupnpc-2.3.5" -DUPNPC_BUILD_STATIC=ON -DUPNPC_BUILD_SHARED=OFF -DUPNPC_BUILD_TESTS=OFF \
  -DUPNPC_BUILD_SAMPLE=OFF
cm libevent "$SRC/libevent-2.1.13-stable" -DEVENT__LIBRARY_TYPE=STATIC -DEVENT__DISABLE_OPENSSL=ON \
  -DEVENT__DISABLE_MBEDTLS=ON -DEVENT__DISABLE_TESTS=ON -DEVENT__DISABLE_SAMPLES=ON -DEVENT__DISABLE_BENCHMARK=ON \
  -DEVENT__DISABLE_REGRESS=ON
cm curl "$LANPLAY_DIR/vendor/chiaki-ng/third-party/curl" -DBUILD_CURL_EXE=OFF -DBUILD_TESTING=OFF \
  -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF -DCURL_USE_SCHANNEL=ON -DCURL_USE_OPENSSL=OFF \
  -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF -DUSE_NGHTTP2=OFF -DUSE_LIBIDN2=OFF -DCURL_DISABLE_LDAP=ON \
  -DCURL_ZLIB=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF -DCURL_DISABLE_WEBSOCKETS=OFF

# FFmpeg: only what a Remote Play stream needs, decoded on the GPU (D3D11VA, DXVA2 as fallback),
# plus the MP4 writer and AAC encoder for clips (the video is stored as it arrives, not re-encoded).
# The .done file records the configuration: changing it rebuilds FFmpeg.
FFMPEG_CONFIG=v2-clips
if [ "$(cat "$OUT/ffmpeg/.done" 2>/dev/null)" != "$FFMPEG_CONFIG" ]; then
  rm -rf "$OUT/ffmpeg"
  echo "== ffmpeg"
  mkdir -p "$OUT/ffmpeg"
  (cd "$OUT/ffmpeg" && "$SRC/ffmpeg-9.1/configure" --prefix="$PREFIX" --arch=x86_64 --target-os=mingw32 \
    --cross-prefix=$HOST- --enable-cross-compile --pkg-config=false --disable-everything --disable-programs \
    --disable-doc --disable-network --disable-autodetect --disable-debug --enable-static --disable-shared \
    --enable-w32threads --enable-d3d11va --enable-dxva2 --disable-x86asm \
    --enable-decoder=h264,hevc --enable-parser=h264,hevc \
    --enable-hwaccel=h264_d3d11va,h264_d3d11va2,hevc_d3d11va,hevc_d3d11va2,h264_dxva2,hevc_dxva2 \
    --enable-muxer=mp4,mov --enable-encoder=aac --enable-protocol=file \
    --disable-avfilter --disable-avdevice --disable-swresample --disable-swscale \
    >"$OUT/ffmpeg.log" 2>&1 && make -j"$JOBS" >>"$OUT/ffmpeg.log" 2>&1 && make install >>"$OUT/ffmpeg.log" 2>&1) \
    || { tail -30 "$OUT/ffmpeg.log"; exit 1; }
  echo "$FFMPEG_CONFIG" > "$OUT/ffmpeg/.done"
fi

# WebView2 (the "Entrar na PSN" window): the SDK header and the 64-bit loader DLL, from Microsoft's NuGet.
fetch microsoft.web.webview2.1.0.4370.26.nupkg https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/1.0.4370.26/microsoft.web.webview2.1.0.4370.26.nupkg
check microsoft.web.webview2.1.0.4370.26.nupkg 1c0dacac84b70109b3fd42f90c53a0ba942abc3a87590d7a4e0ccd86e4a06cf4
if [ ! -f "$SRC/webview2/build/native/include/WebView2.h" ]; then
  mkdir -p "$SRC/webview2"
  (cd "$SRC/webview2" && unzip -o -q "$D/microsoft.web.webview2.1.0.4370.26.nupkg" 'build/native/include/*' 'build/native/x64/WebView2Loader.dll' LICENSE.txt)
fi

# libchiaki itself, with the LANPlay bridge.
# Rebuilt whenever the LANPlay commit or its uncommitted changes differ from the last build.
CORE_STAMP="$LANPLAY_DIR $(git -C "$LANPLAY_DIR" rev-parse HEAD) $(git -C "$LANPLAY_DIR" diff HEAD | shasum | cut -c1-12)"
[ "$(cat "$OUT/chiaki/.done" 2>/dev/null)" = "$CORE_STAMP" ] || rm -f "$OUT/chiaki/.done"
cm chiaki "$ROOT/core" -DLANPLAY_DIR="$LANPLAY_DIR" -DDEPS="$PREFIX"
echo "$CORE_STAMP" > "$OUT/chiaki/.done"
echo "Dependências prontas em deps/prefix"
