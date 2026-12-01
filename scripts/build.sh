#!/bin/bash
# Builds LANPlay.exe and gathers what it needs into dist/LANPlay: copy that folder to the ROG Ally
# (any Windows 10/11 x64 PC) and open LANPlay.exe.
set -euo pipefail
cd "$(dirname "$0")/.."
[ -f deps/prefix/lib/liblanplaycore.a ] || scripts/build-deps.sh
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/mingw-w64-x86_64.cmake" -DLP_PREFIX="$PWD/deps/prefix" \
  -DCMAKE_BUILD_TYPE=Release -DLP_BUILD="${LP_BUILD:-0}" -DLP_VERSION="${LP_VERSION:-dev}" >build/configure.log 2>&1 || { mkdir -p build; cat build/configure.log | tail -20; exit 1; }
# A failed compile must never leave the previous LANPlay.exe to be packaged (and published).
rm -f build/LANPlay.exe
if ! cmake --build build -j"$(sysctl -n hw.ncpu)" >build/compile.log 2>&1; then
  grep -E "error" build/compile.log | head -40
  echo "Falhou: veja build/compile.log"
  exit 1
fi
grep -E "warning: unused" build/compile.log | head -20 || true
[ -f build/LANPlay.exe ] || { echo "Falhou"; exit 1; }
rm -rf dist/LANPlay && mkdir -p dist/LANPlay
cp build/LANPlay.exe deps/src/SDL3-3.4.20/x86_64-w64-mingw32/bin/SDL3.dll deps/src/webview2/build/native/x64/WebView2Loader.dll dist/LANPlay/
x86_64-w64-mingw32-strip dist/LANPlay/LANPlay.exe
echo "Pronto: dist/LANPlay ($(du -sh dist/LANPlay | cut -f1))"
