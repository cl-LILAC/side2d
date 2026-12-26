cmake_minimum_required(VERSION 3.19)
project(side2_vt_spike LANGUAGES C CXX)
include(FetchContent)
FetchContent_Declare(ghostty
  URL https://codeload.github.com/ghostty-org/ghostty/tar.gz/83fb95624b0439ee660c2679b43b38c8b63769cd
  URL_HASH SHA256=7759929eadaddf602d6fd5ad6b3403d854b91b7083975cd984bb525bc8275187)
# Upstream declares this as a cache option.
set(GHOSTTY_ZIG_BUILD_FLAGS "-j4" CACHE STRING "Bound nested Zig work" FORCE)
FetchContent_MakeAvailable(ghostty)
add_executable(vt_smoke vt_smoke.cpp)
target_compile_features(vt_smoke PRIVATE cxx_std_20)
target_link_libraries(vt_smoke PRIVATE ghostty-vt-static util)
