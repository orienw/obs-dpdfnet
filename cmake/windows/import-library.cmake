# SPDX-License-Identifier: GPL-2.0-or-later

# Makes an MSVC import library that binds to <name> from the functions <dll>
# exports. Lets a target link to a DLL that ships without an import library,
# or that the plugin loads under another file name.
function(dpdfnet_import_library dll name import_library)
  execute_process(COMMAND "${CMAKE_LINKER}" /dump /exports "${dll}"
    OUTPUT_VARIABLE dump COMMAND_ERROR_IS_FATAL ANY)
  # Each export is a row of ordinal, hint, address, and name.
  string(REGEX MATCHALL
    "\n[ \t]+[0-9]+[ \t]+[0-9A-Fa-f]+[ \t]+[0-9A-Fa-f]+[ \t]+[A-Za-z_][A-Za-z0-9_]*"
    rows "${dump}")
  if(NOT rows)
    message(FATAL_ERROR "Found no exports in ${dll}.")
  endif()
  set(definitions "LIBRARY ${name}\nEXPORTS\n")
  foreach(row IN LISTS rows)
    string(REGEX MATCH "[A-Za-z_][A-Za-z0-9_]*$" export "${row}")
    string(APPEND definitions "${export}\n")
  endforeach()
  file(WRITE "${import_library}.def" "${definitions}")
  execute_process(COMMAND "${CMAKE_AR}" /nologo /machine:x64
    "/def:${import_library}.def" "/out:${import_library}"
    OUTPUT_QUIET COMMAND_ERROR_IS_FATAL ANY)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${dll}")
endfunction()
