function(run_bminor expected_exit)
    execute_process(
        COMMAND "${BMINOR}" ${ARGN}
        RESULT_VARIABLE status
        OUTPUT_VARIABLE output
        ERROR_VARIABLE errors)
    if(NOT "${status}" STREQUAL "${expected_exit}")
        message(FATAL_ERROR "bminor ${ARGN} exited with ${status}: ${errors}\n${output}")
    endif()
    set(output "${output}" PARENT_SCOPE)
    set(errors "${errors}" PARENT_SCOPE)
endfunction()

function(expect_equal actual expected)
    if(NOT "${actual}" STREQUAL "${expected}")
        message(FATAL_ERROR "Expected '${expected}', got '${actual}'")
    endif()
endfunction()

set(incomplete "${TEST_DIR}/incomplete source.bminor")
file(WRITE "${incomplete}" [=[target: function integer ( count: integer, flag: boolean );
countGlobal: integer = 2;
caller: function integer () = {
    boolFirst: boolean = true;
    countLocal: auto = 1;
    target(boolFirst, );
    return countGlobal;
}
]=])

run_bminor(0 complete --line 6 --column 12 "${incomplete}")
string(JSON first GET "${output}" 0 name)
string(JSON type GET "${output}" 0 type)
expect_equal("${first}" countLocal)
expect_equal("${type}" integer)
expect_equal("${errors}" "")

run_bminor(0 hover --line 7 --column 15 "${incomplete}")
string(JSON name GET "${output}" name)
string(JSON kind GET "${output}" kind)
string(JSON line GET "${output}" declaration line)
string(JSON file GET "${output}" declaration file)
expect_equal("${name}" countGlobal)
expect_equal("${kind}" variable)
expect_equal("${line}" 2)
expect_equal("${file}" "${incomplete}")

set(hover_result "${TEST_DIR}/function hover.json")
run_bminor(0 hover --line 1 --column 4 -o "${hover_result}" "${incomplete}")
expect_equal("${output}" "")
file(READ "${hover_result}" function_hover)
string(JSON parameter GET "${function_hover}" signature parameterTypes 1)
expect_equal("${parameter}" boolean)

run_bminor(0 hover --line 4 --column 1 "${incomplete}")
string(JSON kind TYPE "${output}")
expect_equal("${kind}" NULL)

run_bminor(2 complete --line 99 --column 1 "${incomplete}")
expect_equal("${output}" "")
if(NOT errors MATCHES "cursor position")
    message(FATAL_ERROR "Missing invalid cursor message: ${errors}")
endif()

run_bminor(2 hover --line 1 --column 1 "${TEST_DIR}")
if(NOT errors MATCHES "cannot read")
    message(FATAL_ERROR "Missing read failure message: ${errors}")
endif()

if(EXISTS "/dev/full")
    run_bminor(2 complete --line 6 --column 12 -o /dev/full "${incomplete}")
    if(NOT errors MATCHES "cannot write")
        message(FATAL_ERROR "Missing write failure message: ${errors}")
    endif()
endif()

set(invalid "${TEST_DIR}/invalid source.bminor")
file(WRITE "${invalid}" [=[wrong: integer = "bad";
broken: boolean = ;
@
later: function integer () = { return true; }
]=])
run_bminor(1 check --json "${invalid}")
expect_equal("${errors}" "")
string(JSON count LENGTH "${output}")
set(error_lines)
math(EXPR last "${count} - 1")
foreach(index RANGE "${last}")
    string(JSON severity GET "${output}" "${index}" severity)
    if(severity STREQUAL "error")
        string(JSON line GET "${output}" "${index}" line)
        string(JSON column GET "${output}" "${index}" column)
        string(JSON length GET "${output}" "${index}" length)
        string(JSON file GET "${output}" "${index}" file)
        expect_equal("${file}" "${invalid}")
        if(column LESS 1 OR length LESS 1)
            message(FATAL_ERROR "Invalid diagnostic location: ${output}")
        endif()
        list(APPEND error_lines "${line}")
    endif()
endforeach()
expect_equal("${error_lines}" "1;2;3;4")

file(REMOVE "${incomplete}" "${hover_result}" "${invalid}")
