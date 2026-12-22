# Fixture `norecord_o2` (WP-69, R-80, ADR-0049): built with /O2 /Ob2 in every cell (as planner_pairing_o2) and, unlike every
# other fixture, linked with /OPT:REF (the broker warns, CML1602), the link that drops a fully inlined call operator.
#
#   norecord.cpp  two lambdas whose call operators only return their static's address (`static int count = 400000`,
#                 constant; `static int zcount`, zero), inlined into nr_step() / nr_zero_step(). With cl the old PDB records
#                 neither static anywhere (the probe of docs/wp/WP-69.md, WP-66's d6).
#   edits/        step_1 (nr_step() edited: c += 2; cl: refused, CML3207, until WP-69 a silent reset), step_back_2 (undoes
#                 it), mark_3 (nr_mark() only; cl: refused as well, the accepted over-refusal); scenario
#                 tests/harness/scenarios/norecord_o2.toml.
if(MSVC)
    # /O2 and /RTC1 cannot be combined (D8016), and the Debug configuration's /Od and /Ob0 must not win over /O2 /Ob2.
    foreach(_cml_flag /RTC1 /Od /Ob0 /JMC)
        string(REPLACE "${_cml_flag}" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    endforeach()
endif()
cml_add_fixture(norecord_o2 SOURCES main.cpp norecord.cpp)
if(MSVC)
    # clang-cl records -fno-inline whenever a /Ob0 is anywhere on the command line (docs/wp/WP-18.md), so it is removed.
    get_target_property(_cml_nr_flags fixture_norecord_o2_objs COMPILE_OPTIONS)
    list(FILTER _cml_nr_flags EXCLUDE REGEX "Ob0")
    set_target_properties(fixture_norecord_o2_objs PROPERTIES COMPILE_OPTIONS "${_cml_nr_flags}")
    target_compile_options(fixture_norecord_o2_objs PRIVATE /O2 /Ob2)
    # /OPT:REF instead of chameleon_enable's /OPT:NOREF (identical-code folding stays off).
    get_target_property(_cml_nr_link fixture_norecord_o2 LINK_OPTIONS)
    list(TRANSFORM _cml_nr_link REPLACE "^/OPT:NOREF$" "/OPT:REF")
    set_target_properties(fixture_norecord_o2 PROPERTIES LINK_OPTIONS "${_cml_nr_link}")
endif()

add_test(NAME fixture.norecord_o2.runs COMMAND fixture_norecord_o2 --ticks 3)
set_tests_properties(fixture.norecord_o2.runs PROPERTIES
    PASS_REGULAR_EXPRESSION "TICK n=2 mark=1 count=400003 zero=410003 ticks=3"
    TIMEOUT 30)
