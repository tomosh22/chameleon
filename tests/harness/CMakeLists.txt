# cmltest (WP-13): the scenario harness.
#
#   cmltest_core   portable pieces: TOML-subset reader, scenario model, regex engine, unified-diff
#                  applier, report/JUnit writer. Built and unit-tested on every host.
#   cmltest        Windows only: process supervision (job objects, minidumps), fixture builder (CMake
#                  with Ninja or Visual Studio generators), control-pipe client use, the runner.
#
# Unit tests (ctest names unit.harness and unit.control) live in tests/harness/tests; they are
# registered through cml_add_unit_test() from tests/unit/CMakeLists.txt, which is processed first.

# The unit-test helper takes the doctest main from this variable (set in tests/unit's own scope).
set(CML_UNIT_MAIN "${PROJECT_SOURCE_DIR}/tests/unit/doctest_main.cpp")

add_library(cmltest_core STATIC
    src/toml.cpp
    src/rx.cpp
    src/unified_diff.cpp
    src/scenario.cpp
    src/report.cpp
    src/run_dirs.cpp
    src/ticks.cpp
    src/restart_step.cpp  # WP-21
    src/fault_step.cpp    # WP-28
    src/perf_steps.cpp    # WP-27
    src/subscription.cpp)
target_include_directories(cmltest_core PUBLIC src)
target_link_libraries(cmltest_core PUBLIC cml_ipc cml_util)
cml_apply_warnings(cmltest_core)
cml_target_exceptions_allowed(cmltest_core)
set_target_properties(cmltest_core PROPERTIES FOLDER "tests/harness")

if(WIN32)
    add_executable(cmltest
        src/main.cpp
        src/supervisor.cpp
        src/fixture_builder.cpp
        src/revert_step.cpp
        src/exception_steps.cpp  # WP-20
        src/perf_runtime.cpp     # WP-27
        src/runner.cpp)
    target_link_libraries(cmltest PRIVATE cmltest_core cml_ipc cml_proc dbghelp psapi)
    cml_apply_warnings(cmltest)
    cml_target_exceptions_allowed(cmltest)
    set_target_properties(cmltest PROPERTIES FOLDER "tests/harness")
    # The harness starts these by path; they must be built before it runs. The fixture itself is
    # built by cmltest from a scratch copy, so no fixture target is needed here.
    add_dependencies(cmltest cml_broker cml_agent)

    # cmltest --help / bad usage: exit codes only (the real scenario run is the `cmltest` CI step).
    add_test(NAME harness.cmltest_help
        COMMAND ${CMAKE_COMMAND}
            "-DCML_EXE=$<TARGET_FILE:cmltest>"
            "-DCML_ARGS=--help"
            "-DCML_EXPECT_RC=0"
            -P "${PROJECT_SOURCE_DIR}/tests/cmake/run_and_check.cmake")
    add_test(NAME harness.cmltest_usage_error
        COMMAND ${CMAKE_COMMAND}
            "-DCML_EXE=$<TARGET_FILE:cmltest>"
            "-DCML_ARGS=--generator ninja"
            "-DCML_EXPECT_RC=2"
            -P "${PROJECT_SOURCE_DIR}/tests/cmake/run_and_check.cmake")
    add_test(NAME harness.cmltest_bad_scenario_fails
        COMMAND ${CMAKE_COMMAND}
            "-DCML_EXE=$<TARGET_FILE:cmltest>"
            "-DCML_ARGS=--scenario ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/invalid_scenario.toml"
            "-DCML_EXPECT_RC=1"
            -P "${PROJECT_SOURCE_DIR}/tests/cmake/run_and_check.cmake")
    set_tests_properties(harness.cmltest_help harness.cmltest_usage_error harness.cmltest_bad_scenario_fails PROPERTIES TIMEOUT 60)

    # WP-35: a compile error carries file, line and column on the `diag` event and in the reload answer. Builds fixture `basic` with this
    # build's compiler (cl or clang-cl), applies a syntax-error edit and prints `WP35-LOC file=... line=N col=N compiler=...`.
    # cmltest builds the fixture with Ninja and the broker recompiles it, which needs the compiler's environment (rc, INCLUDE, LIB) as the
    # Ninja matrix cells have it from the developer-environment step. A Visual Studio generator tree is configured without one, so the
    # test is registered for Ninja trees only (the same scenario also runs in the ci `cmltest scenarios` step of every matrix cell).
    if(NOT CMAKE_GENERATOR MATCHES "Visual Studio")
        add_test(NAME harness.wp35_diag_locations
            COMMAND cmltest
                --scenario "${CMAKE_CURRENT_SOURCE_DIR}/scenarios/diag_locations.toml"
                --repo-root "${PROJECT_SOURCE_DIR}"
                --build-dir "${CMAKE_BINARY_DIR}"
                --generator ninja
                --config $<CONFIG>
                --cxx "${CMAKE_CXX_COMPILER}"
                --require-all-capabilities
                --work-dir "${CMAKE_BINARY_DIR}/test_work/wp35_scratch"
                --artifacts "${CMAKE_BINARY_DIR}/test_work/wp35_artifacts")
        set_tests_properties(harness.wp35_diag_locations PROPERTIES TIMEOUT 600)
    endif()
endif()

cml_add_unit_test(harness
    SOURCES
        tests/test_toml_scenario.cpp
        tests/test_rx.cpp
        tests/test_unified_diff.cpp
        tests/test_report.cpp
        tests/test_run_dirs.cpp
        tests/test_ticks.cpp
        tests/test_wp12_scenarios.cpp
        tests/test_wp17_scenarios.cpp
        tests/test_wp14_scenarios.cpp
        tests/test_wp16_scenarios.cpp
        tests/test_wp21_scenarios.cpp
        tests/test_wp22_scenarios.cpp
        tests/test_wp28_scenarios.cpp
        tests/test_subscription.cpp
        tests/test_wp20_scenarios.cpp
        tests/test_wp23_scenarios.cpp
        tests/test_wp27_scenarios.cpp
        tests/test_wp39_scenarios.cpp
        tests/test_wp40_scenarios.cpp
        tests/test_wp43_scenarios.cpp
        tests/test_wp44_scenarios.cpp
        tests/test_wp45_scenarios.cpp
        tests/test_wp47_scenarios.cpp
        tests/test_wp48_scenarios.cpp
        tests/test_wp49_scenarios.cpp
        tests/test_wp54_scenarios.cpp
        tests/test_wp57_scenarios.cpp
        tests/test_wp60_scenarios.cpp
        tests/test_wp63_scenarios.cpp
        tests/test_wp64_scenarios.cpp
        tests/test_wp65_scenarios.cpp
        tests/test_wp68_scenarios.cpp
    LIBS cmltest_core)
target_compile_definitions(cml_test_harness PRIVATE
    "CML_HARNESS_SCENARIOS_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/scenarios\""
    "CML_FIXTURE_BASIC_EDIT=\"${PROJECT_SOURCE_DIR}/tests/fixtures/basic/edits/value_2.edit\""
    "CML_FIXTURE_BASIC_DIR=\"${PROJECT_SOURCE_DIR}/tests/fixtures/basic\""
    "CML_BENCH_SCENARIOS_DIR=\"${PROJECT_SOURCE_DIR}/tests/bench/scenarios\""
    "CML_FIXTURE_PERF_DIR=\"${PROJECT_SOURCE_DIR}/tests/fixtures/perf\"")

cml_add_unit_test(control
    SOURCES
        tests/test_json.cpp
        tests/test_control.cpp
    LIBS cml_core cml_ipc)
if(WIN32)
    target_sources(cml_test_control PRIVATE tests/test_control_pipe.cpp)
    set_tests_properties(unit.control PROPERTIES TIMEOUT 300)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(cml_test_control PRIVATE Threads::Threads)
endif()
