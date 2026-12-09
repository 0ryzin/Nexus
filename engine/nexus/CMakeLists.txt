# SPDX-License-Identifier: GPL-3.0-or-later
# NEXUS-owned engine components (Stage 2). Standalone: no dependency on the upstream-derived engine
# tree, so each component can be built and tested on its own. They are not yet linked into
# nexus_engine; see docs/STAGE2.md for the plan and the current status.
cmake_minimum_required(VERSION 3.20)
project(nexus_core LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
include(CTest)
# clang-cl (the Windows engine toolchain) takes MSVC-style options; -Wall there means -Weverything.
if(MSVC)
  set(NEXUS_WARNINGS /W4)
else()
  set(NEXUS_WARNINGS -Wall -Wextra)
endif()

add_library(nexus_cpu STATIC cpu/a64_decode.cpp cpu/a64_decode_simd.cpp cpu/a64_interp.cpp cpu/a64_simd.cpp cpu/a64_crypto.cpp cpu/softfloat.cpp)
target_include_directories(nexus_cpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(nexus_cpu PRIVATE ${NEXUS_WARNINGS})

add_library(nexus_memory STATIC memory/address_space.cpp)
target_include_directories(nexus_memory PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(nexus_memory PRIVATE ${NEXUS_WARNINGS})
find_package(Threads REQUIRED)
target_link_libraries(nexus_memory PUBLIC Threads::Threads)

add_library(nexus_kernel STATIC kernel/handle_table.cpp kernel/svc.cpp kernel/cpu_bridge.cpp kernel/hipc.cpp)
target_include_directories(nexus_kernel PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(nexus_kernel PRIVATE ${NEXUS_WARNINGS})
target_link_libraries(nexus_kernel PUBLIC nexus_cpu nexus_memory)

add_executable(decode_dump tools/decode_dump.cpp)
target_link_libraries(decode_dump PRIVATE nexus_cpu)

add_executable(test_cpu tests/test_cpu.cpp)
target_include_directories(test_cpu PRIVATE tests)
target_link_libraries(test_cpu PRIVATE nexus_cpu)
add_test(NAME cpu COMMAND test_cpu)

add_executable(test_memory tests/test_memory.cpp)
target_link_libraries(test_memory PRIVATE nexus_memory nexus_cpu)
add_test(NAME memory COMMAND test_memory)

add_executable(test_kernel tests/test_kernel.cpp)
target_include_directories(test_kernel PRIVATE tests)
target_link_libraries(test_kernel PRIVATE nexus_kernel)
add_test(NAME kernel COMMAND test_kernel)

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
  add_test(NAME decode_vs_llvm COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/decode_check.py $<TARGET_FILE:decode_dump> 150000 1)
endif()
