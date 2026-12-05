# SPDX-License-Identifier: GPL-2.0-or-later
#
# Checks that the manifest lists the bundled models, each one once, with the
# SHA-256 of its file.
#
#   cmake -DMODELS=<models directory> -P model-manifest-test.cmake

file(READ "${MODELS}/manifest.json" manifest)
string(JSON count LENGTH "${manifest}" models)
math(EXPR last "${count} - 1")
set(listed)
foreach(index RANGE ${last})
  string(JSON name GET "${manifest}" models ${index} name)
  string(JSON expected GET "${manifest}" models ${index} sha256)
  file(SHA256 "${MODELS}/${name}.onnx" actual)
  if(NOT actual STREQUAL expected)
    message(FATAL_ERROR "${name}.onnx is not the model manifest.json records.")
  endif()
  list(APPEND listed "${name}.onnx")
endforeach()

file(GLOB bundled RELATIVE "${MODELS}" "${MODELS}/*.onnx")
list(SORT listed)
list(SORT bundled)
if(NOT listed STREQUAL bundled)
  message(FATAL_ERROR
    "manifest.json lists ${listed}, and the bundled models are ${bundled}.")
endif()
