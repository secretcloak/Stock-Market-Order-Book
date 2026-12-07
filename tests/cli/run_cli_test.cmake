# run_cli_test.cmake -- one golden-transcript test case for orderbook_cli (CTest).
#
#   cmake -DEXE=<path to orderbook_cli> -DCASE=<dir>/<case-name> [-DOUT_DIR=<dir>]
#         -P run_cli_test.cmake
#
# Feeds <case>.in to the CLI on stdin with NO_COLOR=1 and checks the exit
# code, stderr and stdout (CRs removed, the two engine-naming banner lines
# dropped) against the case's expected files. The case format is described
# in tests/cli/README.md; tests/cli/run_cli_tests.sh does the same checks for
# 'make check-cli'. The actual output of each run is written to
# OUT_DIR/<case>.<run>.actual for inspection.
cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED EXE OR NOT DEFINED CASE)
    message(FATAL_ERROR "usage: cmake -DEXE=<orderbook_cli> -DCASE=<tests/cli/name> [-DOUT_DIR=<dir>] -P run_cli_test.cmake")
endif()
if(NOT EXISTS "${CASE}.in")
    message(FATAL_ERROR "no input file ${CASE}.in")
endif()
get_filename_component(case_name "${CASE}" NAME)
if(NOT DEFINED OUT_DIR)
    set(OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}")
endif()
file(MAKE_DIRECTORY "${OUT_DIR}")
set(ENV{NO_COLOR} 1)

function(read_without_cr file out_var)
    file(READ "${file}" text)
    string(REPLACE "\r" "" text "${text}")
    set(${out_var} "${text}" PARENT_SCOPE)
endfunction()

# <case>.args: one command-line argument per line.
set(case_args "")
if(EXISTS "${CASE}.args")
    read_without_cr("${CASE}.args" raw_args)
    string(REPLACE "\n" ";" raw_args "${raw_args}")
    foreach(arg IN LISTS raw_args)
        if(NOT arg STREQUAL "")
            list(APPEND case_args "${arg}")
        endif()
    endforeach()
endif()

set(want_rc 0)
if(EXISTS "${CASE}.exit")
    read_without_cr("${CASE}.exit" want_rc)
    string(STRIP "${want_rc}" want_rc)
endif()
set(want_err "")
if(EXISTS "${CASE}.stderr")
    read_without_cr("${CASE}.stderr" want_err)
endif()

set(failures "")

# Runs the CLI with the given leading arguments (the engine flag, if any)
# followed by the case's arguments; sets <label>_out, <label>_err, <label>_rc.
function(run_cli label)
    execute_process(
        COMMAND "${EXE}" ${ARGN} ${case_args}
        INPUT_FILE "${CASE}.in"
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err
        RESULT_VARIABLE rc)
    string(REPLACE "\r" "" out "${out}")
    string(REPLACE "\r" "" err "${err}")
    string(REGEX REPLACE "^Interactive Order Book -- [^\n]*\n\\(run with [^\n]*\n" "" out "${out}")
    file(WRITE "${OUT_DIR}/${case_name}.${label}.actual" "${out}")
    set(${label}_out "${out}" PARENT_SCOPE)
    set(${label}_err "${err}" PARENT_SCOPE)
    set(${label}_rc "${rc}" PARENT_SCOPE)
endfunction()

# Appends to `failures` where the texts in the variables named by
# actual_var and expected_var first differ (common prefix found by bisection,
# so it stays fast on large transcripts).
function(describe_difference what actual_var expected_var)
    set(a "${${actual_var}}")
    set(e "${${expected_var}}")
    string(LENGTH "${a}" len_a)
    string(LENGTH "${e}" len_e)
    set(lo 0)
    if(len_a LESS len_e)
        set(hi ${len_a})
    else()
        set(hi ${len_e})
    endif()
    while(lo LESS hi)
        math(EXPR mid "(${lo} + ${hi} + 1) / 2")
        string(SUBSTRING "${a}" 0 ${mid} prefix_a)
        string(SUBSTRING "${e}" 0 ${mid} prefix_e)
        if(prefix_a STREQUAL prefix_e)
            set(lo ${mid})
        else()
            math(EXPR hi "${mid} - 1")
        endif()
    endwhile()
    string(SUBSTRING "${a}" 0 ${lo} common)
    string(REGEX MATCHALL "\n" newlines "${common}")
    list(LENGTH newlines line)
    math(EXPR line "${line} + 1")
    string(FIND "${common}" "\n" last_newline REVERSE)
    math(EXPR line_start "${last_newline} + 1")
    string(SUBSTRING "${e}" ${line_start} 300 context_e)
    string(SUBSTRING "${a}" ${line_start} 300 context_a)
    set(failures "${failures}  ${what}: first difference at line ${line} (lengths: expected ${len_e}, actual ${len_a})\n    expected: ${context_e}\n    actual:   ${context_a}\n" PARENT_SCOPE)
endfunction()

# Checks one run's exit code and stderr, and its stdout against
# expected_file unless that is empty.
function(check_run label expected_file)
    if(NOT "${${label}_rc}" STREQUAL "${want_rc}")
        set(failures "${failures}  ${label}: exit code ${${label}_rc}, expected ${want_rc}\n")
    endif()
    if(NOT "${${label}_err}" STREQUAL "${want_err}")
        describe_difference("${label} stderr" ${label}_err want_err)
    endif()
    if(NOT expected_file STREQUAL "")
        read_without_cr("${expected_file}" want_out)
        if(NOT "${${label}_out}" STREQUAL "${want_out}")
            get_filename_component(expected_name "${expected_file}" NAME)
            describe_difference("${label} stdout vs ${expected_name}" ${label}_out want_out)
        endif()
    endif()
    set(failures "${failures}" PARENT_SCOPE)
endfunction()

set(ran FALSE)
foreach(engine fast classic)
    set(expected_file "")
    if(EXISTS "${CASE}.${engine}.expected")
        set(expected_file "${CASE}.${engine}.expected")
    elseif(EXISTS "${CASE}.expected")
        set(expected_file "${CASE}.expected")
    endif()
    if(NOT expected_file STREQUAL "" OR EXISTS "${CASE}.cross")
        run_cli(${engine} --${engine})
        check_run(${engine} "${expected_file}")
        set(ran TRUE)
    endif()
endforeach()

if(EXISTS "${CASE}.raw.expected")
    run_cli(raw)
    check_run(raw "${CASE}.raw.expected")
    set(ran TRUE)
endif()

if(EXISTS "${CASE}.cross")
    if(NOT "${fast_rc}" STREQUAL "${classic_rc}")
        set(failures "${failures}  --fast exit code ${fast_rc}, --classic ${classic_rc}\n")
    endif()
    if(NOT "${fast_out}" STREQUAL "${classic_out}")
        describe_difference("--classic stdout vs --fast stdout" classic_out fast_out)
    endif()
endif()

if(NOT ran)
    message(FATAL_ERROR "${case_name}: no expected output (.expected, .fast.expected, .classic.expected, .raw.expected or .cross)")
endif()
if(NOT failures STREQUAL "")
    message(FATAL_ERROR "${case_name} FAILED (actual output in ${OUT_DIR}):\n${failures}")
endif()
message(STATUS "${case_name}: ok")
