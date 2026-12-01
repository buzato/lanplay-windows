# libchiaki for Windows (mingw-w64) with the LANPlay bridge, as one static library. The sources
# (and the generated protobuf code) come from the Mac LANPlay checkout: one copy of the core.
cmake_minimum_required(VERSION 3.20)
project(lanplay_core C)

set(LANPLAY_DIR "" CACHE PATH "The Mac LANPlay checkout (vendor/chiaki-ng, Sources/CChiaki)")
set(DEPS "" CACHE PATH "Prefix with Opus, Mbed TLS, curl, json-c, miniupnpc and libevent for Windows")
set(CHIAKI ${LANPLAY_DIR}/vendor/chiaki-ng)
set(TP ${CHIAKI}/third-party)
set(GEN ${LANPLAY_DIR}/apple/core/generated)

file(GLOB CHIAKI_SOURCES ${CHIAKI}/lib/src/*.c)
list(FILTER CHIAKI_SOURCES EXCLUDE REGEX "/(aia_openssl|ffmpegdecoder|pidecoder)\\.c$")

add_library(lanplaycore STATIC
  ${CHIAKI_SOURCES}
  ${GEN}/takion.pb.c
  ${CHIAKI}/lib/src/remote/holepunch.c ${CHIAKI}/lib/src/remote/rudp.c ${CHIAKI}/lib/src/remote/rudpsendbuffer.c
  ${LANPLAY_DIR}/Sources/CChiaki/bridge.c
  ${TP}/nanopb/pb_common.c ${TP}/nanopb/pb_decode.c ${TP}/nanopb/pb_encode.c
  ${TP}/jerasure/src/cauchy.c ${TP}/jerasure/src/galois.c ${TP}/jerasure/src/jerasure.c
  ${TP}/jerasure/src/liberation.c ${TP}/jerasure/src/reed_sol.c
  ${TP}/gf-complete/src/gf.c ${TP}/gf-complete/src/gf_cpu.c ${TP}/gf-complete/src/gf_general.c
  ${TP}/gf-complete/src/gf_method.c ${TP}/gf-complete/src/gf_rand.c ${TP}/gf-complete/src/gf_w4.c
  ${TP}/gf-complete/src/gf_w8.c ${TP}/gf-complete/src/gf_w16.c ${TP}/gf-complete/src/gf_w32.c
  ${TP}/gf-complete/src/gf_w64.c ${TP}/gf-complete/src/gf_w128.c ${TP}/gf-complete/src/gf_wgen.c)

target_include_directories(lanplaycore PRIVATE
  ${GEN} ${GEN}/include
  ${CHIAKI}/lib/include ${CHIAKI}/lib/src
  ${LANPLAY_DIR}/Sources/CChiaki/include
  ${TP}/nanopb ${TP}/jerasure/include ${TP}/gf-complete/include
  ${DEPS}/include ${DEPS}/include/opus)

# Windows 10+ APIs; curl and libevent linked statically.
target_compile_definitions(lanplaycore PRIVATE CHIAKI_LIB_ENABLE_MBEDTLS CURL_STATICLIB MINIUPNP_STATICLIB _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN)
target_compile_options(lanplaycore PRIVATE -w -include ${CMAKE_CURRENT_SOURCE_DIR}/mbedtls_compat.h)

install(TARGETS lanplaycore ARCHIVE DESTINATION lib)
install(FILES ${LANPLAY_DIR}/Sources/CChiaki/include/lanplay_bridge.h DESTINATION include)
