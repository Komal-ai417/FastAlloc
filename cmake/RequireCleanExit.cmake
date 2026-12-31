# RequireCleanExit.cmake — strict CTest gate: exit code AND output marker.
#
# Usage (script test):
#   add_test(NAME <name>
#       COMMAND ${CMAKE_COMMAND}
#           -DTEST_COMMAND=<cmd>;<arg1>;<arg2>
#           -DMARKER=<regex>
#           -P <path>/RequireCleanExit.cmake)
#
# Why this exists: a CTest property of
#     PASS_REGULAR_EXPRESSION "FUZZ-CLEAN"
# alone makes the test pass whenever the OUTPUT matches, even when the child
# exits nonzero (verified empirically: a program that prints the marker and
# then exits 3 passes such a test). A clean marker plus a nonzero exit must
# not be able to pass the gate. This wrapper fails the test unless BOTH hold:
#   1. the child exits 0, and
#   2. the marker appears in the child's stdout or stderr.
# The child's combined output is re-printed so CTest logs keep the summary
# lines the marker gates.
#
# Expected-failure mode (optional): -DEXPECTED_EXIT=42 makes the wrapper
# require exactly that exit code instead of 0 (negative controls).

if(NOT DEFINED TEST_COMMAND)
    message(FATAL_ERROR "RequireCleanExit: -DTEST_COMMAND=<cmd;args> is required")
endif()
if(NOT DEFINED MARKER)
    message(FATAL_ERROR "RequireCleanExit: -DMARKER=<regex> is required")
endif()
if(NOT DEFINED EXPECTED_EXIT)
    set(EXPECTED_EXIT 0)
endif()

# TEST_COMMAND arrives as a semicolon-separated CMake list (the add_test()
# call passes it escaped: $<TARGET_FILE:tgt>\;arg1\;arg2). Expanding the
# variable directly gives one argument per element; do NOT funnel it through
# separate_arguments(), which would treat the whole value as a single
# command-line token and try to execute "path;arg1;arg2" as a file name.
execute_process(
    COMMAND ${TEST_COMMAND}
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_STRIP_TRAILING_WHITESPACE
)

# Re-print the child's output so the CTest log shows what was produced.
if(out)
    message(STATUS "${out}")
endif()
if(err)
    message(STATUS "${err}")
endif()

if(NOT rc EQUAL EXPECTED_EXIT)
    message(FATAL_ERROR
        "RequireCleanExit: child exited with ${rc}, expected ${EXPECTED_EXIT}")
endif()

if(NOT out MATCHES "${MARKER}" AND NOT err MATCHES "${MARKER}")
    message(FATAL_ERROR
        "RequireCleanExit: marker '${MARKER}' missing from child output")
endif()
