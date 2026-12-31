# Pure Native Switch Hardware Layer (Deko3D RHI, FontAtlas, AudioDecoder [OGG/WAV only],
# AudrenMixer, AppletLifecycle, SharedFontService, SwitchSwkbd)

set(WINTER_RHI_AUDIO_SOURCES
  "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/AppletLifecycle.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/SharedFontService.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/SwitchSwkbd.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/rhi/Deko3dBackend.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/rhi/FontAtlas.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/audio/AudioDecoder.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/audio/AudrenMixer.cpp"
)

add_library(winter_rhi_audio STATIC ${WINTER_RHI_AUDIO_SOURCES})
target_include_directories(winter_rhi_audio PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(winter_rhi_audio PRIVATE winter_warnings PUBLIC winter_core)

if(NINTENDO_SWITCH)
  target_include_directories(winter_rhi_audio SYSTEM PUBLIC ${WINTER_SWITCH_INCLUDE_DIRS})
  target_link_directories(winter_rhi_audio PUBLIC ${WINTER_SWITCH_LINK_DIRS})
  target_link_libraries(winter_rhi_audio
    PUBLIC
      freetype
      vorbisidec
      ogg
      deko3d
      nx
  )
  list(APPEND WINTER_EXTRA_SWITCH_LIBS winter_rhi_audio)
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(WINTER_FREETYPE REQUIRED IMPORTED_TARGET freetype2)
  pkg_check_modules(WINTER_VORBISFILE REQUIRED IMPORTED_TARGET vorbisfile)

  target_link_libraries(winter_rhi_audio
    PUBLIC
      PkgConfig::WINTER_FREETYPE
      PkgConfig::WINTER_VORBISFILE
      Threads::Threads
  )

  if(WINTER_BUILD_TESTS)
    add_executable(test_rhi_audio "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_rhi_audio.cpp")
    target_compile_definitions(test_rhi_audio PRIVATE
      WINTER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_link_libraries(test_rhi_audio PRIVATE winter_warnings winter_rhi_audio Threads::Threads)
    add_test(NAME RhiAudioTests COMMAND test_rhi_audio)
  endif()
endif()
