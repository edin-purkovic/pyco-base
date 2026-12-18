# Third-party dependencies, built from the vendored sources. Their object files
# are folded into libpyco-base.a (see the root CMakeLists.txt); nothing here is
# linked by apps directly.

# The sanitizer's flags, in this directory's scope alone: SDL and SDL_mixer link no target of ours, so
# they do not take them through `pyco-sanitizer` as pyco base's own sources do. The set is the root's
# PYCO_SANITIZER_COMPILE_OPTIONS, said there once; empty with neither sanitizer on.
if(PYCO_SANITIZER_COMPILE_OPTIONS)
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:${PYCO_SANITIZER_COMPILE_OPTIONS}>")
endif()

# ---- SDL3 (static) -----------------------------------------------------------
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_UNINSTALL OFF CACHE BOOL "" FORCE)

# Subsystems we do not use. When one is off SDL still compiles stub API functions
# that return an error, so nothing fails to link - it just doesn't work at runtime.
# See docs/building.md before re-enabling or disabling more.
# SDL_RENDER is SDL's own 2D API. pyco base draws through SDL_GPU and, where there is no
# device, through its own rasteriser - so the only thing it was ever asked for was to put
# the ui software backend's finished image on the window. That is one blit, and pyco base
# does it itself now (application::_window_surface_*): SDL hands over the window
# framebuffer where the platform keeps one, and on Apple, which keeps none, the image is
# blitted onto a Metal layer of the window's own. SDL_METAL stays on for that layer - it
# is the video subsystem's, not the renderer's.
set(SDL_RENDER OFF CACHE BOOL "" FORCE)
set(SDL_HAPTIC OFF CACHE BOOL "" FORCE)      # legacy force feedback (wheels); gamepad rumble does not need it
set(SDL_CAMERA OFF CACHE BOOL "" FORCE)      # webcams
set(SDL_SENSOR OFF CACHE BOOL "" FORCE)      # device accelerometer/gyro (gamepad gyro is part of joystick)
set(SDL_POWER OFF CACHE BOOL "" FORCE)       # battery status
set(SDL_OPENGL OFF CACHE BOOL "" FORCE)      # GL context creation; SDL_GPU has no GL backend
set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
if(APPLE)
    set(SDL_VULKAN OFF CACHE BOOL "" FORCE)  # MoltenVK path of the GPU Vulkan backend; Metal is always preferred
endif()
if(NOT PYCO_GRAPHICS)
    # No graphics module: SDL_GPU and its Vulkan loader go too (stubs remain, nothing links
    # against them). SDL_METAL stays on Apple - the ui software backend's window layer is one.
    set(SDL_GPU OFF CACHE BOOL "" FORCE)
    set(SDL_VULKAN OFF CACHE BOOL "" FORCE)
else()
    set(SDL_GPU ON CACHE BOOL "" FORCE)
endif()
# Kept on purpose: SDL_AUDIO, SDL_JOYSTICK + SDL_HIDAPI (gamepad input), SDL_DIALOG
# (native file dialogs), offscreen/dummy video drivers (headless tests).

add_subdirectory(SDL3-3.4.20 EXCLUDE_FROM_ALL)

# ---- SDL3_mixer (static, no external decoders) --------------------------------
# The vendored tarball has no `external/` submodules, and we don't want any: the
# in-tree single-header decoders cover WAV / AIFF / VOC / AU / MP3 (dr_mp3) /
# FLAC (dr_flac) / OGG Vorbis (stb_vorbis). Everything that needs a separate
# library (mpg123, libFLAC, vorbisfile, Opus, WavPack, xmp, GME, MIDI) is off.
set(BUILD_SHARED_LIBS OFF)
set(SDLMIXER_VENDORED OFF CACHE BOOL "" FORCE)
set(SDLMIXER_DEPS_SHARED OFF CACHE BOOL "" FORCE)
set(SDLMIXER_STRICT OFF CACHE BOOL "" FORCE)
set(SDLMIXER_INSTALL OFF CACHE BOOL "" FORCE)
set(SDLMIXER_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDLMIXER_TESTS OFF CACHE BOOL "" FORCE)
set(SDLMIXER_WAVE ON CACHE BOOL "" FORCE)
set(SDLMIXER_AIFF ON CACHE BOOL "" FORCE)
set(SDLMIXER_VOC ON CACHE BOOL "" FORCE)
set(SDLMIXER_AU ON CACHE BOOL "" FORCE)
set(SDLMIXER_MP3 ON CACHE BOOL "" FORCE)
set(SDLMIXER_MP3_DRMP3 ON CACHE BOOL "" FORCE)
set(SDLMIXER_MP3_MPG123 OFF CACHE BOOL "" FORCE)
set(SDLMIXER_FLAC ON CACHE BOOL "" FORCE)
set(SDLMIXER_FLAC_DRFLAC ON CACHE BOOL "" FORCE)
set(SDLMIXER_FLAC_LIBFLAC OFF CACHE BOOL "" FORCE)
set(SDLMIXER_VORBIS_STB ON CACHE BOOL "" FORCE)
set(SDLMIXER_VORBIS_VORBISFILE OFF CACHE BOOL "" FORCE)
set(SDLMIXER_VORBIS_TREMOR OFF CACHE BOOL "" FORCE)
set(SDLMIXER_OPUS OFF CACHE BOOL "" FORCE)
set(SDLMIXER_WAVPACK OFF CACHE BOOL "" FORCE)
set(SDLMIXER_MOD OFF CACHE BOOL "" FORCE)
set(SDLMIXER_GME OFF CACHE BOOL "" FORCE)
set(SDLMIXER_MIDI OFF CACHE BOOL "" FORCE)
add_subdirectory(SDL3_mixer-3.2.4 EXCLUDE_FROM_ALL)

