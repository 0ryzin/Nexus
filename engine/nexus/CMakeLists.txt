# SPDX-License-Identifier: GPL-3.0-or-later
# NEXUS-owned engine components (Stage 2). Standalone: no dependency on the upstream-derived engine
# tree, so each component can be built and tested on its own. They are not yet linked into
# nexus_engine; see docs/STAGE2.md for the plan and the current status.
cmake_minimum_required(VERSION 3.20)
set(CMAKE_POSITION_INDEPENDENT_CODE ON) # the engine library links the static libraries
# Windows: the C runtime linked statically, so nexus_engine.dll needs no VC++ runtime DLLs beside it
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
project(nexus_core LANGUAGES C CXX) # C: libopus (third_party/opus)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
include(CTest)
# clang-cl (the Windows engine toolchain) takes MSVC-style options; -Wall there means -Weverything.
if(MSVC)
  set(NEXUS_WARNINGS /W4)
else()
  set(NEXUS_WARNINGS -Wall -Wextra)
  add_compile_options($<$<COMPILE_LANGUAGE:C>:-Werror=implicit-function-declaration>) # (newer compilers refuse it anyway)
endif()

add_library(nexus_cpu STATIC cpu/a64_decode.cpp cpu/a64_decode_simd.cpp cpu/a64_interp.cpp cpu/a64_simd.cpp cpu/a64_crypto.cpp cpu/softfloat.cpp cpu/a32_interp.cpp cpu/a32_thumb.cpp cpu/a32_vfp.cpp cpu/a32_neon.cpp cpu/a32_neon_ldst.cpp)
target_include_directories(nexus_cpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(nexus_cpu PRIVATE ${NEXUS_WARNINGS})

add_library(nexus_memory STATIC memory/address_space.cpp common/thread_block.cpp common/host_stats.cpp common/thread_sampler.cpp)
target_include_directories(nexus_memory PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(nexus_memory PRIVATE ${NEXUS_WARNINGS})
find_package(Threads REQUIRED)
target_link_libraries(nexus_memory PUBLIC Threads::Threads)

add_library(nexus_kernel STATIC common/host_sleep.cpp kernel/handle_table.cpp kernel/svc.cpp kernel/cpu_bridge.cpp kernel/hipc.cpp
  kernel/kernel.cpp kernel/cores.cpp kernel/kernel_lock.cpp kernel/svc32.cpp kernel/svc_impl.cpp kernel/ipc.cpp horizon/sm.cpp horizon/csrng.cpp horizon/host_fs.cpp horizon/fsp_srv.cpp horizon/am.cpp horizon/system_services.cpp horizon/time_service.cpp horizon/time_zone.cpp horizon/hid.cpp horizon/nvdrv.cpp horizon/nx2.cpp horizon/vi.cpp horizon/audout.cpp horizon/audren.cpp horizon/nx2_audio.cpp horizon/offline_services.cpp horizon/content_services.cpp horizon/more_services.cpp horizon/play_log.cpp horizon/save_import.cpp horizon/jit_service.cpp horizon/applets.cpp horizon/hwopus.cpp horizon/mii_irs.cpp audio/core.cpp audio/renderer.cpp audio/effects.cpp)
target_include_directories(nexus_kernel PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(nexus_kernel PRIVATE ${NEXUS_WARNINGS})
target_link_libraries(nexus_kernel PUBLIC nexus_cpu nexus_memory nexus_jit nexus_fs nexus_gpu nexus_audio nexus_video)
target_link_libraries(nexus_kernel PRIVATE nexus_opus)
if(WIN32)
  target_link_libraries(nexus_kernel PUBLIC winmm)
endif()

# Game controllers (input/pads.h) through SDL 3.4.20, the version and commit the production engine
# uses; only its controller and sensor parts, linked statically. NEXUS_SDL_DIR: a local copy of it.
set(NEXUS_SDL_DIR "" CACHE PATH "SDL 3 sources (empty: fetched from github.com/libsdl-org/SDL)")
foreach(off SDL_SHARED SDL_TEST_LIBRARY SDL_TESTS SDL_EXAMPLES SDL_VIDEO SDL_RENDER SDL_GPU SDL_AUDIO SDL_CAMERA SDL_DIALOG SDL_TRAY SDL_INSTALL)
  set(${off} OFF CACHE BOOL "" FORCE)
endforeach()
foreach(on SDL_STATIC SDL_UNIX_CONSOLE_BUILD)
  set(${on} ON CACHE BOOL "" FORCE)
endforeach()
if(NEXUS_SDL_DIR)
  add_subdirectory(${NEXUS_SDL_DIR} ${CMAKE_CURRENT_BINARY_DIR}/sdl EXCLUDE_FROM_ALL)
else()
  include(FetchContent)
  FetchContent_Declare(sdl3 GIT_REPOSITORY https://github.com/libsdl-org/SDL.git GIT_TAG f00dc919ca35b9756316e86c4777392de442f9b2)
  FetchContent_MakeAvailable(sdl3)
endif()
add_library(nexus_input STATIC input/pads_sdl.cpp input/keyboard.cpp)
target_include_directories(nexus_input PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(nexus_input PRIVATE ${NEXUS_WARNINGS})
target_link_libraries(nexus_input PRIVATE SDL3::SDL3-static)

# libopus 1.5.2, unmodified (third_party/opus/README.md): the portable floating-point build
file(GLOB OPUS_SRC CONFIGURE_DEPENDS third_party/opus/src/*.c third_party/opus/celt/*.c third_party/opus/silk/*.c third_party/opus/silk/float/*.c)
add_library(nexus_opus STATIC ${OPUS_SRC})
set(OPUS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/opus)
target_include_directories(nexus_opus SYSTEM PUBLIC ${OPUS_DIR}/include PRIVATE ${OPUS_DIR} ${OPUS_DIR}/celt ${OPUS_DIR}/silk ${OPUS_DIR}/silk/float ${OPUS_DIR}/src)
target_compile_definitions(nexus_opus PRIVATE OPUS_BUILD USE_ALLOCA HAVE_LRINT HAVE_LRINTF)
target_compile_options(nexus_opus PRIVATE -w)
if(NOT MSVC)
  target_link_libraries(nexus_opus PUBLIC m)
endif()

# Host audio output (audio/sink.h): PulseAudio or ALSA loaded at run time on Linux, WASAPI on Windows
add_library(nexus_audio STATIC audio/sink.cpp audio/sink_linux.cpp audio/sink_wasapi.cpp)
target_include_directories(nexus_audio PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(nexus_audio PRIVATE ${NEXUS_WARNINGS})
target_link_libraries(nexus_audio PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
if(WIN32)
  target_link_libraries(nexus_audio PUBLIC ole32)
endif()

file(GLOB NEXUS_SHADER_SOURCES CONFIGURE_DEPENDS gpu/shader/*.cpp gpu/shader/*.h)
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/shader/shader_version.h
  COMMAND ${CMAKE_COMMAND} -DOUT=${CMAKE_CURRENT_BINARY_DIR}/shader/shader_version.h -DDIR=${CMAKE_CURRENT_SOURCE_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/shader_version.cmake
  COMMAND ${CMAKE_COMMAND} -E touch ${CMAKE_CURRENT_BINARY_DIR}/shader/shader_version.h
  DEPENDS ${NEXUS_SHADER_SOURCES} cmake/shader_version.cmake)
add_library(nexus_gpu STATIC ${CMAKE_CURRENT_BINARY_DIR}/shader/shader_version.h gpu/gpu.cpp gpu/gpu_thread.cpp gpu/command_processor.cpp gpu/engines.cpp gpu/shader/maxwell_decode.cpp gpu/shader/shader_header.cpp gpu/shader/cfg.cpp gpu/shader/ir.cpp gpu/shader/translate.cpp gpu/shader/ampere_cfg.cpp gpu/shader/ampere_translate.cpp gpu/shader/ir_interp.cpp gpu/shader/structure.cpp gpu/shader/spirv.cpp gpu/shader/opt.cpp gpu/shader/cache.cpp gpu/shader/fill_rectangle.cpp gpu/shader/global_bases.cpp gpu/shader/draw_value.cpp gpu/pixel.cpp gpu/astc.cpp gpu/etc2.cpp gpu/texture.cpp gpu/storage_image.cpp gpu/shader_survey.cpp)
target_link_libraries(nexus_gpu PUBLIC nexus_memory)
target_include_directories(nexus_gpu PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/shader)
# Films: AV1, H.264 and VP9 decoders, whole films, and the console's video engines (docs/stage2/VIDEO.md)
add_library(nexus_video STATIC video/h264.cpp video/vp9.cpp video/av1.cpp video/av1_dsp.cpp video/movie.cpp video/host1x.cpp video/nvdec.cpp video/vic.cpp)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
  target_sources(nexus_video PRIVATE video/av1_dsp_avx2.cpp)
  if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU") # GCC keeps 32-byte vectors on a stack that Windows aligns to 16
    set_source_files_properties(video/av1_dsp_avx2.cpp PROPERTIES COMPILE_OPTIONS "-mavx2;-Wa,-muse-unaligned-vector-move")
  else()
    set_source_files_properties(video/av1_dsp_avx2.cpp PROPERTIES COMPILE_OPTIONS -mavx2)
  endif()
endif()
target_compile_options(nexus_video PRIVATE ${NEXUS_WARNINGS})
target_link_libraries(nexus_video PUBLIC nexus_gpu Threads::Threads)
# Vulkan renderer (GPU step E): Khronos headers vendored, Vulkan loaded at run time
add_library(nexus_vk STATIC gpu/vk/loader.cpp gpu/vk/recorder.cpp gpu/vk/device.cpp gpu/vk/formats.cpp gpu/vk/texture_plan.cpp gpu/vk/surfaces.cpp gpu/vk/ms_copy.cpp gpu/vk/masked_clear.cpp gpu/vk/stream_cache.cpp gpu/vk/global_memory.cpp gpu/vk/global_pages.cpp gpu/vk/tiler.cpp gpu/vk/rect_mover.cpp gpu/vk/recoder.cpp gpu/vk/table_run.cpp gpu/vk/device_pool.cpp gpu/vk/texture_pool.cpp gpu/vk/scene_log.cpp gpu/vk/counters.cpp gpu/vk/textures.cpp gpu/vk/limits.cpp gpu/vk/renderer.cpp gpu/vk/pipelines.cpp gpu/vk/image_memory.cpp gpu/vk/presenter.cpp gpu/vk/picture_filter.cpp gpu/vk/disk_cache.cpp)
target_include_directories(nexus_vk PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/Vulkan-Headers/include)
target_link_libraries(nexus_vk PUBLIC nexus_gpu nexus_fs ${CMAKE_DL_LIBS})
target_compile_options(nexus_vk PRIVATE ${NEXUS_WARNINGS} -Wno-missing-field-initializers) # ({sType} initialisers)
# Host windows for presentation (host/window.h): Win32 on Windows, XCB on other systems when found
if(WIN32)
  add_library(nexus_window STATIC host/window_win32.cpp host/window_input.cpp)
  target_link_libraries(nexus_window PUBLIC user32 gdi32)
else()
  find_path(NEXUS_XCB_INCLUDE xcb/xcb.h)
  find_library(NEXUS_XCB_LIB xcb)
  if(NEXUS_XCB_INCLUDE AND NEXUS_XCB_LIB)
    add_library(nexus_window STATIC host/window_xcb.cpp host/window_input.cpp)
    target_include_directories(nexus_window PRIVATE ${NEXUS_XCB_INCLUDE})
    target_link_libraries(nexus_window PUBLIC ${NEXUS_XCB_LIB})
    message(STATUS "NEXUS: host windows through XCB")
  else()
    add_library(nexus_window STATIC host/window_none.cpp host/window_input.cpp)
    message(STATUS "NEXUS: no XCB found, so no host windows")
  endif()
endif()
target_link_libraries(nexus_window PUBLIC nexus_input)
target_include_directories(nexus_window PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/third_party/Vulkan-Headers/include)
target_compile_options(nexus_window PRIVATE ${NEXUS_WARNINGS} -Wno-missing-field-initializers) # ({sType} initialisers)
# The independent engine as the NEXUS application loads it (abi/nexus_engine.cpp): nexus_engine.dll /
# nexus_engine.so with the application's C interface; only that interface is exported.
add_library(nexus_engine SHARED common/small_memory.cpp abi/nexus_engine.cpp abi/session.cpp abi/perf_log.cpp abi/trail.cpp abi/code_kept.cpp common/png.cpp)
target_link_libraries(nexus_engine PRIVATE nexus_runtime nexus_vk nexus_window nexus_input nexus_audio)
target_compile_options(nexus_engine PRIVATE ${NEXUS_WARNINGS})
set_target_properties(nexus_engine PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
if(NOT NEXUS_ENGINE_VERSION)
  file(READ ${CMAKE_CURRENT_SOURCE_DIR}/VERSION NEXUS_ENGINE_VERSION)
  string(STRIP "${NEXUS_ENGINE_VERSION}" NEXUS_ENGINE_VERSION)
endif()
target_compile_definitions(nexus_engine PRIVATE NEXUS_ENGINE_VERSION="${NEXUS_ENGINE_VERSION}")
if(NEXUS_ENGINE_COMMIT)
  target_compile_definitions(nexus_engine PRIVATE NEXUS_ENGINE_COMMIT="${NEXUS_ENGINE_COMMIT}")
endif()
if(NOT WIN32 AND NOT APPLE)
  # the C++ runtime inside the library, so it runs on systems with an older libstdc++ (SteamOS too)
  target_link_options(nexus_engine PRIVATE -Wl,--exclude-libs,ALL -Wl,-z,defs -static-libstdc++ -static-libgcc)
endif()
add_executable(test_engine_abi tests/test_engine_abi.cpp)
target_link_libraries(test_engine_abi PRIVATE ${CMAKE_DL_LIBS})
target_compile_options(test_engine_abi PRIVATE ${NEXUS_WARNINGS})
add_dependencies(test_engine_abi nexus_engine)
target_compile_definitions(test_engine_abi PRIVATE NEXUS_ENGINE_PATH="$<TARGET_FILE:nexus_engine>" NEXUS_GUEST_NRO="${CMAKE_CURRENT_BINARY_DIR}/guest/kernel_test.nro")
add_test(NAME engine_abi COMMAND test_engine_abi)
set_tests_properties(engine_abi PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/lsan.supp;NEXUS_CORE_THREADS=0")
add_test(NAME engine_abi_core_threads COMMAND test_engine_abi)
set_tests_properties(engine_abi_core_threads PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/lsan.supp;NEXUS_CORE_THREADS=1")
if(WIN32) # the program ends while its game runs, and must really end. (On Linux NEXUS ends without a library's exit code; this test would not.)
  add_test(NAME engine_abi_leave COMMAND test_engine_abi leave)
  set_tests_properties(engine_abi_leave PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
endif()

add_executable(test_audio tests/test_audio.cpp)
target_link_libraries(test_audio PRIVATE nexus_kernel)
target_compile_options(test_audio PRIVATE ${NEXUS_WARNINGS})
add_test(NAME audio COMMAND test_audio)
add_executable(test_audren tests/test_audren.cpp)
target_link_libraries(test_audren PRIVATE nexus_kernel)
target_compile_options(test_audren PRIVATE ${NEXUS_WARNINGS})
add_test(NAME audren COMMAND test_audren)
add_executable(test_pads tests/test_pads.cpp)
target_link_libraries(test_pads PRIVATE nexus_input SDL3::SDL3-static)
target_compile_options(test_pads PRIVATE ${NEXUS_WARNINGS})
add_test(NAME pads COMMAND test_pads)
if(NEXUS_XCB_LIB AND NOT WIN32)
  add_executable(test_engine_game tests/test_engine_game.cpp)
  target_link_libraries(test_engine_game PRIVATE ${NEXUS_XCB_LIB} ${CMAKE_DL_LIBS})
  target_include_directories(test_engine_game PRIVATE ${NEXUS_XCB_INCLUDE})
  target_compile_options(test_engine_game PRIVATE ${NEXUS_WARNINGS})
  target_compile_definitions(test_engine_game PRIVATE NEXUS_ENGINE_PATH="$<TARGET_FILE:nexus_engine>" NEXUS_GAME_NRO="${CMAKE_CURRENT_BINARY_DIR}/guest/game_test.nro"
                             NEXUS_KBM_INI="${CMAKE_CURRENT_SOURCE_DIR}/tests/data/kbm_mouse.ini")
  add_dependencies(test_engine_game nexus_engine)
  add_test(NAME engine_game COMMAND test_engine_game)
  set_tests_properties(engine_game PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180 ENVIRONMENT "NEXUS_AUDIO=none;NEXUS_CORE_THREADS=0")
  add_test(NAME engine_game_core_threads COMMAND test_engine_game)
  set_tests_properties(engine_game_core_threads PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180 ENVIRONMENT "NEXUS_AUDIO=none;NEXUS_CORE_THREADS=1")
  add_executable(test_window tests/test_window.cpp)
  target_link_libraries(test_window PRIVATE nexus_window)
  target_compile_options(test_window PRIVATE ${NEXUS_WARNINGS} -Wno-missing-field-initializers)
  add_test(NAME window COMMAND test_window)
  set_tests_properties(window PROPERTIES SKIP_RETURN_CODE 77)
endif()
add_executable(test_time_zone tests/test_time_zone.cpp)
target_link_libraries(test_time_zone PRIVATE nexus_kernel)
target_compile_options(test_time_zone PRIVATE ${NEXUS_WARNINGS})
add_test(NAME time_zone COMMAND test_time_zone)
add_executable(test_save_commit tests/test_save_commit.cpp)
target_link_libraries(test_save_commit PRIVATE nexus_kernel)
target_compile_options(test_save_commit PRIVATE ${NEXUS_WARNINGS})
add_test(NAME save_commit COMMAND test_save_commit)
add_executable(test_keyboard tests/test_keyboard.cpp)
target_link_libraries(test_keyboard PRIVATE nexus_input)
target_compile_options(test_keyboard PRIVATE ${NEXUS_WARNINGS})
add_test(NAME keyboard COMMAND test_keyboard ${CMAKE_CURRENT_SOURCE_DIR}/tests/data)
set_tests_properties(audio PROPERTIES ENVIRONMENT "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/lsan.supp")
add_executable(test_vk_present tests/test_vk_present.cpp)
target_link_libraries(test_vk_present PRIVATE nexus_vk nexus_window nexus_memory)
add_test(NAME vk_present COMMAND test_vk_present)
set_tests_properties(vk_present PROPERTIES SKIP_RETURN_CODE 77)
add_executable(test_vk_device tests/test_vk_device.cpp)
target_link_libraries(test_vk_device PRIVATE nexus_vk)
add_test(NAME vk_device COMMAND test_vk_device)
set_tests_properties(vk_device PROPERTIES SKIP_RETURN_CODE 77)
add_executable(test_disk_cache tests/test_disk_cache.cpp)
target_include_directories(test_disk_cache PRIVATE tests)
target_link_libraries(test_disk_cache PRIVATE nexus_vk)
target_compile_options(test_disk_cache PRIVATE ${NEXUS_WARNINGS} -Wno-missing-field-initializers)
add_test(NAME disk_cache COMMAND test_disk_cache)
set_tests_properties(disk_cache PROPERTIES SKIP_RETURN_CODE 77)
add_executable(test_vk_renderer tests/test_vk_renderer.cpp)
target_link_libraries(test_vk_renderer PRIVATE nexus_vk nexus_memory)
add_test(NAME vk_renderer COMMAND test_vk_renderer)
add_executable(test_vk_coherence tests/test_vk_coherence.cpp)
target_link_libraries(test_vk_coherence PRIVATE nexus_vk nexus_memory)
add_test(NAME vk_coherence COMMAND test_vk_coherence 60 1)
add_executable(test_vk_recoder tests/test_vk_recoder.cpp)
target_link_libraries(test_vk_recoder PRIVATE nexus_vk)
add_test(NAME vk_recoder COMMAND test_vk_recoder)
set_tests_properties(vk_recoder PROPERTIES SKIP_RETURN_CODE 77)
set_tests_properties(vk_coherence PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "NEXUS_VK_RECORDER=1")
add_executable(test_vk_ampere tests/test_vk_ampere.cpp)
target_link_libraries(test_vk_ampere PRIVATE nexus_vk nexus_memory)
add_test(NAME vk_ampere COMMAND test_vk_ampere)
add_test(NAME vk_ampere_bare COMMAND test_vk_ampere)
set_tests_properties(vk_ampere_bare PROPERTIES ENVIRONMENT NEXUS_VK_BARE=1)
set_tests_properties(vk_ampere vk_ampere_bare PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME vk_renderer_prebuilt COMMAND test_vk_renderer --twice) # pipelines made before the first draw
set_tests_properties(vk_renderer_prebuilt PROPERTIES TIMEOUT 1500 SKIP_RETURN_CODE 77)
add_test(NAME vk_renderer_tracked COMMAND test_vk_renderer)
set_tests_properties(vk_renderer_tracked PROPERTIES ENVIRONMENT NEXUS_TEST_TRACKED=1 SKIP_RETURN_CODE 77)
add_test(NAME vk_renderer_swapped COMMAND test_vk_renderer) # GPU memory mapped page by page, each two swapped
set_tests_properties(vk_renderer_swapped PROPERTIES ENVIRONMENT "NEXUS_TEST_TRACKED=1;NEXUS_TEST_SWAPPED=1;NEXUS_VK_CAREFUL=1" SKIP_RETURN_CODE 77)
add_test(NAME vk_renderer_blocks COMMAND test_vk_renderer) # guest memory in many small pieces
set_tests_properties(vk_renderer_blocks PROPERTIES ENVIRONMENT "NEXUS_TEST_TRACKED=1;NEXUS_TEST_BLOCKS=1" SKIP_RETURN_CODE 77)
add_test(NAME vk_renderer_pieces COMMAND test_vk_renderer) # textures sent ahead of their operation
set_tests_properties(vk_renderer_pieces PROPERTIES ENVIRONMENT NEXUS_TEST_PIECES=1 SKIP_RETURN_CODE 77)
add_test(NAME vk_renderer_host_tiling COMMAND test_vk_renderer)
set_tests_properties(vk_renderer_host_tiling PROPERTIES ENVIRONMENT NEXUS_VK_TILER=0 SKIP_RETURN_CODE 77)
add_test(NAME vk_renderer_bare COMMAND test_vk_renderer) # as on a device without the optional features
set_tests_properties(vk_renderer_bare PROPERTIES ENVIRONMENT NEXUS_VK_BARE=1 SKIP_RETURN_CODE 77)
add_test(NAME vk_renderer_recorder COMMAND test_vk_renderer) # with the driver on a thread of its own, however few processors there are
set_tests_properties(vk_renderer_recorder PROPERTIES ENVIRONMENT NEXUS_VK_RECORDER=1 SKIP_RETURN_CODE 77)
add_executable(test_vk_residency tests/test_vk_residency.cpp)
target_link_libraries(test_vk_residency PRIVATE nexus_vk nexus_jit nexus_memory)
target_compile_options(test_vk_residency PRIVATE ${NEXUS_WARNINGS} -Wno-missing-field-initializers)
add_test(NAME vk_residency COMMAND test_vk_residency 800 1)
add_test(NAME vk_residency_recorder COMMAND test_vk_residency --thread 800 5)
set_tests_properties(vk_residency_recorder PROPERTIES ENVIRONMENT NEXUS_VK_RECORDER=1 SKIP_RETURN_CODE 77)
add_test(NAME vk_residency_thread COMMAND test_vk_residency --thread 800 2)
add_test(NAME vk_residency_long COMMAND test_vk_residency 12000 137)
set_tests_properties(vk_residency vk_residency_thread vk_residency_long PROPERTIES SKIP_RETURN_CODE 77)
add_executable(gpu_bench tests/gpu_bench.cpp) # timings (docs/PERFORMANCE.md); the test only sees that it draws
target_link_libraries(gpu_bench PRIVATE nexus_vk nexus_memory)
add_test(NAME gpu_bench COMMAND gpu_bench 3 40)
set_tests_properties(vk_renderer gpu_bench PROPERTIES SKIP_RETURN_CODE 77)
# deko3d (the homebrew GPU driver, built for this host by tests/deko3d/build_host.sh) on NEXUS's GPU:
# -DNEXUS_DEKO3D=<deko3d source> -DNEXUS_LIBNX=<libnx source> -DNEXUS_DEKO3D_HOST=<build_host.sh's output>
if(NEXUS_DEKO3D_HOST)
  add_executable(test_deko3d tests/deko3d/test_deko3d.cpp tests/deko3d/host_nv.cpp)
  target_include_directories(test_deko3d PRIVATE tests tests/deko3d/include)
  target_include_directories(test_deko3d SYSTEM PRIVATE ${NEXUS_LIBNX}/nx/include ${NEXUS_DEKO3D}/include)
  target_link_libraries(test_deko3d PRIVATE nexus_vk nexus_memory -Wl,--whole-archive ${NEXUS_DEKO3D_HOST}/libdeko3d_host.a -Wl,--no-whole-archive)
  add_test(NAME deko3d COMMAND test_deko3d)
  set_tests_properties(deko3d PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
endif()
add_executable(shader_dump tools/shader_dump.cpp)
target_link_libraries(shader_dump PRIVATE nexus_gpu)
target_include_directories(nexus_gpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(nexus_gpu PRIVATE ${NEXUS_WARNINGS})
add_executable(test_gpu tests/test_gpu.cpp)
target_link_libraries(test_gpu PRIVATE nexus_gpu nexus_memory)
add_test(NAME gpu COMMAND test_gpu)
add_executable(test_texture tests/test_texture.cpp)
target_link_libraries(test_texture PRIVATE nexus_gpu)
add_test(NAME texture COMMAND test_texture)
add_executable(test_video tests/test_video.cpp)
target_link_libraries(test_video PRIVATE nexus_video nexus_memory)
add_test(NAME video COMMAND test_video ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/video)
add_executable(test_vk_recorder tests/test_vk_recorder.cpp)
target_link_libraries(test_vk_recorder PRIVATE nexus_vk)
target_compile_options(test_vk_recorder PRIVATE ${NEXUS_WARNINGS} -Wno-missing-field-initializers)
add_test(NAME vk_recorder COMMAND test_vk_recorder)
add_executable(test_vk_limits tests/test_vk_limits.cpp)
target_link_libraries(test_vk_limits PRIVATE nexus_vk)
add_test(NAME vk_limits COMMAND test_vk_limits)
add_executable(test_gpu_cp tests/test_gpu_cp.cpp)
target_link_libraries(test_gpu_cp PRIVATE nexus_gpu)
add_test(NAME gpu_command_processor COMMAND test_gpu_cp)
add_executable(test_shader_decode tests/test_shader_decode.cpp)
target_link_libraries(test_shader_decode PRIVATE nexus_gpu)
add_test(NAME shader_decode COMMAND test_shader_decode)
add_executable(test_shader_header tests/test_shader_header.cpp)
target_link_libraries(test_shader_header PRIVATE nexus_gpu)
add_test(NAME shader_header COMMAND test_shader_header)
add_executable(test_shader_cfg tests/test_shader_cfg.cpp)
target_link_libraries(test_shader_cfg PRIVATE nexus_gpu)
add_test(NAME shader_cfg COMMAND test_shader_cfg)
add_executable(test_shader_translate tests/test_shader_translate.cpp)
target_link_libraries(test_shader_translate PRIVATE nexus_gpu)
add_test(NAME shader_translate COMMAND test_shader_translate)
add_executable(test_shader_spirv tests/test_shader_spirv.cpp)
target_link_libraries(test_shader_spirv PRIVATE nexus_gpu)
add_test(NAME shader_spirv COMMAND test_shader_spirv)
add_executable(test_save_import tests/test_save_import.cpp)
target_link_libraries(test_save_import PRIVATE nexus_kernel)
add_test(NAME save_import COMMAND test_save_import)
add_executable(test_shader_structure tests/test_shader_structure.cpp)
target_link_libraries(test_shader_structure PRIVATE nexus_gpu)
add_test(NAME shader_structure COMMAND test_shader_structure)
add_executable(test_shader_graphics tests/test_shader_graphics.cpp)
target_link_libraries(test_shader_graphics PRIVATE nexus_gpu)
add_test(NAME shader_graphics COMMAND test_shader_graphics)
add_executable(test_shader_ops tests/test_shader_ops.cpp)
target_link_libraries(test_shader_ops PRIVATE nexus_gpu)
add_test(NAME shader_ops COMMAND test_shader_ops)
add_executable(test_shader_ampere tests/test_shader_ampere.cpp)
target_link_libraries(test_shader_ampere PRIVATE nexus_gpu)
add_test(NAME shader_ampere COMMAND test_shader_ampere)
add_executable(test_shader_textures tests/test_shader_textures.cpp)
target_link_libraries(test_shader_textures PRIVATE nexus_gpu)
add_test(NAME shader_textures COMMAND test_shader_textures)
add_executable(test_gpu_draw tests/test_gpu_draw.cpp)
target_link_libraries(test_gpu_draw PRIVATE nexus_gpu)
add_test(NAME gpu_draw COMMAND test_gpu_draw)
add_executable(test_shader_cache tests/test_shader_cache.cpp)
target_link_libraries(test_shader_cache PRIVATE nexus_gpu)
add_test(NAME shader_cache COMMAND test_shader_cache ${CMAKE_CURRENT_BINARY_DIR})
# The shader IR interpreter and the random-program generator must compute the same floats with
# every compiler: no contraction of a*b+c into fused operations.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(nexus_gpu PRIVATE -ffp-contract=off)
endif()
add_executable(shader_fuzz tools/shader_fuzz.cpp)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(shader_fuzz PRIVATE -ffp-contract=off)
endif()
target_link_libraries(shader_fuzz PRIVATE nexus_gpu)
target_include_directories(shader_fuzz PRIVATE tests)
add_test(NAME shader_opt_vs_unoptimised COMMAND shader_fuzz - 20000 7)
add_executable(shader_sample_check tools/shader_sample_check.cpp)
target_link_libraries(shader_sample_check PRIVATE nexus_gpu)
add_executable(shader_fuzz_graphics tools/shader_fuzz_graphics.cpp)
target_link_libraries(shader_fuzz_graphics PRIVATE nexus_gpu)
target_include_directories(shader_fuzz_graphics PRIVATE tests)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(shader_fuzz_graphics PRIVATE -ffp-contract=off)
endif()
add_test(NAME shader_graphics_opt_vs_unoptimised COMMAND shader_fuzz_graphics - 5000 7)
add_executable(shader_tex_fuzz tools/shader_tex_fuzz.cpp)
target_link_libraries(shader_tex_fuzz PRIVATE nexus_gpu)
target_include_directories(shader_tex_fuzz PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME shader_textures_translate COMMAND shader_tex_fuzz - 2000 3)
# Vulkan runner for the SPIR-V differential (CI: lavapipe). Built only where Vulkan is found.
find_package(Vulkan QUIET)
if(Vulkan_FOUND)
  add_executable(vk_shader_run tools/vk_shader_run.cpp gpu/vk/global_pages.cpp)
  target_include_directories(vk_shader_run PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(vk_shader_run PRIVATE Vulkan::Vulkan)
  add_executable(vk_graphics_run tools/vk_graphics_run.cpp)
  target_link_libraries(vk_graphics_run PRIVATE Vulkan::Vulkan)
  add_executable(vk_texture_run tools/vk_texture_run.cpp)
  target_link_libraries(vk_texture_run PRIVATE Vulkan::Vulkan nexus_gpu)
  target_include_directories(vk_texture_run PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
endif()
# Differential against envydis (envytools, MIT), when a build of it is given: -DNEXUS_ENVYDIS=<path>
set(NEXUS_ENVYDIS "" CACHE FILEPATH "envydis binary for the Maxwell decoder differential")
find_package(Python3 COMPONENTS Interpreter)
if(NEXUS_ENVYDIS AND Python3_FOUND)
  add_test(NAME shader_decode_vs_envydis COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/shader_decode_check.py
           $<TARGET_FILE:shader_dump> ${NEXUS_ENVYDIS} 200000 1)
endif()

add_library(nexus_fs STATIC common/sha256.cpp common/aes.cpp common/zstd.cpp fs/storage.cpp fs/keys.cpp fs/partition.cpp fs/romfs.cpp fs/romfs_build.cpp fs/unpack.cpp fs/nup.cpp fs/nca.cpp fs/bucket_tree.cpp loader/lz4.cpp)
target_include_directories(nexus_fs PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(nexus_fs PRIVATE ${NEXUS_WARNINGS})
add_library(nexus_runtime STATIC runtime/content.cpp loader/nso.cpp loader/npdm.cpp loader/nro.cpp runtime/runtime.cpp)
target_include_directories(nexus_runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(nexus_runtime PRIVATE ${NEXUS_WARNINGS})
target_link_libraries(nexus_runtime PUBLIC nexus_kernel nexus_fs)
add_executable(nexus_run tools/nexus_run.cpp)
target_link_libraries(nexus_run PRIVATE nexus_runtime nexus_vk nexus_window)

# NEXUS dynamic recompiler (x86-64 host)
add_library(nexus_jit STATIC jit/x64_emit.cpp jit/exec_mem.cpp jit/ir.cpp jit/ir_opt.cpp jit/plan.cpp jit/a64_translate.cpp jit/a32_translate.cpp jit/a32_translate_fp.cpp jit/x64_backend.cpp jit/a64_emit.cpp jit/a64_backend.cpp jit/simd_x64.cpp jit/simd_a64.cpp jit/jit.cpp jit/ahead.cpp)
target_include_directories(nexus_jit PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(nexus_jit PUBLIC nexus_cpu)
add_executable(test_jit tests/test_jit.cpp)
target_link_libraries(test_jit PRIVATE nexus_jit nexus_memory)
add_test(NAME jit COMMAND test_jit)
add_executable(test_cores tests/test_cores.cpp)
target_link_libraries(test_cores PRIVATE nexus_jit nexus_memory)
add_test(NAME cores_code_and_mappings COMMAND test_cores)
add_test(NAME jit_vs_interpreter COMMAND jit_check 4000 1)
# the ARM64 back end on any host: its code runs in NEXUS's own AArch64 interpreter (tools/a64_host_sim.h);
# on an ARM64 host the tests above run it on the processor
add_test(NAME jit_simd_vs_interpreter COMMAND jit_check --simd 4000 1)
add_test(NAME jit_a64_host COMMAND test_jit --a64-host)
add_test(NAME jit_a64_host_vs_interpreter COMMAND jit_check --a64-host 1500 2)
add_test(NAME jit_a64_host_simd_vs_interpreter COMMAND jit_check --a64-host --simd 1500 2)
add_test(NAME jit_a64_host_a32_vs_interpreter COMMAND jit_check --a64-host --a32 1500 2)
add_test(NAME jit_a64_host_t32_vs_interpreter COMMAND jit_check --a64-host --t32 1500 2)
add_test(NAME jit_a32_vs_interpreter COMMAND jit_check --a32 4000 1)
add_test(NAME jit_t32_vs_interpreter COMMAND jit_check --t32 4000 1)
add_test(NAME jit_a32_fp_vs_interpreter COMMAND jit_check --a32-fp 4000 1)
add_test(NAME jit_t32_fp_vs_interpreter COMMAND jit_check --t32-fp 4000 1)
add_test(NAME jit_a64_host_a32_fp_vs_interpreter COMMAND jit_check --a64-host --a32-fp 1500 2)
add_test(NAME jit_a64_host_t32_fp_vs_interpreter COMMAND jit_check --a64-host --t32-fp 1500 2)
set_tests_properties(jit jit_simd_vs_interpreter jit_vs_interpreter jit_a32_vs_interpreter jit_t32_vs_interpreter PROPERTIES SKIP_RETURN_CODE 77)
add_executable(jit_bench tools/jit_bench.cpp)
target_include_directories(jit_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tools)
target_link_libraries(jit_bench PRIVATE nexus_jit)
add_executable(jit_check tools/jit_check.cpp)
target_link_libraries(jit_check PRIVATE nexus_jit)
add_executable(x64_dump tools/x64_dump.cpp)
target_link_libraries(x64_dump PRIVATE nexus_jit)
add_executable(a64_dump tools/a64_dump.cpp)
target_link_libraries(a64_dump PRIVATE nexus_jit)
add_executable(a64_flat_run tools/a64_flat_run.cpp)
target_link_libraries(a64_flat_run PRIVATE nexus_jit)
add_executable(vfp_vs_a64 tools/vfp_vs_a64.cpp)
target_link_libraries(vfp_vs_a64 PRIVATE nexus_cpu)
add_executable(t32_vs_a32 tools/t32_vs_a32.cpp)
target_link_libraries(t32_vs_a32 PRIVATE nexus_cpu)
add_executable(a32_flat_run tools/a32_flat_run.cpp)
target_link_libraries(a32_flat_run PRIVATE nexus_cpu)
add_executable(a32_dump tools/a32_dump.cpp)
target_link_libraries(a32_dump PRIVATE nexus_cpu)
add_executable(decode_dump tools/decode_dump.cpp)
target_link_libraries(decode_dump PRIVATE nexus_cpu)

add_executable(test_cpu tests/test_cpu.cpp)
target_include_directories(test_cpu PRIVATE tests)
target_link_libraries(test_cpu PRIVATE nexus_cpu)
add_test(NAME cpu COMMAND test_cpu)

add_executable(test_thread_block tests/test_thread_block.cpp)
target_link_libraries(test_thread_block PRIVATE nexus_memory)
add_test(NAME thread_block COMMAND test_thread_block)
add_executable(test_thread_sampler tests/test_thread_sampler.cpp)
target_link_libraries(test_thread_sampler PRIVATE nexus_memory)
add_test(NAME thread_sampler COMMAND test_thread_sampler)
set_tests_properties(thread_sampler PROPERTIES SKIP_RETURN_CODE 77)
add_executable(test_small_memory tests/test_small_memory.cpp common/small_memory.cpp)
target_compile_definitions(test_small_memory PRIVATE NEXUS_SMALL_MEMORY=1)
target_include_directories(test_small_memory PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_small_memory PRIVATE Threads::Threads)
add_test(NAME test_small_memory COMMAND test_small_memory)
add_executable(test_memory tests/test_memory.cpp)
target_link_libraries(test_memory PRIVATE nexus_memory nexus_cpu)
add_test(NAME memory COMMAND test_memory)

add_executable(test_kernel tests/test_kernel.cpp)
target_include_directories(test_kernel PRIVATE tests)
target_link_libraries(test_kernel PRIVATE nexus_kernel)
add_test(NAME kernel COMMAND test_kernel)
add_executable(test_fs tests/test_fs.cpp)
target_link_libraries(test_fs PRIVATE nexus_fs)
add_executable(test_loader tests/test_loader.cpp)
target_link_libraries(test_loader PRIVATE nexus_runtime)
add_test(NAME loader COMMAND test_loader)
add_executable(test_content tests/test_content.cpp)
target_link_libraries(test_content PRIVATE nexus_runtime)
target_compile_options(test_content PRIVATE ${NEXUS_WARNINGS})
# Kernel IPC against libnx's client code (tests/third_party/libnx). The libnx headers are GNU C
# (statement expressions, __builtin_types_compatible_p), so this test is built with GCC/Clang only;
# the IPC code it checks is the same on every platform.
if(NOT MSVC)
  enable_language(C)
  set(LIBNX_SRC tests/third_party/libnx/nvidia_ioctl/nvmap.c tests/third_party/libnx/nvidia_ioctl/nvhost-ctrl.c
      tests/third_party/libnx/nvidia_ioctl/nvhost-ctrl-gpu.c tests/third_party/libnx/nvidia_ioctl/nvhost-as-gpu.c
      tests/third_party/libnx/display/parcel.c tests/third_party/libnx/display/binder.c
      tests/third_party/libnx/audio/driver.c tests/third_party/libnx/audio/mempool.c tests/third_party/libnx/audio/mix_object.c
      tests/third_party/libnx/audio/sink.c tests/third_party/libnx/audio/voice.c)
  # nvchannel.c and buffer_producer.c put variable-length arrays in structures (GNU C that only GCC accepts)
  if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    list(APPEND LIBNX_SRC tests/third_party/libnx/nvidia_ioctl/nvchannel.c tests/third_party/libnx/display/buffer_producer.c)
  endif()
  add_executable(test_ipc tests/test_ipc.c tests/test_fsp.c tests/test_boot.c tests/test_hid.c tests/test_nv.c tests/test_vi.c tests/test_draw.c tests/test_audout.c tests/test_audren_ipc.c tests/test_services.c tests/test_opus.c ${LIBNX_SRC} tests/test_ipc_harness.cpp)
  set_source_files_properties(tests/test_ipc.c tests/test_fsp.c tests/test_boot.c tests/test_hid.c tests/test_nv.c tests/test_vi.c tests/test_draw.c tests/test_audout.c tests/test_audren_ipc.c tests/test_services.c tests/test_opus.c ${LIBNX_SRC} PROPERTIES COMPILE_OPTIONS "-std=gnu2x")
  if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    set_source_files_properties(tests/test_nv.c tests/test_vi.c PROPERTIES COMPILE_DEFINITIONS NX_GNU_C)
  endif()
  # test_vi.c supplies binderTransactParcel (the parcels must travel through guest memory): libnx's
  # own definition in binder.c is renamed out of the way when it is compiled, the file is unchanged
  set_property(SOURCE tests/third_party/libnx/display/binder.c APPEND PROPERTY COMPILE_DEFINITIONS binderTransactParcel=libnx_binderTransactParcel_unused)
  target_include_directories(test_ipc PRIVATE tests/third_party/libnx)
  # libnx's sources include their headers relative to switch/ (only these files: the harness's own
  # kernel/ headers must not be shadowed by the shims)
  set_property(SOURCE ${LIBNX_SRC} tests/test_nv.c tests/test_vi.c tests/test_draw.c tests/test_audren_ipc.c APPEND PROPERTY INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/tests/third_party/libnx/switch)
  target_link_libraries(test_ipc PRIVATE nexus_opus nexus_runtime nexus_vk nexus_window m)
  add_test(NAME ipc_vs_libnx COMMAND test_ipc)
  add_test(NAME ipc_vs_libnx_gpu_thread COMMAND test_ipc)
  set_tests_properties(ipc_vs_libnx_gpu_thread PROPERTIES ENVIRONMENT NEXUS_GPU_THREAD=1)
endif()

add_executable(test_a32 tests/test_a32.cpp)
target_link_libraries(test_a32 PRIVATE nexus_cpu)

add_executable(test_a32_prog tests/test_a32_prog.cpp)
target_include_directories(test_a32_prog PRIVATE tests)
target_link_libraries(test_a32_prog PRIVATE nexus_cpu)
add_test(NAME a32_programs COMMAND test_a32_prog)

add_executable(test_fp tests/test_fp.cpp)
target_link_libraries(test_fp PRIVATE nexus_cpu)
add_executable(test_fpinsn tests/test_fpinsn.cpp)
target_link_libraries(test_fpinsn PRIVATE nexus_cpu)
add_executable(test_simdmem tests/test_simdmem.cpp)
target_link_libraries(test_simdmem PRIVATE nexus_cpu)
add_executable(test_recip tests/test_recip.cpp)
target_link_libraries(test_recip PRIVATE nexus_cpu)
add_executable(test_simd tests/test_simd.cpp)
target_link_libraries(test_simd PRIVATE nexus_cpu)

add_test(NAME recip COMMAND test_recip)

# Hardware differential check: same instruction word on the host Arm CPU and on the interpreter.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  add_executable(hw_check_a64 tools/hw_check_a64.cpp)
  target_link_libraries(hw_check_a64 PRIVATE nexus_cpu)
  add_test(NAME hw_vs_nexus COMMAND hw_check_a64 200000 1)
endif()

find_program(LLVM_MC llvm-mc)
find_package(Python3 COMPONENTS Interpreter)
if(LLVM_MC AND Python3_FOUND)
  # differential test of the decoder against LLVM's AArch64 disassembler
  # floating point: oracle vectors (exact rational arithmetic) replayed through the soft-float core and
  # through real instruction words executed on the interpreter
  add_test(NAME fp COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_fp_tests.py $<TARGET_FILE:test_fp> $<TARGET_FILE:test_fpinsn> 3000 1)
  add_test(NAME simd COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_simd_tests.py $<TARGET_FILE:test_simd> 20000 1)
  add_test(NAME simdmem COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_simdmem_tests.py $<TARGET_FILE:test_simdmem> 3000 1)
  add_test(NAME a32 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_a32_tests.py $<TARGET_FILE:test_a32> 40 2)
  # AArch32 VFP vs the hardware-verified A64 floating point (equivalent instruction sequences)
  add_test(NAME vfp_vs_a64 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/vfp_equiv_check.py $<TARGET_FILE:vfp_vs_a64> 300 1)
  # AArch32 Advanced SIMD vs the hardware-verified A64 Advanced SIMD (751 equivalent pairs)
  add_test(NAME neon_vs_a64 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/neon_equiv_check.py $<TARGET_FILE:vfp_vs_a64> 200)
  add_test(NAME a64_encoder_vs_llvm COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/a64_check.py $<TARGET_FILE:a64_dump>)
  add_test(NAME x64_encoder_vs_llvm COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/x64_check.py $<TARGET_FILE:x64_dump>)
  add_test(NAME a32_decode_vs_llvm COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/a32_decode_check.py $<TARGET_FILE:a32_dump> 150000 1)
  # T32: decoder vs LLVM (all 16-bit encodings + random 32-bit), and execution vs the A32 interpreter
  # on the A32 encoding of the same text (LLVM-made pairs). Both need libLLVM (exit 77 = skipped).
  add_test(NAME t32_decode_vs_llvm COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/t32_decode_check.py $<TARGET_FILE:a32_dump> 200000 1)
  add_test(NAME t32_vs_a32 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/t32_equiv_check.py $<TARGET_FILE:a32_dump> $<TARGET_FILE:t32_vs_a32> 100000 1 20)
  set_tests_properties(t32_decode_vs_llvm t32_vs_a32 PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME decode_vs_llvm COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/decode_check.py $<TARGET_FILE:decode_dump> 150000 1)
  # AArch32 execution vs QEMU (qemu-arm, an independent implementation; installed by CI). Without
  # QEMU only the NEXUS side of the harness runs. Needs ld.lld and llvm-objcopy to link the program.
  find_program(QEMU_ARM NAMES qemu-arm qemu-arm-static)
  find_program(LLD_FOR_TESTS NAMES ld.lld)
  find_program(OBJCOPY_FOR_TESTS NAMES llvm-objcopy)
  find_program(QEMU_AARCH64 NAMES qemu-aarch64 qemu-aarch64-static)
  if(LLD_FOR_TESTS AND OBJCOPY_FOR_TESTS)
    # what the Switch 2's processor adds (atomics, pointer authentication, half precision, ...), against QEMU too
    set(QEMU_A64_ARG none)
    if(QEMU_AARCH64)
      set(QEMU_A64_ARG ${QEMU_AARCH64})
    endif()
    foreach(mode interp jit)
      add_test(NAME a64_v82_vs_qemu_${mode} COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/a64_qemu_check.py $<TARGET_FILE:a64_flat_run> ${mode} ${QEMU_A64_ARG} 6000 1)
    endforeach()
    set_tests_properties(a64_v82_vs_qemu_jit PROPERTIES SKIP_RETURN_CODE 77)
    if(QEMU_ARM)
      foreach(seed 1 2 3)
        add_test(NAME a32_vs_qemu_${seed} COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/a32_qemu_check.py
                 $<TARGET_FILE:a32_dump> $<TARGET_FILE:a32_flat_run> ${QEMU_ARM} 4000 ${seed})
      endforeach()
    else()
      message(STATUS "qemu-arm not found: a32_vs_qemu runs the NEXUS side only")
      add_test(NAME a32_vs_qemu_harness COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/a32_qemu_check.py
               $<TARGET_FILE:a32_dump> $<TARGET_FILE:a32_flat_run> none 2000 1)
    endif()
  endif()
endif()

# Purpose-built guest programs (engine/nexus/guest): built with clang + ld.lld for aarch64-none-elf,
# packed into NROs, executed as guest code by nexus_run. Skipped (with a message) if the tools are absent.
find_program(GUEST_CLANG NAMES clang)
find_program(GUEST_LLD NAMES ld.lld)
if(GUEST_CLANG AND GUEST_LLD AND Python3_FOUND)
  set(GUEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/guest)
  set(GUEST_OUT ${CMAKE_CURRENT_BINARY_DIR}/guest)
  set(GUEST_CFLAGS --target=aarch64-none-elf -march=armv8-a+crc -O2 -ffreestanding -fPIE -fvisibility=hidden
      -fno-stack-protector -fno-exceptions -fno-asynchronous-unwind-tables -nostdlib -Wall -Wextra -Werror)
  add_custom_command(
    OUTPUT ${GUEST_OUT}/kernel_test.nro
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GUEST_OUT}
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/crt0.S -o ${GUEST_OUT}/crt0.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/svc.S -o ${GUEST_OUT}/svc.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/kernel_test.c -o ${GUEST_OUT}/kernel_test.o
    COMMAND ${GUEST_LLD} -pie --no-dynamic-linker -z text -z norelro --hash-style=sysv -T ${GUEST_DIR}/link.ld
            ${GUEST_OUT}/crt0.o ${GUEST_OUT}/svc.o ${GUEST_OUT}/kernel_test.o -o ${GUEST_OUT}/kernel_test.elf
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py ${GUEST_OUT}/kernel_test.elf ${GUEST_OUT}/kernel_test.nro
    DEPENDS ${GUEST_DIR}/crt0.S ${GUEST_DIR}/svc.S ${GUEST_DIR}/kernel_test.c ${GUEST_DIR}/nx.h ${GUEST_DIR}/link.ld
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py
    VERBATIM)
  add_custom_command(
    OUTPUT ${GUEST_OUT}/smp_test.nro
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GUEST_OUT}/smp
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/crt0.S -o ${GUEST_OUT}/smp/crt0.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/svc.S -o ${GUEST_OUT}/smp/svc.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -mno-outline-atomics -c ${GUEST_DIR}/smp_test.c -o ${GUEST_OUT}/smp/smp_test.o
    COMMAND ${GUEST_LLD} -pie --no-dynamic-linker -z text -z norelro --hash-style=sysv -T ${GUEST_DIR}/link.ld
            ${GUEST_OUT}/smp/crt0.o ${GUEST_OUT}/smp/svc.o ${GUEST_OUT}/smp/smp_test.o -o ${GUEST_OUT}/smp/smp_test.elf
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py ${GUEST_OUT}/smp/smp_test.elf ${GUEST_OUT}/smp_test.nro
    DEPENDS ${GUEST_DIR}/crt0.S ${GUEST_DIR}/svc.S ${GUEST_DIR}/smp_test.c ${GUEST_DIR}/nx.h ${GUEST_DIR}/link.ld
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py
    VERBATIM)
  # A very small game with libnx's client code (tests/third_party/libnx), run through the engine library
  set(NXC ${CMAKE_CURRENT_SOURCE_DIR}/tests/third_party/libnx)
  add_custom_command(
    OUTPUT ${GUEST_OUT}/game_test.nro
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GUEST_OUT}/game
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/crt0.S -o ${GUEST_OUT}/game/crt0.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/svc.S -o ${GUEST_OUT}/game/svc.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -std=gnu2x -fno-builtin -Wno-missing-field-initializers -isystem ${GUEST_DIR}/include -isystem ${NXC} -isystem ${NXC}/switch -c ${GUEST_DIR}/game_test.c -o ${GUEST_OUT}/game/game_test.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -std=gnu2x -w -isystem ${GUEST_DIR}/include -I ${NXC} -I ${NXC}/switch -c ${NXC}/display/parcel.c -o ${GUEST_OUT}/game/parcel.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -std=gnu2x -w -isystem ${GUEST_DIR}/include -I ${NXC} -I ${NXC}/switch -c ${NXC}/display/binder.c -o ${GUEST_OUT}/game/binder.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -std=gnu2x -w -isystem ${GUEST_DIR}/include -I ${NXC} -I ${NXC}/switch -c ${NXC}/audio/driver.c -o ${GUEST_OUT}/game/audio_driver.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -std=gnu2x -w -isystem ${GUEST_DIR}/include -I ${NXC} -I ${NXC}/switch -c ${NXC}/audio/mempool.c -o ${GUEST_OUT}/game/audio_mempool.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -std=gnu2x -w -isystem ${GUEST_DIR}/include -I ${NXC} -I ${NXC}/switch -c ${NXC}/audio/sink.c -o ${GUEST_OUT}/game/audio_sink.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -std=gnu2x -w -isystem ${GUEST_DIR}/include -I ${NXC} -I ${NXC}/switch -c ${NXC}/audio/voice.c -o ${GUEST_OUT}/game/audio_voice.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -std=gnu2x -w -isystem ${GUEST_DIR}/include -I ${NXC} -I ${NXC}/switch -c ${NXC}/audio/mix_object.c -o ${GUEST_OUT}/game/audio_mix_object.o
    COMMAND ${GUEST_LLD} -pie --no-dynamic-linker -z text -z norelro --hash-style=sysv -T ${GUEST_DIR}/link.ld ${GUEST_OUT}/game/crt0.o ${GUEST_OUT}/game/svc.o
            ${GUEST_OUT}/game/game_test.o ${GUEST_OUT}/game/parcel.o ${GUEST_OUT}/game/binder.o
            ${GUEST_OUT}/game/audio_driver.o ${GUEST_OUT}/game/audio_mempool.o ${GUEST_OUT}/game/audio_sink.o ${GUEST_OUT}/game/audio_voice.o ${GUEST_OUT}/game/audio_mix_object.o -o ${GUEST_OUT}/game/game_test.elf
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py ${GUEST_OUT}/game/game_test.elf ${GUEST_OUT}/game_test.nro
    DEPENDS ${GUEST_DIR}/crt0.S ${GUEST_DIR}/svc.S ${GUEST_DIR}/game_test.c ${GUEST_DIR}/include/string.h ${GUEST_DIR}/link.ld ${NXC}/display/parcel.c ${NXC}/display/binder.c
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py
    VERBATIM)
  # Loading with several threads (guest/load_test.c)
  add_custom_command(
    OUTPUT ${GUEST_OUT}/load_test.nro
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GUEST_OUT}/load
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/crt0.S -o ${GUEST_OUT}/load/crt0.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/svc.S -o ${GUEST_OUT}/load/svc.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -std=gnu2x -fno-builtin -Wno-missing-field-initializers -isystem ${GUEST_DIR}/include -isystem ${NXC} -isystem ${NXC}/switch -c ${GUEST_DIR}/load_test.c -o ${GUEST_OUT}/load/load_test.o
    COMMAND ${GUEST_LLD} -pie --no-dynamic-linker -z text -z norelro --hash-style=sysv -T ${GUEST_DIR}/link.ld ${GUEST_OUT}/load/crt0.o ${GUEST_OUT}/load/svc.o ${GUEST_OUT}/load/load_test.o -o ${GUEST_OUT}/load/load_test.elf
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py ${GUEST_OUT}/load/load_test.elf ${GUEST_OUT}/load_test.nro --pattern=48
    DEPENDS ${GUEST_DIR}/crt0.S ${GUEST_DIR}/svc.S ${GUEST_DIR}/load_test.c ${GUEST_DIR}/include/string.h ${GUEST_DIR}/link.ld ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py
    VERBATIM)
  # What is told of a program that gives up (guest/break_test.c)
  add_custom_command(
    OUTPUT ${GUEST_OUT}/break_test.nro
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GUEST_OUT}/break
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/crt0.S -o ${GUEST_OUT}/break/crt0.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/svc.S -o ${GUEST_OUT}/break/svc.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -std=gnu2x -fno-builtin -Wno-missing-field-initializers -isystem ${GUEST_DIR}/include -isystem ${NXC} -isystem ${NXC}/switch -c ${GUEST_DIR}/break_test.c -o ${GUEST_OUT}/break/break_test.o
    COMMAND ${GUEST_LLD} -pie --no-dynamic-linker -z text -z norelro --hash-style=sysv -T ${GUEST_DIR}/link.ld ${GUEST_OUT}/break/crt0.o ${GUEST_OUT}/break/svc.o ${GUEST_OUT}/break/break_test.o -o ${GUEST_OUT}/break/break_test.elf
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py ${GUEST_OUT}/break/break_test.elf ${GUEST_OUT}/break_test.nro
    DEPENDS ${GUEST_DIR}/crt0.S ${GUEST_DIR}/svc.S ${GUEST_DIR}/break_test.c ${GUEST_DIR}/include/string.h ${GUEST_DIR}/link.ld ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py
    VERBATIM)
  # A program for the Switch 2, and the same one with a number of the first Switch (guest/switch2_test.c)
  string(REPLACE "-march=armv8-a+crc" "-mcpu=cortex-a78c" GUEST2_CFLAGS "${GUEST_CFLAGS}")
  set(o ${GUEST_OUT}/switch2)
  add_custom_command(
    OUTPUT ${o}/exefs/main ${o}/exefs/main.npdm ${o}/exefs1/main ${o}/exefs1/main.npdm
    COMMAND ${CMAKE_COMMAND} -E make_directory ${o}/exefs ${o}/exefs1
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/crt0.S -o ${o}/crt0.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/svc.S -o ${o}/svc.o
    COMMAND ${GUEST_CLANG} ${GUEST2_CFLAGS} -c ${GUEST_DIR}/switch2_test.c -o ${o}/switch2_test.o
    COMMAND ${GUEST_LLD} -pie --no-dynamic-linker -z text -z norelro --hash-style=sysv -T ${GUEST_DIR}/link.ld ${o}/crt0.o ${o}/svc.o ${o}/switch2_test.o -o ${o}/switch2_test.elf
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknso.py ${o}/switch2_test.elf ${o}/exefs/main
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknpdm.py ${o}/exefs/main.npdm --program-id 0x0400000000001000 --system-resource 0x1000000 --services sm:
    COMMAND ${CMAKE_COMMAND} -E copy ${o}/exefs/main ${o}/exefs1/main
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknpdm.py ${o}/exefs1/main.npdm --system-resource 0x1000000 --services sm:
    DEPENDS ${GUEST_DIR}/crt0.S ${GUEST_DIR}/svc.S ${GUEST_DIR}/switch2_test.c ${GUEST_DIR}/nx.h ${GUEST_DIR}/link.ld ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknso.py ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknpdm.py
    VERBATIM)
  add_custom_command( # the graphics system of the Switch 2 (guest/nx2_test.c)
    OUTPUT ${o}/exefs_nx2/main ${o}/exefs_nx2/main.npdm
    COMMAND ${CMAKE_COMMAND} -E make_directory ${o}/exefs_nx2
    COMMAND ${GUEST_CLANG} ${GUEST2_CFLAGS} -std=gnu2x -fno-builtin -Wno-missing-field-initializers -isystem ${GUEST_DIR}/include -isystem ${NXC} -isystem ${NXC}/switch -c ${GUEST_DIR}/nx2_test.c -o ${o}/nx2_test.o
    COMMAND ${GUEST_LLD} -pie --no-dynamic-linker -z text -z norelro --hash-style=sysv -T ${GUEST_DIR}/link.ld ${o}/crt0.o ${o}/svc.o ${o}/nx2_test.o -o ${o}/nx2_test.elf
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknso.py ${o}/nx2_test.elf ${o}/exefs_nx2/main
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknpdm.py ${o}/exefs_nx2/main.npdm --program-id 0x0400000000002000 --services sm:,appletOE,fsp-srv
    DEPENDS ${o}/exefs/main ${GUEST_DIR}/nx2_test.c ${GUEST_DIR}/include/string.h
    VERBATIM)
  # The same program as AArch32 code (ARM, and Thumb-2 for the C part), run in a 32-bit process:
  # exercises the AArch32 interpreter, ARM/Thumb interworking and the 32-bit SVC convention.
  set(GUEST32_CFLAGS --target=armv8a-none-eabi -mfloat-abi=soft -O2 -ffreestanding -fPIE -fvisibility=hidden
      -fno-stack-protector -fno-exceptions -fno-asynchronous-unwind-tables -fno-unwind-tables -nostdlib -Wall -Wextra -Werror)
  foreach(isa arm thumb)
    set(o ${GUEST_OUT}/${isa})
    add_custom_command(
      OUTPUT ${GUEST_OUT}/kernel_test_${isa}.nro
      COMMAND ${CMAKE_COMMAND} -E make_directory ${o}
      COMMAND ${GUEST_CLANG} ${GUEST32_CFLAGS} -marm -c ${GUEST_DIR}/crt0_32.S -o ${o}/crt0.o
      COMMAND ${GUEST_CLANG} ${GUEST32_CFLAGS} -marm -c ${GUEST_DIR}/svc32.S -o ${o}/svc.o
      COMMAND ${GUEST_CLANG} ${GUEST32_CFLAGS} -m${isa} -c ${GUEST_DIR}/kernel_test.c -o ${o}/kernel_test.o
      COMMAND ${GUEST_LLD} -pie --no-dynamic-linker -z text -z norelro --hash-style=sysv -T ${GUEST_DIR}/link32.ld
              ${o}/crt0.o ${o}/svc.o ${o}/kernel_test.o -o ${o}/kernel_test.elf
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py ${o}/kernel_test.elf ${GUEST_OUT}/kernel_test_${isa}.nro
      DEPENDS ${GUEST_DIR}/crt0_32.S ${GUEST_DIR}/svc32.S ${GUEST_DIR}/kernel_test.c ${GUEST_DIR}/nx.h ${GUEST_DIR}/link32.ld
              ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py
      VERBATIM)
  endforeach()
  # The same programs as ExeFS directories (main.npdm + an LZ4-compressed, hash-checked "main"
  # NSO): exercises the NSO and NPDM loaders and the capabilities an NPDM grants.
  set(GUEST_EXEFS)
  foreach(v 64 arm thumb 36 noalias)
    if(v STREQUAL "36") # 64-bit code in the 36-bit address space of the first years' games
      set(elf ${GUEST_OUT}/kernel_test.elf)
      set(npdm_flags --space 1)
      set(dep ${GUEST_OUT}/kernel_test.nro)
    elseif(v STREQUAL "noalias")
      set(elf ${GUEST_OUT}/arm/kernel_test.elf)
      set(npdm_flags --32 --space 2)
      set(dep ${GUEST_OUT}/kernel_test_arm.nro)
    elseif(v STREQUAL "64")
      set(elf ${GUEST_OUT}/kernel_test.elf)
      set(npdm_flags)
      set(dep ${GUEST_OUT}/kernel_test.nro)
    else()
      set(elf ${GUEST_OUT}/${v}/kernel_test.elf)
      set(npdm_flags --32)
      set(dep ${GUEST_OUT}/kernel_test_${v}.nro)
    endif()
    set(d ${GUEST_OUT}/exefs_${v})
    add_custom_command(
      OUTPUT ${d}/main ${d}/main.npdm
      COMMAND ${CMAKE_COMMAND} -E make_directory ${d}
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknso.py ${elf} ${d}/main
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknpdm.py ${d}/main.npdm ${npdm_flags} --system-resource 0x1000000 --services sm:,csrng
      DEPENDS ${dep} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknso.py ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknpdm.py
      VERBATIM)
    list(APPEND GUEST_EXEFS ${d}/main ${d}/main.npdm)
  endforeach()
  add_custom_command( # a plug-in for jit:u (tests/test_services.c)
    OUTPUT ${GUEST_OUT}/jit_plugin.nro
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GUEST_OUT}
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -c ${GUEST_DIR}/jit_plugin_crt0.S -o ${GUEST_OUT}/jit_plugin_crt0.o
    COMMAND ${GUEST_CLANG} ${GUEST_CFLAGS} -fPIC -c ${GUEST_DIR}/jit_plugin.c -o ${GUEST_OUT}/jit_plugin.o
    COMMAND ${GUEST_LLD} -pie --export-dynamic --no-dynamic-linker -z text -z norelro --hash-style=sysv -T ${GUEST_DIR}/link.ld
            ${GUEST_OUT}/jit_plugin_crt0.o ${GUEST_OUT}/jit_plugin.o -o ${GUEST_OUT}/jit_plugin.elf
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py ${GUEST_OUT}/jit_plugin.elf ${GUEST_OUT}/jit_plugin.nro
    DEPENDS ${GUEST_DIR}/jit_plugin_crt0.S ${GUEST_DIR}/jit_plugin.c ${GUEST_DIR}/link.ld ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknro.py
    VERBATIM)
  add_custom_target(guest_programs ALL DEPENDS ${GUEST_OUT}/jit_plugin.nro ${GUEST_OUT}/kernel_test.nro ${GUEST_OUT}/smp_test.nro ${GUEST_OUT}/load_test.nro ${GUEST_OUT}/break_test.nro ${GUEST_OUT}/switch2/exefs/main ${GUEST_OUT}/switch2/exefs_nx2/main ${GUEST_OUT}/game_test.nro ${GUEST_OUT}/kernel_test_arm.nro ${GUEST_OUT}/kernel_test_thumb.nro ${GUEST_EXEFS})
  # Packaged content (NCA, NSP) built from the 64-bit ExeFS with SYNTHETIC keys by tools/mknca.py,
  # which encrypts with Python's "cryptography" package (independent of NEXUS's AES). Skipped,
  # and said so, when that package is missing.
  execute_process(COMMAND ${Python3_EXECUTABLE} -c "import cryptography" RESULT_VARIABLE NEXUS_PY_CRYPTO OUTPUT_QUIET ERROR_QUIET)
  if(NEXUS_PY_CRYPTO EQUAL 0)
    set(CONTENT_OUT ${GUEST_OUT}/content)
    add_custom_command(
      OUTPUT ${CONTENT_OUT}/program.nca ${CONTENT_OUT}/game.nsp ${CONTENT_OUT}/test.keys
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknca.py ${GUEST_OUT}/exefs_64 ${CONTENT_OUT}
      DEPENDS ${GUEST_OUT}/exefs_64/main ${GUEST_OUT}/exefs_64/main.npdm ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknca.py ${CMAKE_CURRENT_SOURCE_DIR}/tools/zstdenc.py
      VERBATIM)
    add_custom_target(guest_content ALL DEPENDS ${CONTENT_OUT}/program.nca)
    # the very small game as a user has games: an NSP with control data, and its update (app/tools/uitest)
    set(d ${GUEST_OUT}/exefs_game)
    add_custom_command(
      OUTPUT ${GUEST_OUT}/game_content/base.nsp
      COMMAND ${CMAKE_COMMAND} -E make_directory ${d}
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknso.py ${GUEST_OUT}/game/game_test.elf ${d}/main
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknpdm.py ${d}/main.npdm --program-id 0x0100000000AB0000 --services sm:,nvdrv,vi:u,hid,appletOE,acc:u0,audren:u
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknca.py ${d} ${GUEST_OUT}/game_content "--name=Colour Test"
      DEPENDS ${GUEST_OUT}/game_test.nro ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknso.py ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknpdm.py ${CMAKE_CURRENT_SOURCE_DIR}/tools/mknca.py ${CMAKE_CURRENT_SOURCE_DIR}/tools/zstdenc.py
      VERBATIM)
    add_custom_target(guest_game_nsp ALL DEPENDS ${GUEST_OUT}/game_content/base.nsp)
    add_test(NAME fs COMMAND test_fs ${CONTENT_OUT})
    add_test(NAME content COMMAND test_content ${CONTENT_OUT})
    # the game with its updates and an add-on: the update's program runs
    add_test(NAME guest_content_update COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py
             $<TARGET_FILE:nexus_run> ${CONTENT_OUT}/base.nsp 79 --keys=${CONTENT_OUT}/test.keys --extra=${CONTENT_OUT}/update.nsp --extra=${CONTENT_OUT}/addon.nsp
             --firmware=${CONTENT_OUT}/registered SendSyncRequest CreateThread)
    foreach(c program.nca game.nsp base.nsz base_blocks.nsz game.nsz base.xci base.xcz base.nup main_zstd.nso main_zbic.nso)
      add_test(NAME guest_content_${c} COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py
               $<TARGET_FILE:nexus_run> ${CONTENT_OUT}/${c} 79 --keys=${CONTENT_OUT}/test.keys SendSyncRequest CreateThread)
    endforeach()
  else()
    message(STATUS "Python 'cryptography' missing: NCA/NSP content tests use AES vectors only (test_fs without fixtures)")
    add_test(NAME fs COMMAND test_fs)
    add_test(NAME content COMMAND test_content)
  endif()
  # ExeFS runs: same expectations as the NRO runs
  foreach(v 64 arm thumb 36 noalias)
    add_test(NAME guest_exefs_${v} COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py
             $<TARGET_FILE:nexus_run> ${GUEST_OUT}/exefs_${v} 79
             ArbitrateLock ArbitrateUnlock WaitProcessWideKeyAtomic SignalProcessWideKey WaitForAddress SignalToAddress
             CancelSynchronization CreateThread SendSyncRequest ConnectToNamedPort MapMemory SetHeapSize)
  endforeach()
  # the 64-bit guest program on the recompiler (same expectations as on the interpreter)
  add_test(NAME guest_kernel_jit COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py
           $<TARGET_FILE:nexus_run> ${GUEST_OUT}/kernel_test.nro 79 --jit
           ArbitrateLock ArbitrateUnlock WaitProcessWideKeyAtomic SignalProcessWideKey WaitForAddress SignalToAddress
           CancelSynchronization CreateThread SendSyncRequest ConnectToNamedPort MapMemory SetHeapSize)
  add_test(NAME guest_jit_same_as_interpreter COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/compare_runs.py
           $<TARGET_FILE:nexus_run> ${GUEST_OUT}/kernel_test.nro --jit)
  # code that runs on several cores at once: a host thread per core, and the deterministic scheduler
  foreach(mode "" "--core-threads" "--jit" "--jit;--core-threads" "--jit;--core-threads;--gpu-thread")
    string(REPLACE ";" "" name "guest_smp${mode}")
    string(REPLACE "--" "_" name "${name}")
    set(waits "")
    if(NOT "${mode}" MATCHES "core-threads") # (in real time nobody may have to wait)
      set(waits SignalProcessWideKey WaitForAddress)
    endif()
    add_test(NAME ${name} COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py
             $<TARGET_FILE:nexus_run> ${GUEST_OUT}/smp_test.nro 21 ${mode} SetThreadCoreMask GetThreadCoreMask SetThreadActivity MapMemory ${waits})
  endforeach()
  foreach(mode "" "--jit" "--jit;--core-threads")
    string(REPLACE ";" "" name "guest_switch2${mode}")
    string(REPLACE "--" "_" name "${name}")
    add_test(NAME ${name} COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py $<TARGET_FILE:nexus_run> ${GUEST_OUT}/switch2/exefs 16 ${mode})
  endforeach()
  add_test(NAME guest_nx2 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py $<TARGET_FILE:nexus_run> ${GUEST_OUT}/switch2/exefs_nx2 66 --jit --core-threads --vulkan)
  set_tests_properties(guest_nx2 PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME guest_switch2_as_switch COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py $<TARGET_FILE:nexus_run> ${GUEST_OUT}/switch2/exefs1 3 --jit --core-threads)
  add_test(NAME guest_break COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_break_test.py $<TARGET_FILE:nexus_run> ${GUEST_OUT}/break_test.nro --jit --core-threads)
  foreach(mode "" "--jit" "--jit;--core-threads")
    string(REPLACE ";" "" name "guest_load${mode}")
    string(REPLACE "--" "_" name "${name}")
    add_test(NAME ${name} COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py $<TARGET_FILE:nexus_run> ${GUEST_OUT}/load_test.nro 18 ${mode} --sd=${GUEST_OUT}/${name}.sd)
  endforeach()
  foreach(mode "--core-threads" "--jit;--core-threads")
    string(REPLACE ";" "" name "guest_kernel${mode}")
    string(REPLACE "--" "_" name "${name}")
    add_test(NAME ${name} COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py
             $<TARGET_FILE:nexus_run> ${GUEST_OUT}/kernel_test.nro 79 ${mode})
  endforeach()
  foreach(isa arm thumb)
    add_test(NAME guest_kernel_${isa}_jit_core_threads COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py
             $<TARGET_FILE:nexus_run> ${GUEST_OUT}/kernel_test_${isa}.nro 79 --aarch32 --jit --core-threads)
    add_test(NAME guest_kernel_${isa} COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py
             $<TARGET_FILE:nexus_run> ${GUEST_OUT}/kernel_test_${isa}.nro 79 --aarch32
             ArbitrateLock ArbitrateUnlock WaitProcessWideKeyAtomic SignalProcessWideKey WaitForAddress SignalToAddress
             CancelSynchronization CreateThread SendSyncRequest ConnectToNamedPort MapMemory SetHeapSize
             WaitSynchronization GetInfo GetThreadId GetSystemTick)
    # the same 32-bit program on the recompiler's AArch32 front end: same results, and identical to
    # the interpreter run (guest output, kernel statistics, instruction count)
    add_test(NAME guest_kernel_${isa}_jit COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py
             $<TARGET_FILE:nexus_run> ${GUEST_OUT}/kernel_test_${isa}.nro 79 --aarch32 --jit
             ArbitrateLock ArbitrateUnlock WaitProcessWideKeyAtomic SignalProcessWideKey WaitForAddress SignalToAddress
             CancelSynchronization CreateThread SendSyncRequest ConnectToNamedPort MapMemory SetHeapSize
             WaitSynchronization GetInfo GetThreadId GetSystemTick)
    add_test(NAME guest_${isa}_jit_same_as_interpreter COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/compare_runs.py
             $<TARGET_FILE:nexus_run> ${GUEST_OUT}/kernel_test_${isa}.nro --aarch32 --jit)
  endforeach()
  add_test(NAME guest_kernel COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_guest_tests.py
           $<TARGET_FILE:nexus_run> ${GUEST_OUT}/kernel_test.nro 79
           ArbitrateLock ArbitrateUnlock WaitProcessWideKeyAtomic SignalProcessWideKey WaitForAddress SignalToAddress
           CancelSynchronization CreateThread SendSyncRequest ConnectToNamedPort MapMemory SetHeapSize)
else()
  message(STATUS "guest programs not built (clang, ld.lld or Python missing): guest_kernel test skipped")
endif()

# In real time, on as many host threads as a console has cores: not next to other tests
foreach(t guest_load_jit_core-threads guest_smp_core-threads guest_smp_jit_core-threads guest_smp_jit_core-threads_gpu-thread guest_kernel_core-threads
          guest_kernel_jit_core-threads guest_kernel_arm_jit_core_threads guest_kernel_thumb_jit_core_threads)
  if(TEST ${t})
    set_tests_properties(${t} PROPERTIES RUN_SERIAL TRUE TIMEOUT 300)
  endif()
endforeach()
# Tests with a window share the X server's keyboard focus and pointer: one at a time
foreach(t window engine_game engine_game_core_threads engine_abi engine_abi_core_threads vk_present)
  if(TEST ${t})
    set_tests_properties(${t} PROPERTIES RESOURCE_LOCK display)
  endif()
endforeach()
