# SPDX-License-Identifier: GPL-3.0-or-later
function(selenis_add_png_inflate)
  include(FetchContent)
  if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
  endif()
  # The upstream project sets a 3.10 policy minimum. Scope its build options
  # to this dependency without altering the embedding application's cache.
  set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
  set(LIBDEFLATE_BUILD_STATIC_LIB ON)
  set(LIBDEFLATE_BUILD_SHARED_LIB OFF)
  set(LIBDEFLATE_COMPRESSION_SUPPORT OFF)
  set(LIBDEFLATE_DECOMPRESSION_SUPPORT ON)
  set(LIBDEFLATE_ZLIB_SUPPORT ON)
  set(LIBDEFLATE_GZIP_SUPPORT OFF)
  set(LIBDEFLATE_BUILD_GZIP OFF)
  set(LIBDEFLATE_BUILD_TESTS OFF)
  set(LIBDEFLATE_INSTALL OFF)
  FetchContent_Declare(selenis_png_libdeflate
    URL "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libdeflate/libdeflate-v1.27.tar.gz"
    URL_HASH SHA256=ba2050017be82bac2b18b0bb0e27f1991fc2365cbe5ad5582e05371c617ab1cb)
  FetchContent_MakeAvailable(selenis_png_libdeflate)
  set_target_properties(libdeflate_static PROPERTIES
    OUTPUT_NAME selenis_png_inflate EXPORT_NAME PngInflate PUBLIC_HEADER ""
    C_VISIBILITY_PRESET hidden)
  if(ANDROID)
    target_link_options(selenis_core INTERFACE "LINKER:--exclude-libs,libselenis_png_inflate.a")
  endif()
  target_link_libraries(selenis_core PRIVATE libdeflate_static)
  target_compile_definitions(selenis_core PRIVATE SELENIS_PNG_LIBDEFLATE=1)
  install(TARGETS libdeflate_static EXPORT SelenisCoreTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
endfunction()
