# LANPlay for Windows (64-bit), cross-compiled from macOS with mingw-w64:
#   scripts/build-deps.sh   once (dependencies, libchiaki and the bridge into deps/prefix)
#   scripts/build.sh        the app, into dist/LANPlay (copy that folder to the ROG Ally)
cmake_minimum_required(VERSION 3.20)
project(LANPlay CXX C)
set(CMAKE_CXX_STANDARD 17)

set(DEPS ${CMAKE_SOURCE_DIR}/deps/prefix)
set(SDL ${CMAKE_SOURCE_DIR}/deps/src/SDL3-3.4.20/x86_64-w64-mingw32)
set(IMGUI ${CMAKE_SOURCE_DIR}/deps/src/imgui-1.93.1)

add_executable(LANPlay WIN32
  src/main.cpp src/ui.cpp src/screens.cpp src/motion.cpp src/stream.cpp src/decoder.cpp src/store.cpp src/updater.cpp src/http.cpp src/psn.cpp src/art.cpp src/history.cpp src/remote.cpp src/clips.cpp src/tray.cpp src/lights.cpp src/crash.cpp src/sysmon.cpp src/login.cpp src/enhance.cpp src/power.cpp src/wifi.cpp src/resume.cpp src/audio.cpp src/dualsense.cpp
  ${IMGUI}/imgui.cpp ${IMGUI}/imgui_draw.cpp ${IMGUI}/imgui_tables.cpp ${IMGUI}/imgui_widgets.cpp
  ${IMGUI}/backends/imgui_impl_sdl3.cpp ${IMGUI}/backends/imgui_impl_sdlrenderer3.cpp
  src/lanplay.rc)

target_include_directories(LANPlay PRIVATE ${DEPS}/include ${SDL}/include ${IMGUI} ${IMGUI}/backends ${CMAKE_SOURCE_DIR}/deps/src/webview2/build/native/include)
set(LP_BUILD 0 CACHE STRING "Build number (scripts/publish.sh sets it; updates go to higher numbers)")
set(LP_VERSION "dev" CACHE STRING "Version shown to the user")
target_compile_definitions(LANPlay PRIVATE CURL_STATICLIB _WIN32_WINNT=0x0A00 LP_BUILD=${LP_BUILD} LP_VERSION="${LP_VERSION}")
option(LP_TOUR "Test build that walks through the screens by itself (scripts/tour.sh)" OFF)
if(LP_TOUR)
  target_compile_definitions(LANPlay PRIVATE LANPLAY_TOUR)
  target_compile_options(LANPlay PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-include${CMAKE_SOURCE_DIR}/tools/tour/prefix.h>)
endif()
target_link_directories(LANPlay PRIVATE ${DEPS}/lib ${SDL}/lib)
# Everything static except SDL3.dll: the folder runs on any Windows 10/11 PC without installing anything.
target_link_libraries(LANPlay PRIVATE
  lanplaycore avformat avcodec avutil curl json-c miniupnpc event mbedtls mbedx509 mbedcrypto everest p256m opus
  SDL3
  ws2_32 wsock32 iphlpapi bcrypt crypt32 secur32 ncrypt advapi32 ole32 uuid d3d11 dxgi user32 shell32 winmm windowscodecs shlwapi hid setupapi dbghelp pdh psapi wlanapi powrprof sensorsapi portabledeviceguids
  -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)

# Line numbers for crash reports: kept in the unstripped build/LANPlay.exe (dist/ is stripped).
target_compile_options(LANPlay PRIVATE -g)
