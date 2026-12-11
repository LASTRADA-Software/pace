# SPDX-License-Identifier: Apache-2.0
#
# No first-party C++ joins a string LITERAL onto the node's state directory: every name in it is a
# `StateFile` row of `src/Pace/Core/StateFiles.hpp`, spelled through `StateFileName` or a writer's
# constant derived from it (#1822).
#
# ## Why a scan, when both tables are asserted complete
#
# `StateFileNames` and `Node::NodeStateFiles()` are `static_assert`ed to hold one row per
# `StateFile`, and the start's walk (`RefuseForeignStateFiles`) refuses whatever no row names. But
# both tables are complete only over the ENUMERATORS: a path joined onto the state directory
# around the enum is invisible to each of them, builds, and passes every test that does not run
# that writer before the walk. `SharedCacheStorePath` was exactly that --
# `NodeStateDirectory(cfg) / "shared-cache"` -- and every node that had served the shared tier
# refused its next start (#1822). The behavioural guard is the writers case in
# `NodeStateFiles_test.cpp`, which runs every writer into one directory; it catches a writer it
# RUNS, and this catches the spelling of one nobody added there.
#
# ## What is scanned, and what counts as a join
#
# First-party C++, DERIVED rather than listed (`pace_first_party_cxx`), minus the unit tests
# (`*_test.cpp`, `src/tests/`): planting an entry no row names is what a test of the walk does.
#
# A join is the state directory as the left operand of `/`, in code with comments stripped
# (`pace_scan_code_lines`): `NodeStateDirectory(...)`, or an identifier ending in
# `stateDirectory` / `StateDirectory` -- the names every writer here takes it under. A LITERAL join
# is one whose right operand opens with `"`.
#
# ## The positive control
#
# Every join is counted, literal or not, and a tree with NONE is refused: the writers join their
# names onto `stateDirectory` today, so zero joins means the pattern has stopped matching the
# spelling it exists to find, never a clean tree.
#
# ## Blind spots, stated -- each fails toward ACCEPTING
#
# - A join split across lines (`stateDirectory /` then the literal on the next line) is not seen.
# - The state directory under any other name (`dir`, `_directory`, `root`) is not seen: a writer
#   handed the directory as a parameter names it as it likes. The writers case is the guard there.
# - A literal held in a variable first (`auto const name = "x"; stateDirectory / name`) is not seen.
#
# Runs as `cmake -P`. The verdict is `CMake Error` in the output, never the exit code.
#
# Usage:
#   cmake -DPACE_SOURCE_DIR=<dir> [-DGIT_EXECUTABLE=<git>] -P scripts/check-state-file-literals.cmake

cmake_minimum_required(VERSION 3.28)

include("${CMAKE_CURRENT_LIST_DIR}/lib/CheckCommon.cmake")

if(NOT DEFINED PACE_SOURCE_DIR)
    message(FATAL_ERROR "PACE_SOURCE_DIR must be set")
endif()

# The state directory as the left operand of `/`; and the same, followed by a string literal.
set(receiver "(NodeStateDirectory[ \t]*\\([^)]*\\)|[A-Za-z0-9_]*[sS]tateDirectory)[ \t]*/")
set(joinPattern "${receiver}")
set(literalPattern "${receiver}[ \t]*\"")

# ---------------------------------------------------------------------------
pace_first_party_cxx("${PACE_SOURCE_DIR}" sourceFiles declinedFiles scanSource)
list(LENGTH declinedFiles declinedCount)
if(NOT sourceFiles)
    message(FATAL_ERROR
        "state-file-literals: the scan (${scanSource}) matched no first-party C++ source at all. That is "
        "not a clean tree but a scan that stopped working -- a moved source root, a PACE_SOURCE_DIR "
        "pointing elsewhere, or a third-party root that swallowed the tree.")
endif()

set(scanned 0)
set(joins 0)
set(violations "")
foreach(relative IN LISTS sourceFiles)
    if(relative MATCHES "_test\\.cpp$" OR relative MATCHES "^src/tests/")
        continue()
    endif()
    # The index can name a file deleted from the work tree and not yet staged.
    if(NOT EXISTS "${PACE_SOURCE_DIR}/${relative}")
        continue()
    endif()
    math(EXPR scanned "${scanned} + 1")
    file(READ "${PACE_SOURCE_DIR}/${relative}" wholeFile)
    # A whole-file test first; the line walk is the costly part and almost no file needs it.
    if(NOT wholeFile MATCHES "${joinPattern}")
        continue()
    endif()
    pace_scan_code_lines("${wholeFile}" "${joinPattern}" joinHits)
    foreach(hit IN LISTS joinHits)
        if(hit MATCHES "^use:")
            math(EXPR joins "${joins} + 1")
        endif()
    endforeach()
    if(NOT wholeFile MATCHES "${literalPattern}")
        continue()
    endif()
    pace_scan_code_lines("${wholeFile}" "${literalPattern}" literalHits)
    foreach(hit IN LISTS literalHits)
        if(hit MATCHES "^use:([0-9]+)$")
            list(APPEND violations "${relative}:${CMAKE_MATCH_1}")
        endif()
    endforeach()
endforeach()

if(violations OR joins EQUAL 0)
    message("")
    foreach(violation IN LISTS violations)
        message("  ${violation}: joins a string literal onto the node's state directory")
    endforeach()
    if(joins EQUAL 0)
        message("  NO JOIN onto the state directory was seen in ${scanned} file(s): the pattern has stopped")
        message("  matching the spelling it exists to find, so nothing says the tree is clean.")
    endif()
    message("")
    message("Every name in the state directory is a `StateFile` row (src/Pace/Core/StateFiles.hpp). For a")
    message("violation: add the enumerator and its name row there, its row in NodeStateFiles.cpp's table")
    message("(and, for a directory, its layout in `NestedLayouts`), and take the name from")
    message("`StateFileName`. A literal there is an entry the start's walk refuses at the node's NEXT start.")
    message("")
    message("NOT covered: a join split across lines, the directory under another name, a literal held in")
    message("a variable first. Unit tests (*_test.cpp, src/tests/) are not scanned: they plant such entries.")
    list(LENGTH violations violationCount)
    message(FATAL_ERROR
        "state-file-literals: ${violationCount} literal join(s), ${joins} join(s) seen in ${scanned} file(s) via ${scanSource}")
endif()

message(STATUS
    "state-file-literals: ${scanned} first-party C++ source(s) via ${scanSource}, ${declinedCount} declined under "
    "third-party roots; ${joins} join(s) onto the state directory, none with a literal")
