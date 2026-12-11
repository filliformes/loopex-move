# loopex_hosted: the Loopex engine as a static library for Spatif, plus lx_offline, an offline test.
#   cmake -S overtake-shell/hosted -B <build> -G Ninja -DCMAKE_BUILD_TYPE=Release   (MSVC: from a vcvars64 prompt)
# The Move build (overtake-shell/scripts/build.sh) does not use this file and is not affected by it.
cmake_minimum_required(VERSION 3.16)
project(loopex_hosted C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(LX_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../src)
set(LX_VENDOR ${CMAKE_CURRENT_SOURCE_DIR}/../vendor)

add_library(loopex_hosted STATIC
  ${LX_SRC}/loopex.c ${LX_SRC}/palette_fx.c ${LX_SRC}/warps_data.c
  ${LX_SRC}/fx_clouds.cc ${LX_SRC}/pitch_shift.cc
  loopex_hosted.c)
target_include_directories(loopex_hosted
  PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include ${LX_SRC}
          # vendor headers for the C++ files only (signalsmith/ has a common.h that would shadow system headers in C)
          $<$<COMPILE_LANGUAGE:CXX>:${LX_VENDOR}/clouds_engine ${LX_VENDOR}/signalsmith ${LX_VENDOR}/signalsmith/include ${LX_VENDOR}/signalsmith-stretch>)
target_compile_definitions(loopex_hosted PRIVATE LOOPEX_HOSTED=1 _USE_MATH_DEFINES)

if(MSVC)
  target_sources(loopex_hosted PRIVATE lx_compat_win.c)
  target_compile_definitions(loopex_hosted PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
  # /fp:precise (default) on purpose: the engine's x!=x NaN guards must survive (the Move build uses -fno-finite-math-only)
  target_compile_options(loopex_hosted PRIVATE
    $<$<COMPILE_LANGUAGE:C>:/std:c11 /experimental:c11atomics> /utf-8)
  # Engine and vendor sources are the Move's code, unchanged: its double->float / size_t->int narrowing (C4244/4267/4305)
  # and an unnamed struct in a cast (C4116) are deliberate and harmless; only our own files are held to /W4.
  set_source_files_properties(${LX_SRC}/warps_data.c ${LX_SRC}/loopex.c ${LX_SRC}/palette_fx.c ${LX_SRC}/fx_clouds.cc ${LX_SRC}/pitch_shift.cc
    PROPERTIES COMPILE_OPTIONS "/W3;/wd4244;/wd4267;/wd4305;/wd4116")
  set_source_files_properties(loopex_hosted.c lx_compat_win.c PROPERTIES COMPILE_OPTIONS /W4)   # our own files: stricter
else()
  target_compile_options(loopex_hosted PRIVATE -O3 -Wall -Wno-misleading-indentation -fno-finite-math-only
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti>)
  find_package(Threads REQUIRED)
  target_link_libraries(loopex_hosted PUBLIC Threads::Threads m)
endif()

add_executable(lx_offline lx_offline.c)
target_link_libraries(lx_offline PRIVATE loopex_hosted)
if(MSVC)
  target_compile_definitions(lx_offline PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(lx_offline PRIVATE /W4)
else()
  target_compile_options(lx_offline PRIVATE -Wall -Wextra)
endif()

# lx_stress: set/get_param from another thread against a running render, worst-case CPU, denormals, transport edge cases
add_executable(lx_stress lx_stress.c)
target_link_libraries(lx_stress PRIVATE loopex_hosted)
if(MSVC)
  target_compile_definitions(lx_stress PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(lx_stress PRIVATE /W4 /std:c11 /experimental:c11atomics)
else()
  target_compile_options(lx_stress PRIVATE -Wall -Wextra)
endif()
