# WP-71: a stand-in for a fuzz target that exits with code 0 without printing its pass line (a replay that ran but did not reach
# its expectations, or never got to report them). fuzz.replay.pass_line_check runs it through run_replay.cmake, which must report
# the missing line.
message("WP71-EXPECT target=check result=fail")
