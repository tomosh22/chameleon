# WP-71: a stand-in for a fuzz target that prints its pass line and then fails, as a target does when a sanitizer reports at
# exit (after the static destructor that prints the line). fuzz.replay.exit_code_check runs it through run_replay.cmake, which
# must report the exit code.
message("WP71-EXPECT target=check result=pass")
message(FATAL_ERROR "replay_exit_check.cmake: exiting with 1 after the pass line")
