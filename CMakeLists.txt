cmake_minimum_required(VERSION 3.20)
project(Selenis VERSION 0.1.2 LANGUAGES C CXX)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
option(SELENIS_SANITIZERS "Instrument synthetic tests with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(SELENIS_GLES_RENDERER "Build explicit offscreen EGL/OpenGL ES renderer and pixel checks" OFF)
option(SELENIS_FREETYPE "Build resource-only plain FreeType font backend" OFF)
option(SELENIS_JPEG "Build bounded JPEG image decoder using platform libjpeg" OFF)
option(SELENIS_PNG_LIBDEFLATE "Use bundled libdeflate for bounded PNG pixel decompression" ON)
option(SELENIS_HLSL "Build optional in-process HLSL to GLES compiler using glslang and SPIRV-Cross" OFF)
option(SELENIS_VIDEO_FFMPEG "Build optional bounded in-process FFmpeg video decoder" OFF)
if(SELENIS_HLSL AND NOT SELENIS_GLES_RENDERER)
  message(FATAL_ERROR "SELENIS_HLSL requires the actual GLES renderer.")
endif()

if(SELENIS_SANITIZERS)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" OR WIN32)
    message(FATAL_ERROR "This sanitizer configuration requires a GNU/Clang Unix host; Windows is unverified.")
  endif()
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined -fno-sanitize-recover=all)
endif()

set(LUA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua-5.1.5")
if(NOT EXISTS "${LUA_DIR}/src/lua.h")
  message(FATAL_ERROR "The pinned third-party source is missing from this checkout.")
endif()
set(LUA_NAMES lapi lcode ldebug ldo ldump lfunc lgc llex lmem lobject
  lopcodes lparser lstate lstring ltable ltm lundump lvm lzio lauxlib
  lbaselib ldblib liolib lmathlib loslib ltablib lstrlib loadlib linit)
foreach(name IN LISTS LUA_NAMES)
  list(APPEND LUA_SOURCES "${LUA_DIR}/src/${name}.c")
endforeach()
if(ANDROID)
  # Lua 5.1 strings are allocated with payload after the TString header.
  # Use the recorded length when scanning weak modes on Bionic.
  file(READ "${LUA_DIR}/src/lgc.c" lua_gc_source)
  set(lua_gc_original [=[    weakkey = (strchr(svalue(mode), 'k') != NULL);
    weakvalue = (strchr(svalue(mode), 'v') != NULL);]=])
  string(FIND "${lua_gc_source}" "${lua_gc_original}" lua_gc_match)
  if(lua_gc_match LESS 0)
    message(FATAL_ERROR "Unrecognized pinned Lua GC source")
  endif()
  string(REPLACE "${lua_gc_original}" [=[    const char *flags = svalue(mode);
    const size_t length = tsvalue(mode)->len;
    size_t offset;
    for (offset = 0; offset < length && flags[offset] != '\0'; ++offset) {
      weakkey |= flags[offset] == 'k';
      weakvalue |= flags[offset] == 'v';
    }]=] lua_gc_source "${lua_gc_source}")
  set(lua_gc_file "${CMAKE_CURRENT_BINARY_DIR}/lua_android/lgc.c")
  file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lua_android")
  file(CONFIGURE OUTPUT "${lua_gc_file}" CONTENT "${lua_gc_source}" @ONLY)
  list(REMOVE_ITEM LUA_SOURCES "${LUA_DIR}/src/lgc.c")
  list(APPEND LUA_SOURCES "${lua_gc_file}")
endif()
add_library(selenis_lua51 STATIC ${LUA_SOURCES})
target_include_directories(selenis_lua51 PUBLIC "$<BUILD_INTERFACE:${LUA_DIR}/src>")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  # Lua 5.1 integer table lookup assumes two's-complement index arithmetic.
  target_compile_options(selenis_lua51 PRIVATE -fwrapv)
endif()
if(UNIX)
  target_compile_definitions(selenis_lua51 PRIVATE LUA_USE_MKSTEMP)
  target_link_libraries(selenis_lua51 PUBLIC m)
endif()
set(SHA1_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sha1")
if(NOT EXISTS "${SHA1_DIR}/sha1.hpp")
  message(FATAL_ERROR "The pinned third-party source is missing from this checkout.")
endif()
add_library(selenis_sha1 INTERFACE)
target_include_directories(selenis_sha1 SYSTEM INTERFACE "$<BUILD_INTERFACE:${SHA1_DIR}>")
find_package(Iconv REQUIRED)
find_package(Threads REQUIRED)
set(PNG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lodepng")
if(NOT EXISTS "${PNG_DIR}/lodepng.h")
  message(FATAL_ERROR "The pinned third-party source is missing from this checkout.")
endif()
add_library(selenis_png STATIC "${PNG_DIR}/lodepng.cpp")
target_include_directories(selenis_png SYSTEM PUBLIC "$<BUILD_INTERFACE:${PNG_DIR}>")
target_include_directories(selenis_png PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(selenis_png PUBLIC LODEPNG_NO_COMPILE_DISK PRIVATE SELENIS_PNG_PAETH_SIMD=1)
if(MINGW)
  # Keep PNG row reconstruction optimized in Release hosts that build the
  # larger Runtime at a lower optimization level.
  target_compile_options(selenis_png PRIVATE $<$<CONFIG:Release>:-O3>)
endif()
set(PEGTL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pegtl")
if(NOT EXISTS "${PEGTL_DIR}/include/tao/pegtl.hpp")
  message(FATAL_ERROR "The pinned third-party source is missing from this checkout.")
endif()
add_library(selenis_pegtl INTERFACE)
target_include_directories(selenis_pegtl SYSTEM INTERFACE "$<BUILD_INTERFACE:${PEGTL_DIR}/include>")
set(WAV_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dr_wav")
if(NOT EXISTS "${WAV_DIR}/dr_wav.h")
  message(FATAL_ERROR "The pinned third-party source is missing from this checkout.")
endif()
add_library(selenis_wav INTERFACE)
target_include_directories(selenis_wav SYSTEM INTERFACE "$<BUILD_INTERFACE:${WAV_DIR}>")
set(VORBIS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb_vorbis")
if(NOT EXISTS "${VORBIS_DIR}/stb_vorbis.c")
  message(FATAL_ERROR "The pinned third-party source is missing from this checkout.")
endif()
add_library(selenis_vorbis STATIC src/vorbis_codec.c)
target_include_directories(selenis_vorbis SYSTEM PUBLIC "$<BUILD_INTERFACE:${VORBIS_DIR}>")
target_compile_definitions(selenis_vorbis PRIVATE STB_VORBIS_NO_STDIO STB_VORBIS_NO_PUSHDATA_API)
if(UNIX)
  target_link_libraries(selenis_vorbis PUBLIC m)
endif()
add_library(selenis_core STATIC src/contracts.cpp src/resources.cpp src/packs.cpp src/encoding.cpp src/random.cpp src/png_comments.cpp src/images.cpp src/surfaces.cpp src/magic_paths.cpp src/commands.cpp src/logging.cpp src/events.cpp src/values.cpp src/variables.cpp src/variable_commands.cpp src/scripts.cpp src/asb.cpp src/iet.cpp src/expressions.cpp src/runtime.cpp)
if(ANDROID)
  target_link_libraries(selenis_core PRIVATE z)
  target_compile_definitions(selenis_core PRIVATE SELENIS_PNG_SYSTEM_ZLIB=1)
else()
  find_package(ZLIB QUIET)
  if(ZLIB_FOUND)
    target_link_libraries(selenis_core PRIVATE ZLIB::ZLIB)
    target_compile_definitions(selenis_core PRIVATE SELENIS_PNG_SYSTEM_ZLIB=1)
  endif()
endif()

target_sources(selenis_core PRIVATE src/lua_traceback.c src/lua_load_checkpoint.cpp src/lua_table_rollback.c)
if(SELENIS_PNG_LIBDEFLATE)
  include(cmake/PngInflate.cmake)
  selenis_add_png_inflate()
endif()
option(SELENIS_STRICT_CAPACITY_AUDIT "Use historical small budgets for explicit exhaustion fixtures" OFF)
if(SELENIS_STRICT_CAPACITY_AUDIT)
  target_compile_definitions(selenis_core PUBLIC SELENIS_STRICT_CAPACITY_AUDIT=1)
endif()
target_sources(selenis_core PRIVATE src/render_types.cpp src/scene.cpp src/cpu_renderer.cpp src/input.cpp src/key_input.cpp src/font_cache.cpp src/layer_commands.cpp)
target_sources(selenis_core PRIVATE src/default_sound_commands.cpp)
target_sources(selenis_core PRIVATE src/text_marker.cpp)
target_sources(selenis_core PRIVATE src/sound_resources.cpp)
target_sources(selenis_core PRIVATE src/portable_script.cpp src/portable_script_wire.cpp)
target_sources(selenis_core PRIVATE src/portable_audio.cpp src/portable_audio_wire.cpp)
target_sources(selenis_core PRIVATE src/layer_pixel_edit.cpp)
target_sources(selenis_core PRIVATE src/portable_images.cpp src/portable_scene.cpp)
target_sources(selenis_core PRIVATE src/portable_font.cpp src/portable_text.cpp src/portable_text_wire.cpp)
target_sources(selenis_core PRIVATE src/portable_slot.cpp src/portable_random.cpp src/portable_random_wire.cpp)
target_sources(selenis_core PRIVATE src/runtime_slot_state.cpp src/slot_store.cpp src/slot_images.cpp)
target_sources(selenis_core PRIVATE src/layer_event_registry.cpp src/layer_hit.cpp src/layer_transform.cpp src/layer_matrix_cache.cpp)
target_sources(selenis_core PRIVATE src/layer_timeline.cpp src/portable_layer_timeline.cpp src/sound_command.cpp)
target_sources(selenis_core PRIVATE src/scene_transition.cpp)
target_sources(selenis_core PRIVATE src/audio_decoder.cpp src/audio.cpp src/audio_fades.cpp src/wt_commands.cpp)
target_sources(selenis_core PRIVATE src/avoid_configuration.cpp)
target_sources(selenis_core PRIVATE src/file_packs.cpp src/game_inspection.cpp)
target_sources(selenis_core PRIVATE src/directory_resources.cpp)
target_sources(selenis_core PRIVATE src/video_decoder.cpp src/video_service.cpp src/video_commands.cpp)
if(SELENIS_VIDEO_FFMPEG)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
  if(ANDROID)
    set(SELENIS_ANDROID_FFMPEG_LIBRARIES)
    foreach(component avformat avcodec avutil swscale swresample)
      find_library(SELENIS_ANDROID_${component}_LIBRARY NAMES ${component}
        PATHS ${FFMPEG_LIBRARY_DIRS} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
      list(APPEND SELENIS_ANDROID_FFMPEG_LIBRARIES "${SELENIS_ANDROID_${component}_LIBRARY}")
    endforeach()
    set_property(TARGET PkgConfig::FFMPEG PROPERTY INTERFACE_LINK_LIBRARIES "${SELENIS_ANDROID_FFMPEG_LIBRARIES}")
  endif()
  target_compile_definitions(selenis_core PRIVATE SELENIS_VIDEO_FFMPEG=1)
  target_link_libraries(selenis_core PRIVATE PkgConfig::FFMPEG)
  list(APPEND CMAKE_BUILD_RPATH ${FFMPEG_LIBRARY_DIRS})
endif()
target_sources(selenis_core PRIVATE src/debug_skip.cpp src/memory_state.cpp)
target_sources(selenis_core PRIVATE src/skip_commands.cpp)
target_sources(selenis_core PRIVATE src/read_tracking.cpp)
target_sources(selenis_core PRIVATE src/exec_commands.cpp)
target_sources(selenis_core PRIVATE src/host_services.cpp src/variable_state.cpp)
target_sources(selenis_core PRIVATE src/lua_resource_io.cpp src/isolated_file_store.cpp src/lua_system_services.cpp src/lua_pluto.cpp)
target_sources(selenis_core PRIVATE src/resource_file_service.cpp src/variable_persistence.cpp src/system_configuration.cpp)
target_sources(selenis_core PRIVATE src/ini.cpp src/resource_file.cpp src/file_timestamp.cpp src/startup_state.cpp)
target_sources(selenis_core PRIVATE src/layer_property_owner.cpp src/layer_group_owner.cpp src/layer_gpu_owner.cpp src/surface_source_owner.cpp src/ordinary_mask_transition.cpp src/ordinary_layer_cache.cpp)
target_sources(selenis_core PRIVATE src/ui_slider.cpp src/backlog_view.cpp src/input_ui_commands.cpp)
target_sources(selenis_core PRIVATE src/lifecycle_commands.cpp)
target_sources(selenis_core PRIVATE src/audio_wave_formats.cpp src/audio_vorbis.cpp)
target_sources(selenis_core PRIVATE src/key_events.cpp src/window_events.cpp)
target_sources(selenis_core PRIVATE src/macro_commands.cpp src/autosave_commands.cpp)
target_sources(selenis_core PRIVATE src/executable_parameters.cpp)
target_sources(selenis_core PRIVATE src/key_config.cpp)
target_sources(selenis_core PRIVATE src/automode_events.cpp)
target_sources(selenis_core PRIVATE src/mode_events.cpp)
target_sources(selenis_core PRIVATE src/general_ease.cpp src/owned_text.cpp src/text_layers.cpp src/stop_commands.cpp src/backlog.cpp)
target_sources(selenis_core PRIVATE src/dialog_commands.cpp)
target_sources(selenis_core PRIVATE src/anime_commands.cpp src/layer_shaders.cpp)
target_sources(selenis_core PRIVATE src/history_queries.cpp src/script_resume.cpp)
target_sources(selenis_core PRIVATE src/wait_commands.cpp src/mouse_commands.cpp src/font_layout.cpp)
target_sources(selenis_core PRIVATE src/layer_input.cpp src/deferred_events.cpp)
target_sources(selenis_core PRIVATE src/font_state.cpp src/freetype_font.cpp src/font_pixels.cpp src/observed_font_layout.cpp)
if(MSVC)
  set_source_files_properties(src/font_pixels.cpp src/observed_font_layout.cpp src/owned_text.cpp src/general_ease.cpp
    PROPERTIES COMPILE_OPTIONS "/fp:strict")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  set_source_files_properties(src/font_pixels.cpp src/observed_font_layout.cpp src/owned_text.cpp src/general_ease.cpp
    PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off;-frounding-math")
endif()
target_sources(selenis_core PRIVATE src/image_loader.cpp src/ordinary_masks.cpp src/layer_tree.cpp src/portable_layer_tree.cpp)
if(SELENIS_JPEG)
  find_package(JPEG REQUIRED)
  add_library(selenis_jpeg INTERFACE)
  target_link_libraries(selenis_jpeg INTERFACE JPEG::JPEG)
  if(EXISTS "${JPEG_INCLUDE_DIR}/${CMAKE_LIBRARY_ARCHITECTURE}/jconfig.h")
    target_include_directories(selenis_jpeg SYSTEM INTERFACE "$<BUILD_INTERFACE:${JPEG_INCLUDE_DIR}/${CMAKE_LIBRARY_ARCHITECTURE}>")
  endif()
  target_sources(selenis_core PRIVATE src/jpeg_pod.c)
  target_compile_definitions(selenis_core PUBLIC SELENIS_JPEG=1)
  target_link_libraries(selenis_core PRIVATE selenis_jpeg)
endif()
if(SELENIS_FREETYPE)
  find_package(Freetype REQUIRED)
  target_compile_definitions(selenis_core PUBLIC SELENIS_FREETYPE=1)
  target_link_libraries(selenis_core PRIVATE Freetype::Freetype)
endif()
target_compile_features(selenis_core PUBLIC cxx_std_17)
target_include_directories(selenis_core PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/emote/include>"
  "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_include_directories(selenis_core PRIVATE emote/src)
if(ANDROID)
  find_path(SELENIS_FAST_FLOAT_INCLUDE_DIR fast_float/fast_float.h REQUIRED)
  target_include_directories(selenis_core SYSTEM PRIVATE "${SELENIS_FAST_FLOAT_INCLUDE_DIR}")
endif()
include(cmake/SericaIntegration.cmake)
target_sources(selenis_core PRIVATE src/conditional_commands.cpp src/native_bow_serializer.cpp)
target_link_libraries(selenis_core PRIVATE selenis_lua51 selenis_sha1 selenis_png selenis_pegtl selenis_wav selenis_vorbis Iconv::Iconv Threads::Threads)
if(MSVC)
  target_compile_options(selenis_core PRIVATE /W4 /permissive-)
else()
  target_compile_options(selenis_core PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_library(Selenis::Core ALIAS selenis_core)
add_executable(selenis src/main.cpp)
set_target_properties(selenis PROPERTIES OUTPUT_NAME selenis)
target_link_libraries(selenis PRIVATE selenis_core)
add_executable(selenis_debug_host src/debug_host.cpp src/debug_audio.cpp)
set_target_properties(selenis_debug_host PROPERTIES OUTPUT_NAME selenis_debug_host)
target_link_libraries(selenis_debug_host PRIVATE selenis_core selenis_sha1)
if(WIN32)
  target_sources(selenis_debug_host PRIVATE src/win32_window.cpp src/win32_audio.cpp)
  target_link_libraries(selenis_debug_host PRIVATE ws2_32 ole32 uuid user32 gdi32 shell32)
endif()
target_sources(selenis_core PRIVATE src/hlsl_compiler.cpp)

if(SELENIS_GLES_RENDERER)
  add_library(selenis_gles STATIC src/gles_renderer.cpp)
  add_library(Selenis::Gles ALIAS selenis_gles)
  target_link_libraries(selenis_gles PUBLIC selenis_core)
  if(ANDROID)
    target_link_libraries(selenis_gles PRIVATE EGL GLESv2)
  else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(EGL REQUIRED IMPORTED_TARGET egl)
    pkg_check_modules(GLES2 REQUIRED IMPORTED_TARGET glesv2)
    target_link_libraries(selenis_gles PRIVATE PkgConfig::EGL PkgConfig::GLES2)
  endif()
  if(SELENIS_HLSL)
    find_package(Threads REQUIRED)
    find_package(SPIRV-Tools CONFIG REQUIRED)
    find_package(SPIRV-Tools-opt CONFIG REQUIRED)
    find_package(SPIRV-Tools-link CONFIG REQUIRED)
    if(NOT TARGET SPIRV-Tools AND TARGET SPIRV-Tools-static)
      add_library(SPIRV-Tools ALIAS SPIRV-Tools-static)
    endif()
    find_package(glslang CONFIG REQUIRED)
    find_package(spirv_cross_core CONFIG REQUIRED)
    find_package(spirv_cross_glsl CONFIG REQUIRED)
    target_compile_definitions(selenis_core PRIVATE SELENIS_HAS_HLSL=1)
    if(SELENIS_SANITIZERS)
      # Prebuilt glslang can omit RTTI required by UBSan's virtual-call checks.
      set_source_files_properties(src/hlsl_compiler.cpp PROPERTIES COMPILE_OPTIONS "-fno-sanitize=vptr")
    endif()
    target_link_libraries(selenis_core PRIVATE glslang::glslang glslang::SPIRV
      glslang::glslang-default-resource-limits SPIRV-Tools-opt spirv-cross-core spirv-cross-glsl selenis_pegtl)
  endif()
  target_link_libraries(selenis_debug_host PRIVATE selenis_gles)
  target_compile_definitions(selenis_debug_host PRIVATE SELENIS_DEBUG_GLES=1)
  if(NOT MSVC)
    target_compile_options(selenis_gles PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  if(SELENIS_HAS_SERICA AND ANDROID)
    target_include_directories(selenis_gles PRIVATE emote/src)
  elseif(SELENIS_HAS_SERICA)
    target_link_libraries(selenis_gles PRIVATE Serica::Gles)
  endif()
endif()

set(config_dir "${CMAKE_INSTALL_LIBDIR}/cmake/Selenis")
set_target_properties(selenis_core PROPERTIES EXPORT_NAME Core)
set(selenis_support selenis_lua51 selenis_png selenis_vorbis selenis_wav selenis_pegtl selenis_sha1)
if(TARGET selenis_jpeg)
  list(APPEND selenis_support selenis_jpeg)
endif()
install(TARGETS selenis_core ${selenis_support} EXPORT SelenisCoreTargets
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(EXPORT SelenisCoreTargets NAMESPACE Selenis:: DESTINATION "${config_dir}")
install(DIRECTORY include/selenis emote/include/selenis DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
        PATTERN "psb_host.hpp" EXCLUDE)
if(SELENIS_WITH_SERICA)
  install(FILES emote/include/selenis/psb_host.hpp DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/selenis")
endif()
if(TARGET selenis_gles)
  set_target_properties(selenis_gles PROPERTIES EXPORT_NAME Gles)
  install(TARGETS selenis_gles EXPORT SelenisGlesTargets ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
  install(EXPORT SelenisGlesTargets NAMESPACE Selenis:: DESTINATION "${config_dir}")
endif()
install(FILES LICENSE README.md DESTINATION "${CMAKE_INSTALL_DOCDIR}")
install(DIRECTORY third_party/ DESTINATION "${CMAKE_INSTALL_DOCDIR}/third_party"
        FILES_MATCHING PATTERN "*LICENSE*" PATTERN "*LICENCE*" PATTERN "*COPYING*" PATTERN "*NOTICE*"
        PATTERN "*license*" PATTERN "README*" PATTERN "readme*")
configure_package_config_file(cmake/SelenisConfig.cmake.in "${CMAKE_CURRENT_BINARY_DIR}/SelenisConfig.cmake"
                              INSTALL_DESTINATION "${config_dir}")
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/SelenisConfigVersion.cmake" COMPATIBILITY ExactVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/SelenisConfig.cmake" "${CMAKE_CURRENT_BINARY_DIR}/SelenisConfigVersion.cmake"
        DESTINATION "${config_dir}")

option(SELENIS_THIN_LTO "Build hot Selenis translation units with ThinLTO" OFF)
if(SELENIS_THIN_LTO)
  set_property(SOURCE
    src/scene.cpp
    src/text_layers.cpp
    src/owned_text.cpp
    src/layer_property_owner.cpp
    src/render_types.cpp
    src/font_cache.cpp
    src/runtime.cpp
    src/gles_renderer.cpp
    src/layer_event_registry.cpp
    src/scene_transition.cpp
    src/font_state.cpp
    src/text_marker.cpp
    src/layer_commands.cpp
    src/portable_font.cpp
    src/portable_text.cpp
    src/portable_text_wire.cpp
    src/video_commands.cpp
    src/runtime_slot_state.cpp
    src/ui_slider.cpp
    src/layer_gpu_owner.cpp
    src/layer_group_owner.cpp
    src/backlog_view.cpp
    src/stop_commands.cpp
    src/font_layout.cpp
    src/input_ui_commands.cpp
    src/wait_commands.cpp
    src/anime_commands.cpp
    src/font_pixels.cpp
    src/layer_tree.cpp
    src/freetype_font.cpp
    src/portable_layer_tree.cpp
    src/observed_font_layout.cpp
    emote/src/layer_emote_owner.cpp
    src/portable_scene.cpp
    src/portable_layer_timeline.cpp
    src/layer_timeline.cpp
    src/layer_input.cpp
    src/backlog.cpp
    src/commands.cpp
    APPEND PROPERTY COMPILE_OPTIONS -flto=thin)
endif()
