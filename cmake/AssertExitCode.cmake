# Runs Leapaper's helper entry points and asserts an exact exit code.
#
# The previous WILL_FAIL tests only inverted the exit status, so a crash (0xC0000005), a missing
# delay-loaded DLL (0xC0000135) or a hang counted as "passed". Comparing against the documented
# code keeps the regression check meaningful.
#
# Usage:
#   cmake -DEXE=<path to Leapaper.exe> -DEXPECT_RC=<code> [-DARG1=.. -DARG2=.. ...]
#         -P AssertExitCode.cmake

if(NOT DEFINED EXE)
    message(FATAL_ERROR "AssertExitCode.cmake: EXE is required")
endif()
if(NOT DEFINED EXPECT_RC)
    message(FATAL_ERROR "AssertExitCode.cmake: EXPECT_RC is required")
endif()

set(_args)
foreach(_i RANGE 1 8)
    if(DEFINED ARG${_i})
        list(APPEND _args "${ARG${_i}}")
    endif()
endforeach()

execute_process(
    COMMAND "${EXE}" ${_args}
    RESULT_VARIABLE _rc
    TIMEOUT 15
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err
)

string(STRIP "${_out}" _out)
string(STRIP "${_err}" _err)

# RESULT_VARIABLE is a string such as "Subprocess aborted" when the child crashed or timed out,
# so the comparison stays textual on purpose.
if(NOT "${_rc}" STREQUAL "${EXPECT_RC}")
    message(FATAL_ERROR
        "Helper entry point returned '${_rc}', expected '${EXPECT_RC}'.\n"
        "  args  : ${_args}\n"
        "  stdout: ${_out}\n"
        "  stderr: ${_err}")
endif()
