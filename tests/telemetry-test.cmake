# SPDX-License-Identifier: GPL-2.0-or-later
#
# Runs the installed-module test twice, each time with an empty home directory
# and no network, and checks where ONNX Runtime's telemetry leaves its device
# ID and event database. With ORT_DISABLE_TELEMETRY unset the plugin turns
# telemetry off, so nothing may appear. Set to 0 by the user, the runtime keeps
# it on and the files must appear, which shows the first run looked in the
# right place.
#
#   cmake -DMODULE_TEST=<dpdfnet-module-test> -DMODULE=<installed plugin>
#         -DDATA=<installed data directory> -DWORK_DIR=<scratch directory>
#         -P telemetry-test.cmake

foreach(variable MODULE_TEST MODULE DATA WORK_DIR)
  if(NOT DEFINED ${variable})
    message(FATAL_ERROR "${variable} is not set")
  endif()
endforeach()

# Cut off from the network, so the run with telemetry on sends nothing.
if(APPLE)
  set(offline sandbox-exec -p "(version 1)(allow default)(deny network*)")
else()
  set(offline unshare --map-root-user --net)
  execute_process(COMMAND ${offline} true RESULT_VARIABLE result
                  OUTPUT_QUIET ERROR_QUIET)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR
      "The telemetry test needs unprivileged user namespaces (unshare -rn) "
      "to run without network access.")
  endif()
endif()

function(run_module_test home telemetry_setting)
  file(REMOVE_RECURSE "${home}")
  file(MAKE_DIRECTORY "${home}")
  if(telemetry_setting STREQUAL "")
    set(setting --unset=ORT_DISABLE_TELEMETRY)
  else()
    set(setting ORT_DISABLE_TELEMETRY=${telemetry_setting})
  endif()
  # ONNX Runtime also keeps telemetry off on CI systems it recognizes, which
  # would make both runs pass for the wrong reason.
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env --unset=XDG_CACHE_HOME HOME=${home}
            --unset=CI --unset=GITHUB_ACTIONS --unset=JENKINS_URL
            --unset=TF_BUILD --unset=TRAVIS
            ${setting} ${offline} "${MODULE_TEST}" "${MODULE}" "${DATA}"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "The module test failed:\n${output}")
  endif()
endfunction()

function(find_telemetry_files home out)
  file(GLOB_RECURSE paths LIST_DIRECTORIES true "${home}/*")
  list(FILTER paths INCLUDE REGEX "/\\.onnxruntime$")
  set(${out} "${paths}" PARENT_SCOPE)
endfunction()

set(home "${WORK_DIR}/telemetry-off")
run_module_test("${home}" "")
find_telemetry_files("${home}" found)
if(found)
  message(FATAL_ERROR "ONNX Runtime wrote telemetry files: ${found}")
endif()

set(home "${WORK_DIR}/telemetry-on")
run_module_test("${home}" 0)
find_telemetry_files("${home}" found)
if(NOT found)
  message(FATAL_ERROR
    "With ORT_DISABLE_TELEMETRY=0, ONNX Runtime wrote no telemetry files under "
    "${home}, so this test can no longer tell whether telemetry is off.")
endif()

file(REMOVE_RECURSE "${WORK_DIR}")
message(STATUS "ONNX Runtime telemetry is off unless the user turns it on")
