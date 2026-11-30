FetchContent_Declare(
    sdlsound_content
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    URL https://github.com/icculus/SDL_sound/archive/3a41c3de5b90355745333041b96e142ba8f5fbdf.tar.gz
    URL_HASH SHA1=18d2473ec9db3c8a41011032400cb8ad92a9f152
)

FetchContent_GetProperties(sdlsound_content)
if(NOT sdlsound_content)
  FetchContent_Populate(sdlsound_content)
  if(PSP)
    # Ogg Vorbis through Tremor (integer) instead of stb_vorbis (float): see Engine/platform/psp/SDL_sound_vorbis_tremor.c
    # keep SDL_sound's stb_vorbis decoder as SDL_sound_vorbis_stb.c (included by ours for A/B tests)
    if(NOT EXISTS ${sdlsound_content_SOURCE_DIR}/src/SDL_sound_vorbis_stb.c)
      configure_file(${sdlsound_content_SOURCE_DIR}/src/SDL_sound_vorbis.c
                     ${sdlsound_content_SOURCE_DIR}/src/SDL_sound_vorbis_stb.c COPYONLY)
    endif()
    configure_file(${CMAKE_CURRENT_LIST_DIR}/../Engine/platform/psp/SDL_sound_vorbis_tremor.c
                   ${sdlsound_content_SOURCE_DIR}/src/SDL_sound_vorbis.c COPYONLY)
  endif()
  set(SDLSOUND_BUILD_SHARED off CACHE BOOL "no shared")
  set(SDLSOUND_BUILD_TEST off CACHE BOOL "no tests")
  set(SDLSOUND_BUILD_STATIC on CACHE BOOL "static")
  set(SDLSOUND_BUILD_DOCS off CACHE BOOL "Build documentation")

  # see why we need to manually enable here: https://github.com/icculus/SDL_sound/issues/19#issuecomment-1079263491
  set(SDLSOUND_DECODER_MIDI on CACHE BOOL "")

  message("Including SDL2_sound ...")
  message("SDL2_DIR: ${SDL2_DIR}")
  message("sdl2_content_SOURCE_DIR: ${sdl2_content_SOURCE_DIR}")
  add_subdirectory(${sdlsound_content_SOURCE_DIR} ${sdlsound_content_BINARY_DIR} EXCLUDE_FROM_ALL)
  if(PSP)
    target_link_libraries(SDL2_sound-static PUBLIC vorbisidec ogg)
  endif()
  include_directories(${sdlsound_content_SOURCE_DIR}/src/)
  add_library(sdl2_sound-interface INTERFACE)
  target_link_libraries(sdl2_sound-interface INTERFACE SDL2_sound-static)
  add_library(SDL2_sound::SDL2_sound ALIAS sdl2_sound-interface)
endif()
