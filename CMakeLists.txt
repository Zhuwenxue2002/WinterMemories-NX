cmake_minimum_required(VERSION 3.21)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" WINTER_VERSION_LINES LIMIT_COUNT 1)
list(GET WINTER_VERSION_LINES 0 WINTER_VERSION_RAW)
string(STRIP "${WINTER_VERSION_RAW}" WINTER_APP_VERSION)
if("${WINTER_APP_VERSION}" STREQUAL "")
  message(FATAL_ERROR "VERSION file is empty or invalid")
endif()

project(WinterMemories VERSION ${WINTER_APP_VERSION} LANGUAGES C CXX)
add_compile_definitions(WINTER_APP_VERSION="${WINTER_APP_VERSION}")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(WINTER_BUILD_TESTS "Build headless host C++ unit tests (ASan/UBSan/Release)" ON)
set(WINTER_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

# Strict compiler warnings interface for all WinterMemories native targets
add_library(winter_warnings INTERFACE)
target_compile_options(winter_warnings INTERFACE -Wall -Wextra -Werror)

if(NINTENDO_SWITCH)
  if(DEFINED DEVKITPRO AND NOT "${DEVKITPRO}" STREQUAL "")
    set(WINTER_DEVKITPRO_INIT "${DEVKITPRO}")
  elseif(DEFINED ENV{DEVKITPRO} AND NOT "$ENV{DEVKITPRO}" STREQUAL "")
    set(WINTER_DEVKITPRO_INIT "$ENV{DEVKITPRO}")
  else()
    set(WINTER_DEVKITPRO_INIT "/opt/devkitpro")
  endif()
  set(DEVKITPRO "${WINTER_DEVKITPRO_INIT}" CACHE PATH "Path to devkitPro installation" FORCE)

  set(WINTER_SWITCH_INCLUDE_DIRS
    "${DEVKITPRO}/portlibs/switch/include"
    "${DEVKITPRO}/portlibs/switch/include/freetype2"
    "${DEVKITPRO}/portlibs/switch/include/harfbuzz"
    "${DEVKITPRO}/libnx/include"
  )
  set(WINTER_SWITCH_LINK_DIRS
    "${DEVKITPRO}/portlibs/switch/lib"
    "${DEVKITPRO}/libnx/lib"
  )
  # Pure native Switch static portlibs wrapped in --start-group/--end-group.
  # libmpg123 is BANNED (1,262/1,262 audio assets are encrypted Vorbis OGG `.rpgmvo`).
  # ZERO SDL2, OpenGL ES, EGL or ImGui.
  set(WINTER_SWITCH_PORTLIBS
    png16
    turbojpeg
    vorbisidec
    ogg
    freetype
    harfbuzz
    bz2
    z
    deko3d
    nx
    m
  )
else()
  find_package(Threads REQUIRED)
  if(WINTER_BUILD_TESTS)
    enable_testing()
  endif()
endif()

# 1. Core library (C++23 containers, crash-safe AtomicFile + RFC 8259 JSON, Endian, Log, ONX1 UsbTelemetry)
add_library(winter_core STATIC
  src/core/Log.cpp
  src/core/UsbTelemetry.cpp
)
option(WINTER_SD_LOG "Enable runtime SD diagnostics" OFF)
if(WINTER_SD_LOG)
  if(NINTENDO_SWITCH AND CMAKE_BUILD_TYPE STREQUAL "Debug")
    # Keep optimized stack frames on Switch while retaining debug symbols and assertions.
    target_compile_options(winter_warnings INTERFACE -O2 -g)
  endif()
  target_sources(winter_core PRIVATE src/core/SdLog.cpp)
  target_compile_definitions(winter_core PUBLIC WINTER_SD_LOG=1)
endif()
target_include_directories(winter_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(winter_core PRIVATE winter_warnings)
if(NINTENDO_SWITCH)
  target_include_directories(winter_core SYSTEM PUBLIC ${WINTER_SWITCH_INCLUDE_DIRS})
  target_link_directories(winter_core PUBLIC ${WINTER_SWITCH_LINK_DIRS})
else()
  target_link_libraries(winter_core PUBLIC Threads::Threads)
endif()

# 2. Pure native Switch hardware layer (Deko3D RHI, FontAtlas, AudrenMixer, AudioDecoder,
#    AppletLifecycle, SharedFontService, SwitchSwkbd)
set(WINTER_EXTRA_SWITCH_LIBS "")
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rhi_audio.cmake)

# 3. Standalone reusable UI kit (zero engine dependencies; Theme.hpp + UiKit.{hpp,cpp})
add_library(winter_ui_kit STATIC
  src/ui/UiKit.cpp
)
target_include_directories(winter_ui_kit PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(winter_ui_kit PRIVATE winter_warnings PUBLIC winter_rhi_audio winter_core)
if(NINTENDO_SWITCH)
  list(APPEND WINTER_EXTRA_SWITCH_LIBS winter_ui_kit)
endif()

# 4. Phase 1+2 extension point: RpgmvVfs + QuickJS-ng MV runtime.
#    cmake/mv_runtime.cmake defines winter_vfs / winter_mv (+ third-party qjs) and appends the
#    project archives to WINTER_EXTRA_SWITCH_LIBS.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/mv_runtime.cmake")
  include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/mv_runtime.cmake)
endif()

# 5. Switch direct-boot executable (or headless host unit tests)
if(NINTENDO_SWITCH)
  add_executable(winter_switch "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
  set_target_properties(winter_switch PROPERTIES OUTPUT_NAME "WinterMemories")
  target_include_directories(winter_switch PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_include_directories(winter_switch SYSTEM PRIVATE ${WINTER_SWITCH_INCLUDE_DIRS})
  target_link_directories(winter_switch PRIVATE ${WINTER_SWITCH_LINK_DIRS})
  target_link_libraries(winter_switch
    PRIVATE
      winter_warnings
      -Wl,--start-group
      ${WINTER_EXTRA_SWITCH_LIBS}
      winter_core
      ${WINTER_SWITCH_PORTLIBS}
      -Wl,--end-group
  )
elseif(WINTER_BUILD_TESTS)
  add_executable(test_foundation tests/test_foundation.cpp)
  target_compile_definitions(test_foundation PRIVATE
    WINTER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
  )
  target_link_libraries(test_foundation PRIVATE winter_warnings winter_core winter_ui_kit Threads::Threads)
  add_test(NAME FoundationTests COMMAND test_foundation)
endif()

if(WINTER_SD_LOG AND WINTER_BUILD_TESTS AND NOT NINTENDO_SWITCH)
  add_executable(test_sd_log tests/test_sd_log.cpp)
  target_link_libraries(test_sd_log PRIVATE winter_warnings winter_core)
  add_test(NAME SdLogTests COMMAND test_sd_log)
endif()
