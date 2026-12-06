# SPDX-License-Identifier: GPL-2.0-or-later

# Look for .git at the source root. An extracted archive can sit inside another checkout.
execute_process(COMMAND git -C "${SOURCE_DIR}" --git-dir=.git tag --points-at HEAD --list "v${VERSION}"
  OUTPUT_VARIABLE ref OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND git -C "${SOURCE_DIR}" --git-dir=.git status --porcelain --untracked-files=normal
  OUTPUT_VARIABLE changes COMMAND_ERROR_IS_FATAL ANY)
if(changes OR NOT ref)
  execute_process(COMMAND git -C "${SOURCE_DIR}" --git-dir=.git rev-parse HEAD
    OUTPUT_VARIABLE ref OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
  if(changes)
    string(APPEND ref " (built with uncommitted changes)")
  endif()
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -E echo "https://github.com/orienw/obs-dpdfnet/tree/${ref}")
