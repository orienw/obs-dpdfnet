# SPDX-License-Identifier: GPL-2.0-or-later

cmake_minimum_required(VERSION 3.24)

# project() takes the numeric part of VERSION. The plugin reports the full
# version, including pre-release suffixes such as b1 and -rc1.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" dpdfnet_version)
string(STRIP "${dpdfnet_version}" dpdfnet_version)
if(NOT dpdfnet_version MATCHES "^([0-9]+[.][0-9]+[.][0-9]+)(-[A-Za-z0-9.]+|[A-Za-z][A-Za-z0-9.]*)?$")
  message(FATAL_ERROR "Invalid VERSION '${dpdfnet_version}'. Use a version "
    "such as 1.2.0, 1.2.0b1, or 1.2.0-beta.1.")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS VERSION)

project(obs-dpdfnet VERSION ${CMAKE_MATCH_1} LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

option(DPDFNET_FETCH_KISSFFT "Fetch KissFFT at configure time" ON)
option(DPDFNET_BUILD_MODEL_SMOKE "Build the standalone DPDFNet model smoke test" OFF)
option(DPDFNET_BUILD_STREAM_DUMP "Build the standalone DPDFNet stream parity dumper" OFF)
option(DPDFNET_BUILD_QUALITY_BENCHMARK "Build the opt-in local quality benchmark" OFF)
option(DPDFNET_BUILD_PROCESSOR_BENCHMARK "Build the processor timing benchmark" OFF)
option(DPDFNET_BUILD_TESTS "Build processor, model contract, and filter lifecycle tests" OFF)
option(DPDFNET_ENABLE_CEVA "Include the Ceva W7A8 backend on supported targets" OFF)
option(DPDFNET_COPY_RUNTIME_DEPENDENCIES "Copy ONNX Runtime shared libraries next to CMake-built binaries" ON)
option(DPDFNET_INSTALL_RUNTIME_DEPENDENCIES "Install ONNX Runtime shared libraries with the OBS plugin" ON)
option(DPDFNET_WARNINGS_AS_ERRORS "Fail on compiler warnings in this project's own code" OFF)

set(DPDFNET_PLUGIN_VERSION "${dpdfnet_version}")
if(APPLE)
  # OBS loads a macOS plugin as a bundle.
  set(default_plugin_destination "obs-dpdfnet.plugin/Contents/MacOS")
  set(default_data_destination "obs-dpdfnet.plugin/Contents/Resources")
elseif(WIN32)
  # A plugin folder for %ProgramData%\obs-studio\plugins.
  set(default_plugin_destination "obs-dpdfnet/bin/64bit")
  set(default_data_destination "obs-dpdfnet/data")
else()
  set(default_plugin_destination "obs-plugins/64bit")
  set(default_data_destination "data/obs-plugins/obs-dpdfnet")
endif()
set(DPDFNET_PLUGIN_DESTINATION "${default_plugin_destination}" CACHE STRING "Install destination for the OBS plugin binary")
set(DPDFNET_DATA_DESTINATION "${default_data_destination}" CACHE STRING "Install destination for OBS plugin data")

set(DPDFNET_PLATFORM_COMPILE_DEFINITIONS)
if(WIN32)
  list(APPEND DPDFNET_PLATFORM_COMPILE_DEFINITIONS NOMINMAX)
endif()

find_package(libobs CONFIG REQUIRED)
find_package(ONNXRuntime REQUIRED)
find_package(Threads REQUIRED)

# The plugin links and ships these. The bundled ONNX Runtime gets a private
# name: the dynamic loader shares libraries by soname, on macOS by install
# name, and on Windows by file name, across all plugins, so another ONNX-based
# plugin's ONNX Runtime would otherwise replace ours, or ours theirs, whichever
# loads first.
set(DPDFNET_ONNXRUNTIME_TARGET ONNXRuntime::ONNXRuntime)
set(DPDFNET_PLUGIN_RUNTIME_DEPENDENCIES ${ONNXRUNTIME_RUNTIME_DEPENDENCIES})
set(stock_onnxruntime "${ONNXRUNTIME_LIBRARY}")
set(private_onnxruntime)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND DPDFNET_INSTALL_RUNTIME_DEPENDENCIES)
  find_program(DPDFNET_PATCHELF patchelf)
  if(DPDFNET_PATCHELF)
    set(private_onnxruntime_soname "libonnxruntime_dpdfnet.so")
    set(private_onnxruntime
      "${CMAKE_BINARY_DIR}/onnxruntime-private/${private_onnxruntime_soname}")
    set(rename_private_onnxruntime
      COMMAND "${DPDFNET_PATCHELF}" --set-soname "${private_onnxruntime_soname}"
        "${private_onnxruntime}")
  else()
    message(WARNING "patchelf was not found, so the bundled ONNX Runtime keeps "
      "its stock soname and can clash with another ONNX-based OBS plugin. "
      "Install patchelf and reconfigure to give it a private name.")
  endif()
elseif(APPLE AND DPDFNET_INSTALL_RUNTIME_DEPENDENCIES)
  find_program(DPDFNET_CODESIGN codesign REQUIRED)
  set(private_onnxruntime_soname "@rpath/libonnxruntime_dpdfnet.dylib")
  set(private_onnxruntime
    "${CMAKE_BINARY_DIR}/onnxruntime-private/libonnxruntime_dpdfnet.dylib")
  # Renaming invalidates the signature, and Apple silicon loads only signed
  # code, so sign the copy again.
  set(rename_private_onnxruntime
    COMMAND "${CMAKE_INSTALL_NAME_TOOL}" -id "${private_onnxruntime_soname}"
      "${private_onnxruntime}"
    COMMAND "${DPDFNET_CODESIGN}" --force --sign - "${private_onnxruntime}")
elseif(WIN32 AND DPDFNET_INSTALL_RUNTIME_DEPENDENCIES)
  set(stock_onnxruntime "${ONNXRUNTIME_RUNTIME_LIBRARY}")
  set(private_onnxruntime
    "${CMAKE_BINARY_DIR}/onnxruntime-private/onnxruntime_dpdfnet.dll")
  # Windows binds a DLL by file name, so a copy under the private name is
  # enough, with an import library that names it.
  set(private_onnxruntime_import
    "${CMAKE_BINARY_DIR}/onnxruntime-private/onnxruntime_dpdfnet.lib")
  include(cmake/windows/import-library.cmake)
  dpdfnet_import_library("${stock_onnxruntime}" onnxruntime_dpdfnet.dll
    "${private_onnxruntime_import}")
endif()
if(WIN32)
  # The Windows runtime reports telemetry through ETW, which the plugin turns
  # off. The macOS and Linux runtimes upload it to Microsoft, and the plugin's
  # opt-out for that is not applied on Windows. Refuse a Windows runtime that
  # carries the uploader until it is.
  file(READ "${ONNXRUNTIME_RUNTIME_LIBRARY}" runtime_bytes HEX)
  foreach(marker IN ITEMS ORT_DISABLE_TELEMETRY events.data.microsoft.com)
    string(HEX "${marker}" narrow)
    string(REGEX REPLACE "(..)" "\\100" wide "${narrow}")
    foreach(bytes IN ITEMS ${narrow} ${wide})
      string(FIND "${runtime_bytes}" "${bytes}" found)
      if(NOT found EQUAL -1)
        message(FATAL_ERROR "${ONNXRUNTIME_RUNTIME_LIBRARY} contains "
          "Microsoft's telemetry uploader ('${marker}'). Extend "
          "DpdfnetModel::disable_telemetry() to Windows before using it.")
      endif()
    endforeach()
  endforeach()
  unset(runtime_bytes)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${ONNXRUNTIME_RUNTIME_LIBRARY}")
endif()
if(private_onnxruntime)
  # Made at build time from the stock library, so replacing ONNX Runtime in
  # place refreshes the private copy instead of linking a stale one.
  add_custom_command(
    OUTPUT "${private_onnxruntime}"
    COMMAND "${CMAKE_COMMAND}" -E copy "${stock_onnxruntime}"
      "${private_onnxruntime}"
    ${rename_private_onnxruntime}
    DEPENDS "${stock_onnxruntime}"
    VERBATIM
  )
  add_custom_target(dpdfnet-private-onnxruntime
    DEPENDS "${private_onnxruntime}")
  add_library(ONNXRuntime::Private SHARED IMPORTED)
  set_target_properties(ONNXRuntime::Private PROPERTIES
    IMPORTED_LOCATION "${private_onnxruntime}"
    IMPORTED_SONAME "${private_onnxruntime_soname}"
    IMPORTED_IMPLIB "${private_onnxruntime_import}"
    INTERFACE_INCLUDE_DIRECTORIES "${ONNXRUNTIME_INCLUDE_DIR}"
  )
  set(DPDFNET_ONNXRUNTIME_TARGET ONNXRuntime::Private)
  set(DPDFNET_PLUGIN_RUNTIME_DEPENDENCIES "${private_onnxruntime}")
  if(ONNXRUNTIME_PROVIDERS_SHARED_LIBRARY)
    list(APPEND DPDFNET_PLUGIN_RUNTIME_DEPENDENCIES
      "${ONNXRUNTIME_PROVIDERS_SHARED_LIBRARY}")
  endif()
endif()

if(DPDFNET_FETCH_KISSFFT)
  include(FetchContent)
  set(KISSFFT_DATATYPE "float" CACHE STRING "" FORCE)
  set(KISSFFT_OPENMP OFF CACHE BOOL "" FORCE)
  set(KISSFFT_PKGCONFIG OFF CACHE BOOL "" FORCE)
  set(KISSFFT_STATIC ON CACHE BOOL "" FORCE)
  set(KISSFFT_TEST OFF CACHE BOOL "" FORCE)
  set(KISSFFT_TOOLS OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    kissfft
    URL https://github.com/mborgerding/kissfft/archive/refs/tags/131.1.0.zip
    URL_HASH SHA256=9c2e19cc34ed910dcb509fd8ab561a523b923b6578703ace8c8f37f5a286bb25
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  )
  FetchContent_MakeAvailable(kissfft)
  set_property(TARGET kissfft PROPERTY POSITION_INDEPENDENT_CODE ON)
  # KissFFT is linked statically, so keep its headers, archive, and package
  # files out of the plugin install. It still builds as a dependency.
  set_property(DIRECTORY "${kissfft_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL ON)
  set(DPDFNET_KISSFFT_TARGET kissfft::kissfft)
else()
  find_package(kissfft CONFIG REQUIRED COMPONENTS float)
  set(DPDFNET_KISSFFT_TARGET kissfft::kissfft)
endif()

if(DPDFNET_ENABLE_CEVA)
  add_subdirectory(cmake/ceva)
endif()

# Copies the runtime libraries next to a target.
function(dpdfnet_copy_runtime_dependencies target)
  if(NOT DPDFNET_COPY_RUNTIME_DEPENDENCIES)
    return()
  endif()

  set(runtime_dependencies ${ARGN})
  if(NOT runtime_dependencies)
    set(runtime_dependencies ${ONNXRUNTIME_RUNTIME_DEPENDENCIES})
  endif()
  if(TARGET dpdfnet-ceva AND WIN32)
    list(APPEND runtime_dependencies "$<TARGET_FILE:dpdfnet-ceva>")
  endif()
  foreach(runtime_dependency IN LISTS runtime_dependencies)
    add_custom_command(TARGET ${target} POST_BUILD
      COMMAND "${CMAKE_COMMAND}"
        "-DSOURCE=${runtime_dependency}"
        "-DDESTINATION=$<TARGET_FILE_DIR:${target}>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/copy-runtime.cmake"
      VERBATIM
    )
  endforeach()
endfunction()

add_library(obs-dpdfnet MODULE
  src/dpdfnet-filter.cpp
  src/dpdfnet-model.cpp
  src/dpdfnet-processor.cpp
  src/dpdfnet-settings.cpp
  src/plugin-main.cpp
  src/stft.cpp
)

target_compile_definitions(obs-dpdfnet PRIVATE
  PLUGIN_NAME="obs-dpdfnet"
  PLUGIN_VERSION="${DPDFNET_PLUGIN_VERSION}"
  ${DPDFNET_PLATFORM_COMPILE_DEFINITIONS}
)

target_link_libraries(obs-dpdfnet PRIVATE
  OBS::libobs
  ${DPDFNET_ONNXRUNTIME_TARGET}
  Threads::Threads
  ${DPDFNET_KISSFFT_TARGET}
)
if(MSVC)
  target_compile_options(obs-dpdfnet PRIVATE "$<$<CONFIG:Release>:/Z7>")
  if(DPDFNET_FETCH_KISSFFT)
    target_compile_options(kissfft PRIVATE "$<$<CONFIG:Release>:/Z7>")
  endif()
  target_link_options(obs-dpdfnet PRIVATE
    "$<$<CONFIG:Release>:/DEBUG:FULL;/PDBALTPATH:obs-dpdfnet.pdb;/INCREMENTAL:NO;/OPT:REF;/OPT:ICF>")
endif()
if(TARGET dpdfnet-private-onnxruntime)
  add_dependencies(obs-dpdfnet dpdfnet-private-onnxruntime)
endif()

dpdfnet_copy_runtime_dependencies(obs-dpdfnet
  ${DPDFNET_PLUGIN_RUNTIME_DEPENDENCIES})

if(DPDFNET_BUILD_MODEL_SMOKE)
  add_executable(dpdfnet-model-smoke
    tools/model-smoke.cpp
    src/dpdfnet-model.cpp
    src/stft.cpp
  )
  target_link_libraries(dpdfnet-model-smoke PRIVATE
    ONNXRuntime::ONNXRuntime
    ${DPDFNET_KISSFFT_TARGET}
  )
  if(DPDFNET_PLATFORM_COMPILE_DEFINITIONS)
    target_compile_definitions(dpdfnet-model-smoke PRIVATE
      ${DPDFNET_PLATFORM_COMPILE_DEFINITIONS}
    )
  endif()
  dpdfnet_copy_runtime_dependencies(dpdfnet-model-smoke)
endif()

if(DPDFNET_BUILD_STREAM_DUMP)
  add_executable(dpdfnet-stream-dump
    tools/stream-dump.cpp
    src/dpdfnet-model.cpp
    src/dpdfnet-processor.cpp
    src/stft.cpp
  )
  target_link_libraries(dpdfnet-stream-dump PRIVATE
    OBS::libobs
    ONNXRuntime::ONNXRuntime
    ${DPDFNET_KISSFFT_TARGET}
  )
  if(DPDFNET_PLATFORM_COMPILE_DEFINITIONS)
    target_compile_definitions(dpdfnet-stream-dump PRIVATE
      ${DPDFNET_PLATFORM_COMPILE_DEFINITIONS}
    )
  endif()
  dpdfnet_copy_runtime_dependencies(dpdfnet-stream-dump)
endif()

if(DPDFNET_BUILD_QUALITY_BENCHMARK)
  add_executable(dpdfnet-quality-benchmark
    tools/quality-benchmark.cpp
    src/dpdfnet-model.cpp
    src/dpdfnet-processor.cpp
    src/stft.cpp
  )
  target_link_libraries(dpdfnet-quality-benchmark PRIVATE
    OBS::libobs
    ONNXRuntime::ONNXRuntime
    ${DPDFNET_KISSFFT_TARGET}
  )
  if(DPDFNET_PLATFORM_COMPILE_DEFINITIONS)
    target_compile_definitions(dpdfnet-quality-benchmark PRIVATE
      ${DPDFNET_PLATFORM_COMPILE_DEFINITIONS}
    )
  endif()
  dpdfnet_copy_runtime_dependencies(dpdfnet-quality-benchmark)
endif()

if(DPDFNET_BUILD_PROCESSOR_BENCHMARK)
  add_executable(dpdfnet-processor-benchmark
    tools/processor-benchmark.cpp
    src/dpdfnet-model.cpp
    src/dpdfnet-processor.cpp
    src/stft.cpp
  )
  target_link_libraries(dpdfnet-processor-benchmark PRIVATE
    OBS::libobs
    ONNXRuntime::ONNXRuntime
    ${DPDFNET_KISSFFT_TARGET}
  )
  if(DPDFNET_PLATFORM_COMPILE_DEFINITIONS)
    target_compile_definitions(dpdfnet-processor-benchmark PRIVATE
      ${DPDFNET_PLATFORM_COMPILE_DEFINITIONS}
    )
  endif()
  dpdfnet_copy_runtime_dependencies(dpdfnet-processor-benchmark)
endif()

if(DPDFNET_BUILD_TESTS)
  enable_testing()
  add_executable(obs-dpdfnet-tests
    tests/dpdfnet-tests.cpp
    src/dpdfnet-model.cpp
    src/dpdfnet-processor.cpp
    src/dpdfnet-settings.cpp
    src/stft.cpp
  )
  target_link_libraries(obs-dpdfnet-tests PRIVATE
    OBS::libobs
    ONNXRuntime::ONNXRuntime
    Threads::Threads
    ${DPDFNET_KISSFFT_TARGET}
  )
  if(DPDFNET_PLATFORM_COMPILE_DEFINITIONS)
    target_compile_definitions(obs-dpdfnet-tests PRIVATE
      ${DPDFNET_PLATFORM_COMPILE_DEFINITIONS}
    )
  endif()
  dpdfnet_copy_runtime_dependencies(obs-dpdfnet-tests)

  add_executable(obs-dpdfnet-filter-tests
    tests/dpdfnet-filter-tests.cpp
    src/dpdfnet-filter.cpp
    src/dpdfnet-model.cpp
    src/dpdfnet-processor.cpp
    src/dpdfnet-settings.cpp
    src/stft.cpp
  )
  add_dependencies(obs-dpdfnet-filter-tests obs-dpdfnet)
  target_compile_definitions(obs-dpdfnet-filter-tests PRIVATE
    PLUGIN_NAME="obs-dpdfnet"
    PLUGIN_VERSION="${DPDFNET_PLUGIN_VERSION}"
    DPDFNET_FILTER_TEST_HOOKS
    ${DPDFNET_PLATFORM_COMPILE_DEFINITIONS}
  )
  target_link_libraries(obs-dpdfnet-filter-tests PRIVATE
    OBS::libobs
    ONNXRuntime::ONNXRuntime
    Threads::Threads
    ${DPDFNET_KISSFFT_TARGET}
  )
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Match Windows DLL isolation: count plugin allocations, not allocations
    # inside shared dependencies that ELF symbol interposition would intercept.
    target_link_options(obs-dpdfnet-filter-tests PRIVATE
      "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/tests/filter-allocations.ld"
    )
    set_property(TARGET obs-dpdfnet-filter-tests APPEND PROPERTY LINK_DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/filter-allocations.ld"
    )
    if(TARGET dpdfnet-ceva)
      # Ceva is C and links statically here. Include its heap calls in the probe.
      target_link_options(obs-dpdfnet-filter-tests PRIVATE
        "LINKER:--wrap=malloc,--wrap=calloc,--wrap=realloc")
      target_compile_definitions(obs-dpdfnet-filter-tests PRIVATE DPDFNET_WRAP_C_ALLOCATIONS)
    endif()
  elseif(APPLE)
    # The same on macOS, where every library would otherwise bind to the
    # allocation operators the executable exports.
    target_link_options(obs-dpdfnet-filter-tests PRIVATE
      "LINKER:-unexported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/tests/filter-allocations-macos.txt"
    )
    set_property(TARGET obs-dpdfnet-filter-tests APPEND PROPERTY LINK_DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/filter-allocations-macos.txt"
    )
  endif()
  dpdfnet_copy_runtime_dependencies(obs-dpdfnet-filter-tests)

  add_executable(dpdfnet-model-contract-test
    tests/model-contract-test.cpp
    src/dpdfnet-model.cpp
  )
  target_link_libraries(dpdfnet-model-contract-test PRIVATE
    ONNXRuntime::ONNXRuntime
  )
  if(DPDFNET_PLATFORM_COMPILE_DEFINITIONS)
    target_compile_definitions(dpdfnet-model-contract-test PRIVATE
      ${DPDFNET_PLATFORM_COMPILE_DEFINITIONS}
    )
  endif()
  dpdfnet_copy_runtime_dependencies(dpdfnet-model-contract-test)

  add_executable(dpdfnet-reference-check
    tools/reference-check.cpp
    src/dpdfnet-model.cpp
    src/stft.cpp
  )
  target_link_libraries(dpdfnet-reference-check PRIVATE
    ONNXRuntime::ONNXRuntime
    ${DPDFNET_KISSFFT_TARGET}
  )
  if(DPDFNET_PLATFORM_COMPILE_DEFINITIONS)
    target_compile_definitions(dpdfnet-reference-check PRIVATE
      ${DPDFNET_PLATFORM_COMPILE_DEFINITIONS}
    )
  endif()
  dpdfnet_copy_runtime_dependencies(dpdfnet-reference-check)

  add_test(NAME model-manifest COMMAND "${CMAKE_COMMAND}"
    "-DMODELS=${CMAKE_CURRENT_SOURCE_DIR}/models"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/model-manifest-test.cmake"
  )
  add_test(NAME model-contract COMMAND dpdfnet-model-contract-test
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/model-contract"
    "${CMAKE_CURRENT_SOURCE_DIR}/models/dpdfnet8_48khz_hr.onnx"
    "${CMAKE_CURRENT_SOURCE_DIR}/models/dpdfnet2_48khz_hr.onnx"
  )
  add_test(NAME processor COMMAND obs-dpdfnet-tests
    "${CMAKE_CURRENT_SOURCE_DIR}/models/dpdfnet8_48khz_hr.onnx"
    "${CMAKE_CURRENT_SOURCE_DIR}/models/dpdfnet2_48khz_hr.onnx"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/model-contract"
  )
  add_test(NAME filter-integration COMMAND obs-dpdfnet-filter-tests
    "${CMAKE_CURRENT_SOURCE_DIR}/models/dpdfnet8_48khz_hr.onnx"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/model-contract"
    $<TARGET_FILE:obs-dpdfnet>
  )
  add_test(NAME speech-reference COMMAND dpdfnet-reference-check
    "${CMAKE_CURRENT_SOURCE_DIR}/models"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/speech-reference"
  )
  if(TARGET dpdfnet-ceva)
    add_test(NAME ceva-speech-reference COMMAND dpdfnet-reference-check
      "${CMAKE_CURRENT_SOURCE_DIR}/models"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/speech-reference" --ceva)
    set_tests_properties(ceva-speech-reference PROPERTIES SKIP_RETURN_CODE 77)
  endif()
  set(dpdfnet_test_names processor filter-integration)

  if(DPDFNET_BUILD_QUALITY_BENCHMARK)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME quality-benchmark COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/quality-benchmark-tests.py"
      $<TARGET_FILE:dpdfnet-quality-benchmark>
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/model-contract"
    )
    list(APPEND dpdfnet_test_names quality-benchmark)
  endif()

  # Installs into the build tree and loads that copy the way OBS does, so the
  # install layout, runtime library lookup, bundled models, and locale are
  # tested together. Needs relative destinations and the bundled runtime.
  if(DPDFNET_INSTALL_RUNTIME_DEPENDENCIES AND
     NOT IS_ABSOLUTE "${DPDFNET_PLUGIN_DESTINATION}" AND
     NOT IS_ABSOLUTE "${DPDFNET_DATA_DESTINATION}")
    add_executable(dpdfnet-module-test tests/module-test.cpp)
    target_link_libraries(dpdfnet-module-test PRIVATE OBS::libobs)
    if(WIN32)
      # Windows looks for a DLL's dependencies beside the program first. In a
      # directory of its own, the test can find the plugin's runtime only
      # where the install put it.
      set_target_properties(dpdfnet-module-test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/module-test")
    endif()
    if(DPDFNET_PLATFORM_COMPILE_DEFINITIONS)
      target_compile_definitions(dpdfnet-module-test PRIVATE
        ${DPDFNET_PLATFORM_COMPILE_DEFINITIONS}
      )
    endif()

    set(test_install "${CMAKE_CURRENT_BINARY_DIR}/test-install")
    add_test(NAME install-stage COMMAND "${CMAKE_COMMAND}" -E rm -rf
      "${test_install}")
    add_test(NAME install-copy COMMAND "${CMAKE_COMMAND}"
      --install "${CMAKE_CURRENT_BINARY_DIR}" --prefix "${test_install}"
      --config $<CONFIG>
    )
    set_tests_properties(install-stage PROPERTIES
      FIXTURES_SETUP dpdfnet-install-clean)
    set_tests_properties(install-copy PROPERTIES
      FIXTURES_REQUIRED dpdfnet-install-clean
      FIXTURES_SETUP dpdfnet-install)
    add_test(NAME installed-module COMMAND dpdfnet-module-test
      "${test_install}/${DPDFNET_PLUGIN_DESTINATION}/$<TARGET_FILE_NAME:obs-dpdfnet>"
      "${test_install}/${DPDFNET_DATA_DESTINATION}"
    )
    set_tests_properties(installed-module PROPERTIES
      FIXTURES_REQUIRED dpdfnet-install)
    list(APPEND dpdfnet_test_names installed-module)

    # The macOS and Linux runtimes upload telemetry unless told not to. The
    # Windows one does not, which the configure step checks above.
    if(NOT WIN32)
      add_test(NAME telemetry-off COMMAND "${CMAKE_COMMAND}"
        "-DMODULE_TEST=$<TARGET_FILE:dpdfnet-module-test>"
        "-DMODULE=${test_install}/${DPDFNET_PLUGIN_DESTINATION}/$<TARGET_FILE_NAME:obs-dpdfnet>"
        "-DDATA=${test_install}/${DPDFNET_DATA_DESTINATION}"
        "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/telemetry-test"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/telemetry-test.cmake"
      )
      set_tests_properties(telemetry-off PROPERTIES
        FIXTURES_REQUIRED dpdfnet-install)
    endif()
  endif()

  if(WIN32)
    # Use the runtime directory from the imported OBS target. This also makes
    # obs.dll's own adjacent dependencies available without relying on the
    # shell's ambient PATH or copying only part of the OBS runtime.
    set_tests_properties(${dpdfnet_test_names} PROPERTIES
      ENVIRONMENT_MODIFICATION
        "PATH=path_list_prepend:$<TARGET_FILE_DIR:OBS::libobs>"
    )
  endif()
endif()

if(TARGET dpdfnet-ceva)
  foreach(target obs-dpdfnet dpdfnet-processor-benchmark
                 dpdfnet-quality-benchmark obs-dpdfnet-tests
                 obs-dpdfnet-filter-tests dpdfnet-reference-check)
    if(TARGET ${target})
      target_link_libraries(${target} PRIVATE dpdfnet-ceva)
      target_compile_definitions(${target} PRIVATE DPDFNET_HAVE_CEVA)
    endif()
  endforeach()
  if(WIN32)
    install(FILES "$<TARGET_FILE:dpdfnet-ceva>" DESTINATION "${DPDFNET_PLUGIN_DESTINATION}")
  endif()
endif()

if(MSVC)
  set(dpdfnet_warning_options /W4 /permissive-)
else()
  set(dpdfnet_warning_options -Wall -Wextra -Wpedantic)
endif()
# KissFFT and other dependencies keep their own warning settings.
foreach(target obs-dpdfnet dpdfnet-model-smoke dpdfnet-stream-dump
               dpdfnet-quality-benchmark dpdfnet-processor-benchmark
               obs-dpdfnet-tests obs-dpdfnet-filter-tests
               dpdfnet-model-contract-test dpdfnet-module-test
               dpdfnet-reference-check)
  if(TARGET ${target})
    target_compile_options(${target} PRIVATE ${dpdfnet_warning_options})
    set_property(TARGET ${target} PROPERTY
      COMPILE_WARNING_AS_ERROR ${DPDFNET_WARNINGS_AS_ERRORS})
  endif()
endforeach()

# Export only the OBS entry points, which obs-module.h marks explicitly. GCC
# gives inline statics such as the ONNX Runtime C++ wrapper's cached API table
# STB_GNU_UNIQUE binding, and the loader shares those across plugins even under
# RTLD_LOCAL, so another ONNX-based plugin could hand us its runtime.
set_target_properties(obs-dpdfnet PROPERTIES
  PREFIX ""
  OUTPUT_NAME "obs-dpdfnet"
  C_VISIBILITY_PRESET hidden
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # Static libraries such as KissFFT and standard-library template
  # instantiations stay private too.
  target_link_options(obs-dpdfnet PRIVATE
    "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/exports.ld"
  )
  set_property(TARGET obs-dpdfnet APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/exports.ld"
  )
elseif(APPLE)
  target_link_options(obs-dpdfnet PRIVATE
    "LINKER:-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/src/exports-macos.txt"
  )
  set_property(TARGET obs-dpdfnet APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/exports-macos.txt"
  )
  # libobs appends .so to an extensionless path outside a .plugin bundle.
  set_target_properties(obs-dpdfnet PROPERTIES
    SUFFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/${default_plugin_destination}"
  )
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND DPDFNET_INSTALL_RUNTIME_DEPENDENCIES)
  set_property(TARGET obs-dpdfnet APPEND PROPERTY INSTALL_RPATH "$ORIGIN")
elseif(APPLE AND DPDFNET_INSTALL_RUNTIME_DEPENDENCIES)
  set_property(TARGET obs-dpdfnet APPEND PROPERTY INSTALL_RPATH
    "@loader_path/../Frameworks")
endif()

install(TARGETS obs-dpdfnet
  RUNTIME DESTINATION "${DPDFNET_PLUGIN_DESTINATION}"
  LIBRARY DESTINATION "${DPDFNET_PLUGIN_DESTINATION}"
)

if(APPLE)
  cmake_path(GET DPDFNET_PLUGIN_DESTINATION PARENT_PATH bundle_contents)
  configure_file(cmake/macos/Info.plist.in Info.plist @ONLY)
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/Info.plist"
    DESTINATION "${bundle_contents}"
  )
endif()

install(DIRECTORY data/
  DESTINATION "${DPDFNET_DATA_DESTINATION}"
)

install(DIRECTORY models/
  DESTINATION "${DPDFNET_DATA_DESTINATION}/models"
  FILES_MATCHING
    PATTERN "*.onnx"
    PATTERN "manifest.json"
)

install(FILES LICENSE THIRD_PARTY.md
  DESTINATION "${DPDFNET_DATA_DESTINATION}"
)

install(DIRECTORY LICENSES
  DESTINATION "${DPDFNET_DATA_DESTINATION}"
  PATTERN "GPL-3.0.txt" EXCLUDE
)
if(TARGET dpdfnet-ceva)
  install(FILES LICENSES/GPL-3.0.txt DESTINATION "${DPDFNET_DATA_DESTINATION}/LICENSES")
endif()

if(DPDFNET_INSTALL_RUNTIME_DEPENDENCIES)
  set(runtime_destination "${DPDFNET_PLUGIN_DESTINATION}")
  if(APPLE)
    # A bundle keeps its libraries in Contents/Frameworks.
    set(runtime_destination "${bundle_contents}/Frameworks")
  endif()
  if(NOT IS_ABSOLUTE "${runtime_destination}")
    set(runtime_destination "\${CMAKE_INSTALL_PREFIX}/${runtime_destination}")
  endif()
  foreach(runtime_dependency IN LISTS DPDFNET_PLUGIN_RUNTIME_DEPENDENCIES)
    install(CODE "file(INSTALL \"${runtime_dependency}\"
      DESTINATION \"${runtime_destination}\" FOLLOW_SYMLINK_CHAIN)")
  endforeach()
  # ONNX Runtime's license and third-party notices travel with its library.
  if(ONNXRUNTIME_LICENSE_FILE AND ONNXRUNTIME_NOTICES_FILE)
    install(FILES "${ONNXRUNTIME_LICENSE_FILE}"
      DESTINATION "${DPDFNET_DATA_DESTINATION}"
      RENAME ONNXRuntime-LICENSE.txt
    )
    install(FILES "${ONNXRUNTIME_NOTICES_FILE}"
      DESTINATION "${DPDFNET_DATA_DESTINATION}"
    )
  else()
    message(WARNING "ONNX Runtime's LICENSE and ThirdPartyNotices.txt were "
      "not found under ONNXRUNTIME_ROOT, so the install ships its library "
      "without them. Add them before distributing the install.")
  endif()
endif()

if(APPLE)
  # The linker signs the binary alone, and a bundle whose signature does not
  # cover its resources fails verification. Sign the installed bundle as a
  # whole, ad hoc.
  find_program(DPDFNET_CODESIGN codesign REQUIRED)
  set(binary_dir "${DPDFNET_PLUGIN_DESTINATION}")
  if(NOT IS_ABSOLUTE "${binary_dir}")
    set(binary_dir "\${CMAKE_INSTALL_PREFIX}/${binary_dir}")
  endif()
  cmake_path(GET binary_dir PARENT_PATH installed_contents)
  cmake_path(GET installed_contents PARENT_PATH bundle)
  # dsymutil reads the build binary. Remove its debug map from the installed
  # Release copy before signing, leaving local symbols available to crash reports.
  install(CODE "if(CMAKE_INSTALL_CONFIG_NAME STREQUAL \"Release\")
    execute_process(COMMAND \"${CMAKE_STRIP}\" -S
      \"\$ENV{DESTDIR}${binary_dir}/$<TARGET_FILE_NAME:obs-dpdfnet>\" COMMAND_ERROR_IS_FATAL ANY)
  endif()
  execute_process(
    COMMAND \"${DPDFNET_CODESIGN}\" --force --sign - \"\$ENV{DESTDIR}${bundle}\"
    COMMAND_ERROR_IS_FATAL ANY)")
endif()
