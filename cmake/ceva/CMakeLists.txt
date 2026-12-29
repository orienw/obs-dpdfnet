# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.24)
project(obs-dpdfnet-ceva LANGUAGES C)

set(cpu "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
  set(cpu "${CMAKE_OSX_ARCHITECTURES}")
elseif(MSVC AND CMAKE_C_COMPILER_ARCHITECTURE_ID)
  set(cpu "${CMAKE_C_COMPILER_ARCHITECTURE_ID}")
endif()
string(TOLOWER "${cpu}" cpu)
if(cpu MATCHES "^(arm64|aarch64)$" AND CMAKE_SYSTEM_NAME MATCHES "^(Darwin|Linux)$")
  set(arm64 TRUE)
elseif(NOT (cpu MATCHES "^(x64|x86_64|amd64)$" AND (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR WIN32)))
  if(PROJECT_IS_TOP_LEVEL)
    message(FATAL_ERROR "Ceva W7A8 does not support ${CMAKE_SYSTEM_NAME} ${cpu}.")
  endif()
  return()
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  return()
endif()

if(WIN32 AND NOT PROJECT_IS_TOP_LEVEL)
  set(DPDFNET_CEVA_SDK "" CACHE PATH "Installed x64 SDK from cmake/ceva")
  find_path(ceva_include dpdfnet-ceva.h PATHS "${DPDFNET_CEVA_SDK}/include" NO_DEFAULT_PATH NO_CACHE REQUIRED)
  find_file(ceva_library obs-dpdfnet-ceva.lib PATHS "${DPDFNET_CEVA_SDK}/lib" NO_DEFAULT_PATH NO_CACHE REQUIRED)
  find_file(ceva_dll obs-dpdfnet-ceva.dll PATHS "${DPDFNET_CEVA_SDK}/bin" NO_DEFAULT_PATH NO_CACHE REQUIRED)
  add_library(dpdfnet-ceva SHARED IMPORTED GLOBAL)
  set_target_properties(dpdfnet-ceva PROPERTIES
    IMPORTED_LOCATION "${ceva_dll}" IMPORTED_IMPLIB "${ceva_library}"
    INTERFACE_INCLUDE_DIRECTORIES "${ceva_include}")
  return()
endif()
if(NOT CMAKE_C_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$" OR (WIN32 AND NOT MINGW))
  message(FATAL_ERROR "Use GCC or Clang to build the Ceva library, or LLVM-MinGW for its Windows DLL.")
endif()

include(FetchContent)
set(ceva_revision 8f26a6edbd0199778c19af83ac91672b4ed48ed6)
FetchContent_Declare(ceva_upstream
  URL "https://codeload.github.com/ceva-ip/DPDFNet/tar.gz/${ceva_revision}"
  URL_HASH SHA256=3667f32e2036aa2707a199045e566096e9eaa047099cfdf394f77cfb9ae8dbe1
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  SOURCE_SUBDIR optimized_inference/include
)
FetchContent_MakeAvailable(ceva_upstream)
set(upstream "${ceva_upstream_SOURCE_DIR}/optimized_inference")

# Patch a build-tree copy so the upstream checkout stays reusable for other builds.
find_package(Git REQUIRED)
set(stage "${CMAKE_CURRENT_BINARY_DIR}/ceva")
set(patches "${CMAKE_CURRENT_SOURCE_DIR}/obs-scratch.patch")
if(arm64)
  list(APPEND patches "${CMAKE_CURRENT_SOURCE_DIR}/arm64.patch")
  find_path(SIMDE_INCLUDE_DIR simde/x86/avx2.h HINTS "${SIMDe_INCLUDE_DIR}" REQUIRED)
else()
  list(APPEND patches "${CMAKE_CURRENT_SOURCE_DIR}/vnni.patch"
                      "${CMAKE_CURRENT_SOURCE_DIR}/affine.patch")
  include(CheckCSourceCompiles)
  include(CMakePushCheckState)
  cmake_push_check_state(RESET)
  set(CMAKE_REQUIRED_FLAGS "-mavx512f")
  set(CMAKE_REQUIRED_INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}")
  check_c_source_compiles([=[
    #include "gates-avx512.c"
    int main(void) { return dpdfnet_use_avx512f(); }
  ]=] DPDFNET_COMPILER_HAS_AVX512F)
  set(CMAKE_REQUIRED_FLAGS "-mavx512f -mavx512vnni")
  check_c_source_compiles([=[
    #include "matrix-avx512.c"
    int main(void) { return dpdfnet_use_avx512_vnni(); }
  ]=] DPDFNET_COMPILER_HAS_AVX512_VNNI)
  cmake_pop_check_state()
  if(DPDFNET_COMPILER_HAS_AVX512F)
    list(APPEND patches "${CMAKE_CURRENT_SOURCE_DIR}/avx512.patch")
    # Only these separately dispatched objects may require AVX-512.
    add_library(ceva-avx512 OBJECT gates-avx512.c)
    target_compile_options(ceva-avx512 PRIVATE -mavx512f -ffp-contract=off)
    set_target_properties(ceva-avx512 PROPERTIES POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
  endif()
  if(DPDFNET_COMPILER_HAS_AVX512_VNNI)
    list(APPEND patches "${CMAKE_CURRENT_SOURCE_DIR}/matrix-avx512.patch")
    add_library(ceva-avx512-vnni OBJECT matrix-avx512.c)
    target_compile_options(ceva-avx512-vnni PRIVATE -mavx512f -mavx512vnni -ffp-contract=off)
    set_target_properties(ceva-avx512-vnni PROPERTIES POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
  endif()
endif()
set(patch_version "${ceva_revision}")
foreach(patch IN LISTS patches)
  file(SHA256 "${patch}" patch_hash)
  string(APPEND patch_version ":${patch_hash}")
endforeach()
set(stamp "${stage}/patch-version")
if(EXISTS "${stamp}")
  file(READ "${stamp}" applied_version)
endif()
if(NOT patch_version STREQUAL applied_version)
  file(COPY "${upstream}/src" DESTINATION "${stage}" PATTERN "*.S" EXCLUDE)
  foreach(patch IN LISTS patches)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env
      "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}" "${GIT_EXECUTABLE}" apply "${patch}"
      WORKING_DIRECTORY "${stage}" COMMAND_ERROR_IS_FATAL ANY)
  endforeach()
  file(WRITE "${stamp}" "${patch_version}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${patches})
set(src "${stage}/src")

if(NOT arm64)
  # Compile the kernel to check both its intrinsics and its explicit VEX
  # assembly. The build host itself need not support AVX-VNNI.
  cmake_push_check_state(RESET)
  set(CMAKE_REQUIRED_FLAGS "-mavx2 -mfma -mavxvnni")
  set(CMAKE_REQUIRED_INCLUDES "${src}/private" "${src}/common" "${CMAKE_CURRENT_SOURCE_DIR}")
  set(CMAKE_REQUIRED_DEFINITIONS -DDPDF_MODEL_SIZE=8 -DDPDF_X86_DISPATCH -DDPDF_HAS_AVX_VNNI)
  set(CMAKE_REQUIRED_LIBRARIES m)
  check_c_source_compiles([=[
    #include "int8_vnni.c"
    int main(void) { return __builtin_cpu_supports("avxvnni"); }
  ]=] DPDFNET_COMPILER_HAS_AVX_VNNI)
  cmake_pop_check_state()
endif()

foreach(size IN ITEMS 2 8)
  set(weights${size} "${upstream}/models/dpdfnet${size}_48khz_hr/weights.f32")
  add_library(ceva${size} OBJECT
    "${src}/model_backend.c" "${src}/models/dpdfnet${size}_48khz_hr/generated_model.c"
    "${src}/common/full_ops.c" "${src}/common/dpdf_dprnn.c" "${src}/common/avx2.c"
    "${src}/common/int8.c" "${src}/common/extended_ops.c")
  target_include_directories(ceva${size} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  if(arm64)
    target_include_directories(ceva${size} PRIVATE "${SIMDE_INCLUDE_DIR}")
  else()
    target_sources(ceva${size} PRIVATE "${src}/common/fp16.c")
    if(TARGET ceva-avx512-vnni)
      target_compile_definitions(ceva${size} PRIVATE DPDF_HAS_AVX512_VNNI)
    endif()
    if(DPDFNET_COMPILER_HAS_AVX_VNNI)
      target_sources(ceva${size} PRIVATE "${src}/common/int8_vnni.c")
      target_compile_definitions(ceva${size} PRIVATE DPDF_HAS_AVX_VNNI)
    endif()
  endif()
  set_target_properties(ceva${size} PROPERTIES POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
  target_include_directories(ceva${size} PRIVATE "${upstream}/include" "${src}" "${src}/private")
  target_compile_options(ceva${size} PRIVATE -include "${src}/private/namespace${size}.h"
    -ffp-contract=off -fno-math-errno)
  target_compile_definitions(ceva${size} PRIVATE DPDF_MODEL_SIZE=${size} DPDF_X86_DISPATCH)
endforeach()

# Keep feature detection and graph entry points at the baseline ISA.
if(arm64 AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set_source_files_properties("${src}/common/int8.c" PROPERTIES COMPILE_OPTIONS "-march=armv8-a+dotprod")
elseif(NOT arm64)
  set_source_files_properties("${src}/common/avx2.c" "${src}/common/int8.c"
    PROPERTIES COMPILE_OPTIONS "-mavx2;-mfma")
  set_source_files_properties("${src}/common/int8_vnni.c" PROPERTIES COMPILE_OPTIONS "-mavx2;-mfma;-mavxvnni")
  set_source_files_properties("${src}/common/fp16.c" PROPERTIES COMPILE_OPTIONS "-mavx2;-mfma;-mf16c")
endif()

file(SHA256 "${weights2}" sha2)
file(SHA256 "${weights8}" sha8)
if(NOT sha2 STREQUAL "cb7248b8fccbff7b32f254ec2ed0061e604514b2ccd98d997cd081a876424e7b" OR
   NOT sha8 STREQUAL "5a5bb67a8619090c54dc2793536fe813fe38123b236d445f3433aafe3075529d")
  message(FATAL_ERROR "Ceva model weights do not match the pinned models.")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${weights2}" "${weights8}")
configure_file(weights.c.in weights.c @ONLY)
set(weights_c "${CMAKE_CURRENT_BINARY_DIR}/weights.c")
set_source_files_properties("${weights_c}" PROPERTIES OBJECT_DEPENDS "${weights2};${weights8}")
if(WIN32)
  set(kind SHARED)
  set(exports obs-dpdfnet-ceva.def)
else()
  set(kind STATIC)
endif()
add_library(dpdfnet-ceva ${kind} "${src}/runtime.c" "${weights_c}" cpu.c ${exports}
  $<TARGET_OBJECTS:ceva2> $<TARGET_OBJECTS:ceva8>)
target_include_directories(dpdfnet-ceva PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${upstream}/include")
set_target_properties(dpdfnet-ceva PROPERTIES POSITION_INDEPENDENT_CODE ON OUTPUT_NAME obs-dpdfnet-ceva)
target_link_libraries(dpdfnet-ceva PRIVATE m)
if(TARGET ceva-avx512-vnni)
  target_link_libraries(dpdfnet-ceva PRIVATE ceva-avx512-vnni)
  target_compile_definitions(dpdfnet-ceva PRIVATE DPDF_HAS_AVX512_VNNI)
endif()
if(TARGET ceva-avx512)
  target_link_libraries(dpdfnet-ceva PRIVATE ceva-avx512)
  target_compile_definitions(dpdfnet-ceva PRIVATE DPDF_HAS_AVX512F)
  if(DPDFNET_BUILD_TESTS)
    enable_testing()
    add_executable(ceva-gates-test ../../tests/ceva-gates-test.c)
    target_include_directories(ceva-gates-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${src}/private")
    target_compile_options(ceva-gates-test PRIVATE -include "${src}/private/namespace8.h")
    target_compile_definitions(ceva-gates-test PRIVATE DPDF_X86_DISPATCH)
    target_link_libraries(ceva-gates-test PRIVATE ceva8 ceva-avx512 m)
    if(TARGET ceva-avx512-vnni)
      target_link_libraries(ceva-gates-test PRIVATE ceva-avx512-vnni)
    endif()
    add_test(NAME ceva-gates COMMAND ceva-gates-test)
    set_tests_properties(ceva-gates PROPERTIES SKIP_RETURN_CODE 77)
  endif()
endif()

if(DPDFNET_BUILD_TESTS AND NOT arm64 AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # Ceva's reference tests use mmap guard pages around the packed weights.
  enable_testing()
  foreach(test IN ITEMS int8 cm)
    add_executable(ceva-${test}-test "${upstream}/tests/${test}_contract.c")
    target_include_directories(ceva-${test}-test PRIVATE "${src}/private")
    target_compile_options(ceva-${test}-test PRIVATE -include "${src}/private/namespace8.h"
      -ffp-contract=off -frounding-math)
    target_compile_definitions(ceva-${test}-test PRIVATE DPDF_X86_DISPATCH)
    target_link_libraries(ceva-${test}-test PRIVATE dpdfnet-ceva)
    add_test(NAME ceva-${test} COMMAND ceva-${test}-test)
    set_tests_properties(ceva-${test} PROPERTIES SKIP_RETURN_CODE 77)
  endforeach()
endif()

if(WIN32)
  # COFF import library for the MSVC plugin and its test executables.
  set_target_properties(dpdfnet-ceva PROPERTIES PREFIX "" IMPORT_PREFIX "" IMPORT_SUFFIX ".lib")
  install(TARGETS dpdfnet-ceva RUNTIME DESTINATION bin ARCHIVE DESTINATION lib)
  install(FILES dpdfnet-ceva.h "${upstream}/include/dpdfnet.h" DESTINATION include)
  install(FILES "${upstream}/LICENSE" "${CMAKE_CURRENT_SOURCE_DIR}/../../THIRD_PARTY.md"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../LICENSES/GPL-3.0.txt" DESTINATION share/licenses/obs-dpdfnet-ceva)
endif()
