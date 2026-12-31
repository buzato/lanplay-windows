#!/bin/bash
# Builds the test version that walks through the screens by itself (tools/tour), into build-tour/LANPlay-teste.
# Copy that folder to a Windows PC and run it: pictures and session.log go to %APPDATA%\Buzato\LANPlay-teste.
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build-tour
cmake -S . -B build-tour -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/mingw-w64-x86_64.cmake" -DLP_PREFIX="$PWD/deps/prefix" \
  -DCMAKE_BUILD_TYPE=Release -DLP_BUILD=99999 -DLP_VERSION=teste -DLP_TOUR=ON >build-tour/configure.log 2>&1 || { tail -20 build-tour/configure.log; exit 1; }
rm -f build-tour/LANPlay.exe
cmake --build build-tour -j"$(sysctl -n hw.ncpu)" >build-tour/compile.log 2>&1 || { grep -E "error" build-tour/compile.log | head -40; exit 1; }
rm -rf build-tour/LANPlay-teste && mkdir -p build-tour/LANPlay-teste
cp build-tour/LANPlay.exe deps/src/SDL3-3.4.20/x86_64-w64-mingw32/bin/SDL3.dll deps/src/webview2/build/native/x64/WebView2Loader.dll build-tour/LANPlay-teste/
x86_64-w64-mingw32-strip build-tour/LANPlay-teste/LANPlay.exe
echo "Pronto: build-tour/LANPlay-teste"
