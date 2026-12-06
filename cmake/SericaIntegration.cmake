# SPDX-License-Identifier: GPL-3.0-or-later
option(SELENIS_WITH_SERICA "Enable the installed Serica E-mote provider" ON)

target_sources(selenis_core PRIVATE
  emote/src/emote_backend.cpp
  emote/src/emote_surface.cpp
  emote/src/layer_emote_owner.cpp)

set(SELENIS_HAS_SERICA ${SELENIS_WITH_SERICA})
if(SELENIS_WITH_SERICA)
  if(SELENIS_GLES_RENDERER)
    find_package(Serica CONFIG REQUIRED COMPONENTS Motion Gles)
  else()
    find_package(Serica CONFIG REQUIRED COMPONENTS Motion)
  endif()
  target_sources(selenis_core PRIVATE
    emote/src/lua_emote_player.cpp emote/src/psb_host.cpp emote/src/serica_producer.cpp)
  target_sources(selenis_core PRIVATE emote/src/serica_api.cpp)
  if(ANDROID)
    target_link_libraries(selenis_core PUBLIC Serica::Headers PRIVATE ${CMAKE_DL_LIBS})
  else()
    target_link_libraries(selenis_core PUBLIC Serica::Motion)
  endif()
  target_compile_definitions(selenis_core PUBLIC SELENIS_HAS_SERICA=1)
else()
  target_compile_definitions(selenis_core PUBLIC SELENIS_HAS_SERICA=0)
endif()
