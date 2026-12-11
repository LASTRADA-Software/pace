# SPDX-License-Identifier: Apache-2.0
#
# `state-file-literals` must be SEEN to refuse a literal joined onto the state directory, seen to
# stay QUIET over a healthy tree, and seen to refuse every way of not being able to conclude (#1822).
#
# Each case stages a synthetic tree -- a writer joining a `StateFileName` onto the state directory,
# a unit test planting an entry by literal -- applies ONE change, and requires one verdict and the
# phrase that says which verdict fired. The accepting cases are what make the refusing ones
# evidence: a check that refused every tree would pass every refusal here.
#
#   clean, cleanGit                    a healthy tree, by directory walk and by a real git index
#   callLiteral, parameterLiteral,     a literal joined onto `NodeStateDirectory(cfg)`, onto a
#   memberLiteral, violationGit        `stateDirectory` parameter, onto a `_stateDirectory` member,
#                                      and under git
#   behindBrackets, bracketsAlone      a violation below lines holding `[`, `]`, `;` and `\` --
#                                      refused at its EXACT line -- and those lines alone: quiet
#   commentedOut, unitTest             a literal join in a comment, and in a `*_test.cpp`: quiet
#   noJoin                             no join onto the state directory at all: the positive control
#   empty                              no first-party C++ at all
#
# Usage:
#   cmake -DPACE_SOURCE_DIR=<dir> -DPACE_SCRATCH_DIR=<dir> [-DGIT_EXECUTABLE=<git>] \
#         -P scripts/check-state-file-literals-selftest.cmake
#
# The verdict is `CMake Error` in the output, never the exit code.

cmake_minimum_required(VERSION 3.28)

# `pace_scratch_git`: the fixture's own git runs with the inherited `GIT_DIR` and its
# kin removed, or under an exported `GIT_DIR` its `git init` writes THAT repository.
include("${CMAKE_CURRENT_LIST_DIR}/lib/CheckCommon.cmake")

foreach(required IN ITEMS PACE_SOURCE_DIR PACE_SCRATCH_DIR)
    if(NOT DEFINED ${required})
        message(FATAL_ERROR "${required} must be set")
    endif()
endforeach()

set(check "${PACE_SOURCE_DIR}/scripts/check-state-file-literals.cmake")
if(NOT EXISTS "${check}")
    message(FATAL_ERROR "the check under test is missing: ${check}")
endif()
if(NOT GIT_EXECUTABLE)
    find_program(GIT_EXECUTABLE NAMES git)
endif()

set(ran 0)
set(failures "")

# A healthy tree: a writer joining its row's name onto the state directory, and a unit test
# planting an entry no row names by literal.
#
# @param name The case name and directory.
# @param outVar Set to the tree's path.
function(pace_literals_tree name outVar)
    set(tree "${PACE_SCRATCH_DIR}/${name}")
    file(REMOVE_RECURSE "${tree}")
    file(WRITE "${tree}/scripts/lib/third-party-roots.txt" "vendor/elsewhere\n")
    file(MAKE_DIRECTORY "${tree}/vendor/elsewhere")
    file(WRITE "${tree}/src/apps/node/Writer.cpp"
        "#include <Pace/Core/StateFiles.hpp>\n"
        "auto Path(Config const& cfg) { return NodeStateDirectory(cfg) / StateFileName(StateFile::Archive); }\n"
        "auto Key(Path const& stateDirectory) { return stateDirectory / NodeKeyFileName; }\n")
    file(WRITE "${tree}/src/apps/node/Writer_test.cpp"
        "void Plant(Path const& stateDirectory) { Write(stateDirectory / \"planted\"); }\n")
    set(${outVar} "${tree}" PARENT_SCOPE)
endfunction()

# Stages @p tree as a real git repository, so the enumeration CI uses is exercised rather than
# assumed. A synthetic tree is otherwise a directory walk in every case.
#
# @param tree The tree.
function(pace_stage_git tree)
    if(NOT GIT_EXECUTABLE)
        message(FATAL_ERROR "state-file-literals-selftest: INCONCLUSIVE -- no git to stage ${tree} with")
    endif()
    pace_scratch_git("${GIT_EXECUTABLE}" scratchGit)
    foreach(step IN ITEMS "init;-q" "add;-A")
        execute_process(COMMAND ${scratchGit} -C "${tree}" ${step} RESULT_VARIABLE status
                        OUTPUT_QUIET ERROR_VARIABLE errors)
        if(NOT status EQUAL 0)
            message(FATAL_ERROR "state-file-literals-selftest: INCONCLUSIVE -- `git ${step}` in ${tree} failed: ${errors}")
        endif()
    endforeach()
endfunction()

# Runs the check over @p tree and judges it.
#
# @param name Case name.
# @param tree The tree.
# @param expect `accept` or `refuse`.
# @param mustSay A phrase the flattened output must contain: what says WHICH verdict fired.
function(pace_literals_judge name tree expect mustSay)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" "-DPACE_SOURCE_DIR=${tree}" "-DGIT_EXECUTABLE=${GIT_EXECUTABLE}" -P "${check}"
        OUTPUT_VARIABLE output ERROR_VARIABLE errors RESULT_VARIABLE result)
    if(NOT result MATCHES "^[0-9]+$")
        message(FATAL_ERROR "state-file-literals-selftest: INCONCLUSIVE -- the check could not be RUN (${result})")
    endif()
    string(REGEX REPLACE "[ \t\r\n]+" " " flat "${output}${errors}")
    string(REPLACE ";" "," flat "${flat}")
    set(objected FALSE)
    if(flat MATCHES "CMake Error|CMake Warning")
        set(objected TRUE)
    endif()
    string(FIND "${flat}" "${mustSay}" said)
    if(expect STREQUAL "refuse" AND NOT objected)
        list(APPEND failures "${name}: accepted, and must refuse. Output: ${flat}")
    elseif(expect STREQUAL "accept" AND objected)
        list(APPEND failures "${name}: refused, and must accept. Output: ${flat}")
    elseif(said EQUAL -1)
        list(APPEND failures "${name}: ${expect}ed without saying `${mustSay}`. Output: ${flat}")
    endif()
    math(EXPR count "${ran} + 1")
    set(ran ${count} PARENT_SCOPE)
    set(failures "${failures}" PARENT_SCOPE)
endfunction()

set(accepted "2 join(s) onto the state directory, none with a literal")
set(refusedAtLine4 "src/apps/node/Writer.cpp:4: joins a string literal onto the node's state directory")

pace_literals_tree(clean tree)
pace_literals_judge(clean "${tree}" accept "${accepted}")

pace_literals_tree(cleanGit tree)
pace_stage_git("${tree}")
pace_literals_judge(cleanGit "${tree}" accept "via git ls-files")

# Each receiver the state directory is joined under, with a literal on the right.
foreach(spelling IN ITEMS
        "callLiteral|auto Shared(Config const& cfg) { return NodeStateDirectory(cfg) / \"shared-cache\"; }"
        "parameterLiteral|auto Other(Path const& stateDirectory) { return stateDirectory/\"other\"; }"
        "memberLiteral|auto Member() const { return _stateDirectory /  \"member\"; }")
    string(FIND "${spelling}" "|" bar)
    string(SUBSTRING "${spelling}" 0 ${bar} caseName)
    math(EXPR afterBar "${bar} + 1")
    string(SUBSTRING "${spelling}" ${afterBar} -1 line)
    pace_literals_tree(${caseName} tree)
    file(APPEND "${tree}/src/apps/node/Writer.cpp" "${line}\n")
    pace_literals_judge(${caseName} "${tree}" refuse "${refusedAtLine4}")
endforeach()

pace_literals_tree(violationGit tree)
file(APPEND "${tree}/src/apps/node/Writer.cpp" "auto Shared(Config const& cfg) { return NodeStateDirectory(cfg) / \"x\"; }\n")
pace_stage_git("${tree}")
pace_literals_judge(violationGit "${tree}" refuse "via git ls-files")

# List structure ABOVE a violation: a line number that drifted, or a line merged into its
# neighbour, would name the wrong line or none.
set(brackets "auto table = std::array { Row { [] { return \"a;b\\\\c\"; } } }; // [x]\n")
pace_literals_tree(behindBrackets tree)
file(WRITE "${tree}/src/apps/node/Writer.cpp"
    "${brackets}${brackets}${brackets}"
    "auto Shared(Config const& cfg) { return NodeStateDirectory(cfg) / \"x\"; }\n"
    "auto Key(Path const& stateDirectory) { return stateDirectory / NodeKeyFileName; }\n")
pace_literals_judge(behindBrackets "${tree}" refuse "${refusedAtLine4}")

pace_literals_tree(bracketsAlone tree)
file(APPEND "${tree}/src/apps/node/Writer.cpp" "${brackets}${brackets}")
pace_literals_judge(bracketsAlone "${tree}" accept "${accepted}")

pace_literals_tree(commentedOut tree)
file(APPEND "${tree}/src/apps/node/Writer.cpp" "// never NodeStateDirectory(cfg) / \"shared-cache\", which #1822 was\n")
pace_literals_judge(commentedOut "${tree}" accept "${accepted}")

pace_literals_tree(unitTest tree)
file(APPEND "${tree}/src/apps/node/Writer_test.cpp" "auto x = NodeStateDirectory(cfg) / \"planted\";\n")
pace_literals_judge(unitTest "${tree}" accept "${accepted}")

pace_literals_tree(noJoin tree)
file(WRITE "${tree}/src/apps/node/Writer.cpp" "auto Path(Path const& dir) { return dir / \"anything\"; }\n")
pace_literals_judge(noJoin "${tree}" refuse "NO JOIN onto the state directory was seen")

set(tree "${PACE_SCRATCH_DIR}/empty")
file(REMOVE_RECURSE "${tree}")
file(WRITE "${tree}/scripts/lib/third-party-roots.txt" "vendor/elsewhere\n")
file(WRITE "${tree}/vendor/elsewhere/Planted.cpp" "auto x = stateDirectory / \"planted\";\n")
pace_literals_judge(empty "${tree}" refuse "matched no first-party C++ source")

list(LENGTH failures failureCount)
if(failureCount GREATER 0)
    string(REPLACE ";" "\n  " printable "${failures}")
    message(FATAL_ERROR
        "state-file-literals-selftest: ${failureCount} of ${ran} case(s) did not judge as they must:\n  ${printable}\n")
endif()
message(STATUS "state-file-literals-selftest: ${ran} case(s) ran, every verdict as it must be")
