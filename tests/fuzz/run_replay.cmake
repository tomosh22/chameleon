# WP-71: runs one fuzz replay as a ctest and passes only when the target both exits with code 0 and prints its
# `WP71-EXPECT target=<TARGET> result=pass` line (fuzz_expect.h). PASS_REGULAR_EXPRESSION alone would ignore the exit code, and the
# target prints that line from a static destructor, before a sanitizer's exit handler can still fail the process (a
# ThreadSanitizer report exits 66, a LeakSanitizer one 23).
#
#   cmake -DEXE=<target> -DARGS=<a|b|...> -DTARGET=<name> -DEXPECT=<file> -P run_replay.cmake
#
# ARGS is separated by '|' (a ';' would split it in add_test). EXPECT becomes CML_FUZZ_EXPECT for the target. The output of the
# target is printed whatever the outcome.
if(NOT EXE OR NOT TARGET)
    message(FATAL_ERROR "run_replay.cmake: EXE and TARGET are required")
endif()
string(REPLACE "|" ";" _args "${ARGS}")
if(EXPECT)
    set(ENV{CML_FUZZ_EXPECT} "${EXPECT}")
endif()
execute_process(COMMAND "${EXE}" ${_args} RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
message("${_out}${_err}")
set(_pass_line "WP71-EXPECT target=${TARGET} result=pass")
string(FIND "${_out}${_err}" "${_pass_line}" _at)
if(NOT _rc STREQUAL "0")
    message(FATAL_ERROR "run_replay.cmake: ${EXE} exited with '${_rc}' (expected 0)")
endif()
if(_at EQUAL -1)
    message(FATAL_ERROR "run_replay.cmake: ${EXE} did not print '${_pass_line}'")
endif()
message("run_replay.cmake: ${TARGET}: exit code 0 and the pass line")
