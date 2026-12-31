# Phase 1+2 (owned by the `runtime` worker):
#   - qjs            : third-party QuickJS-ng pure-C bytecode interpreter (zero JIT, no quickjs-libc)
#   - winter_vfs     : RpgmvCrypto + RpgmvVfs + MvImageDecoder + MvImageDecodeWorker
#   - winter_mv      : Native RPG Maker MV 1.6.1 runtime (Phase 2)
#   - test_mv_vfs    : host unit + clean_v104 real-asset VFS tests
#   - test_mv_render : host Canvas2D + FontRegistry + SoftwareRenderer tests (Phase 2)
#   - test_mv_runtime: host full MV engine unit/integration tests (Phase 2)
#   - winter_proof   : headless real-asset Gate 6 walkthrough & 745x400 PNG proof tool (Phase 2)
# Included from root CMakeLists.txt after cmake/rhi_audio.cmake.

set(WINTER_QJS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/quickjs")

# --- 1. QuickJS-ng (third party: warnings isolated, never -Werror'ed) -----------------------
add_library(qjs STATIC
  "${WINTER_QJS_DIR}/quickjs.c"
  "${WINTER_QJS_DIR}/libregexp.c"
  "${WINTER_QJS_DIR}/libunicode.c"
  "${WINTER_QJS_DIR}/dtoa.c"
)
set_target_properties(qjs PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS ON            # -std=gnu11 (computed goto dispatch, typeof)
  POSITION_INDEPENDENT_CODE ON
)
target_include_directories(qjs SYSTEM PUBLIC "${WINTER_QJS_DIR}")
target_compile_definitions(qjs PRIVATE NDEBUG)
target_compile_options(qjs PRIVATE -w -O3 -fno-strict-aliasing)
if(NINTENDO_SWITCH)
  target_include_directories(qjs SYSTEM PRIVATE ${WINTER_SWITCH_INCLUDE_DIRS})
  target_link_libraries(qjs PUBLIC m)
else()
  target_link_libraries(qjs PUBLIC m Threads::Threads)
endif()

# --- 2. winter_vfs --------------------------------------------------------------------------
add_library(winter_vfs STATIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src/vfs/RpgmvCrypto.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/vfs/RpgmvVfs.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/vfs/MvImageDecoder.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/vfs/MvImageDecodeWorker.cpp"
)
target_include_directories(winter_vfs PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(winter_vfs
  PRIVATE
    winter_warnings
  PUBLIC
    winter_rhi_audio
    winter_core
)

if(NINTENDO_SWITCH)
  target_include_directories(winter_vfs SYSTEM PUBLIC ${WINTER_SWITCH_INCLUDE_DIRS})
  target_link_directories(winter_vfs PUBLIC ${WINTER_SWITCH_LINK_DIRS})
  target_link_libraries(winter_vfs PUBLIC png16 turbojpeg z)
  list(APPEND WINTER_EXTRA_SWITCH_LIBS winter_vfs qjs)
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(WINTER_PNG REQUIRED IMPORTED_TARGET libpng)
  pkg_check_modules(WINTER_TURBOJPEG REQUIRED IMPORTED_TARGET libturbojpeg)
  target_link_libraries(winter_vfs
    PUBLIC
      PkgConfig::WINTER_PNG
      PkgConfig::WINTER_TURBOJPEG
      Threads::Threads
  )

  if(WINTER_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mv_vfs.cpp")
    add_executable(test_mv_vfs "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mv_vfs.cpp")
    target_compile_definitions(test_mv_vfs PRIVATE
      WINTER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_link_libraries(test_mv_vfs PRIVATE winter_warnings winter_vfs qjs Threads::Threads)
    add_test(NAME MvVfsTests COMMAND test_mv_vfs)
    set_tests_properties(MvVfsTests PROPERTIES TIMEOUT 1800)
  endif()
endif()

# --- 3. winter_mv (Phase 2: Native RPG Maker MV 1.6.1 runtime) ------------------------------
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/mv/MvCanvas2D.cpp"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/mv/MvRuntime.cpp")
  add_library(winter_mv STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mv/MvCanvas2D.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mv/MvSoftwareRenderer.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mv/MvTilemap.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mv/MvSaveStore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mv/MvInputFormBridge.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mv/MvPixiBridge.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mv/MvSceneExtractor.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mv/MvRuntime.cpp"
  )
  target_include_directories(winter_mv PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(winter_mv
    PRIVATE
      winter_warnings
    PUBLIC
      winter_vfs
      winter_rhi_audio
      winter_core
      qjs
  )

  if(NINTENDO_SWITCH)
    target_include_directories(winter_mv SYSTEM PUBLIC ${WINTER_SWITCH_INCLUDE_DIRS})
    target_link_directories(winter_mv PUBLIC ${WINTER_SWITCH_LINK_DIRS})
    list(APPEND WINTER_EXTRA_SWITCH_LIBS winter_mv)
  else()
    if(WINTER_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mv_render.cpp")
      add_executable(test_mv_render "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mv_render.cpp")
      target_compile_definitions(test_mv_render PRIVATE
        WINTER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
      )
      target_link_libraries(test_mv_render PRIVATE winter_warnings winter_mv Threads::Threads)
      add_test(NAME MvRenderTests COMMAND test_mv_render)
    endif()

    if(WINTER_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mv_runtime.cpp")
      add_executable(test_mv_runtime "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mv_runtime.cpp")
      target_compile_definitions(test_mv_runtime PRIVATE
        WINTER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
      )
      target_link_libraries(test_mv_runtime PRIVATE winter_warnings winter_mv Threads::Threads)
      add_test(NAME MvRuntimeTests COMMAND test_mv_runtime)
      set_tests_properties(MvRuntimeTests PROPERTIES TIMEOUT 1800)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/winter_proof_main.cpp")
      set(WINTER_PROOF_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/tools/winter_proof_main.cpp")
      if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/SwitchUiSkin.cpp")
        list(APPEND WINTER_PROOF_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/app/SwitchUiSkin.cpp")
      endif()
      if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/SwitchGamepadOverlay.cpp")
        list(APPEND WINTER_PROOF_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/app/SwitchGamepadOverlay.cpp")
      endif()
      if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/SwitchInputFusion.cpp")
        list(APPEND WINTER_PROOF_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/app/SwitchInputFusion.cpp")
      endif()
      add_executable(winter_proof ${WINTER_PROOF_SOURCES})
      target_compile_definitions(winter_proof PRIVATE
        WINTER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
      )
      target_link_libraries(winter_proof PRIVATE winter_warnings winter_mv winter_ui_kit Threads::Threads)
    endif()
  endif()
endif()

# --- 4. winter_app (Phase 3: Switch GPU/Audren/Input/Skin/WinterApp) ------------------------
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/MvDeko3dRenderer.cpp"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/MvAudrenSink.cpp"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/WinterApp.cpp")
  add_library(winter_app STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app/MvDeko3dRenderer.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app/MvAudrenSink.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app/SwitchInputFusion.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app/SwitchUiSkin.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app/SwitchGamepadOverlay.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app/WinterApp.cpp"
  )
  target_include_directories(winter_app PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(winter_app
    PRIVATE
      winter_warnings
    PUBLIC
      winter_mv
      winter_vfs
      winter_ui_kit
      winter_rhi_audio
      winter_core
  )

  if(NINTENDO_SWITCH)
    target_include_directories(winter_app SYSTEM PUBLIC ${WINTER_SWITCH_INCLUDE_DIRS})
    target_link_directories(winter_app PUBLIC ${WINTER_SWITCH_LINK_DIRS})
    list(APPEND WINTER_EXTRA_SWITCH_LIBS winter_app)
  else()
    if(WINTER_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_app_rhi_audio.cpp")
      add_executable(test_app_rhi_audio "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_app_rhi_audio.cpp")
      target_compile_definitions(test_app_rhi_audio PRIVATE
        WINTER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
      )
      target_link_libraries(test_app_rhi_audio PRIVATE winter_warnings winter_app Threads::Threads)
      add_test(NAME AppRhiAudioTests COMMAND test_app_rhi_audio)
      set_tests_properties(AppRhiAudioTests PROPERTIES TIMEOUT 600)
    endif()

    if(WINTER_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_winter_app.cpp")
      add_executable(test_winter_app "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_winter_app.cpp")
      target_compile_definitions(test_winter_app PRIVATE
        WINTER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
      )
      target_link_libraries(test_winter_app PRIVATE winter_warnings winter_app Threads::Threads)
      add_test(NAME WinterAppTests COMMAND test_winter_app)
      set_tests_properties(WinterAppTests PROPERTIES TIMEOUT 1800)
    endif()
  endif()
endif()
