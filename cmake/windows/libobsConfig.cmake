# SPDX-License-Identifier: GPL-2.0-or-later

# OBS publishes no development files for Windows, and an installed OBS carries
# obs.dll without its headers or import library. This stands in for the libobs
# package: the headers come from an OBS source tree and the import library is
# made from an installed obs.dll.
#
#   -Dlibobs_DIR=<this directory>
#   -DOBS_SOURCE_DIR=<obs-studio source tree>
#   -DOBS_INSTALL_DIR=<OBS Studio installation>
#
# Take the source tree from the oldest OBS the build should load into: OBS
# refuses a plugin built against a newer version than itself. The installation
# may be that version or a later one.

set(OBS_SOURCE_DIR "" CACHE PATH "OBS Studio source tree with the libobs headers")
set(OBS_INSTALL_DIR "C:/Program Files/obs-studio" CACHE PATH
  "OBS Studio installation with bin/64bit/obs.dll")

set(_libobs_dll "${OBS_INSTALL_DIR}/bin/64bit/obs.dll")
if(NOT EXISTS "${OBS_SOURCE_DIR}/libobs/obs-module.h")
  message(FATAL_ERROR "OBS_SOURCE_DIR must point at an OBS Studio source "
    "tree, not '${OBS_SOURCE_DIR}'.")
endif()
if(NOT EXISTS "${_libobs_dll}")
  message(FATAL_ERROR "OBS_INSTALL_DIR must point at an OBS Studio "
    "installation, not '${OBS_INSTALL_DIR}'.")
endif()

set(_libobs_generated "${CMAKE_BINARY_DIR}/libobs-generated")
include("${CMAKE_CURRENT_LIST_DIR}/import-library.cmake")
dpdfnet_import_library("${_libobs_dll}" obs.dll "${_libobs_generated}/obs.lib")

# obs-config.h includes this header, which the OBS build generates.
file(CONFIGURE OUTPUT "${_libobs_generated}/obsconfig.h" CONTENT
"#pragma once
#define OBS_RELEASE_CANDIDATE 0
#define OBS_BETA 0
")

if(NOT TARGET OBS::libobs)
  add_library(OBS::libobs SHARED IMPORTED)
  set_target_properties(OBS::libobs PROPERTIES
    IMPORTED_LOCATION "${_libobs_dll}"
    IMPORTED_IMPLIB "${_libobs_generated}/obs.lib"
    INTERFACE_INCLUDE_DIRECTORIES
      "${OBS_SOURCE_DIR}/libobs;${_libobs_generated}"
  )
endif()
