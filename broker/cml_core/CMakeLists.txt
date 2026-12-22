configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/version_config.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/cml/core/version_config.h"
    @ONLY)

# session.cpp is portable (unit-testable without pipes); connection_server.cpp is Windows-only.
# WP-13: process_registry.cpp and the handler half of control_server.cpp are portable too.
add_library(cml_core STATIC
    src/version.cpp
    src/session.cpp
    src/connection_server.cpp
    src/process_registry.cpp
    src/control_server.cpp
    # WP-07: bind planner (portable; consumes cml_coff and cml_pdb)
    src/bind_names.cpp
    src/bind_plan.cpp
    src/bind_fixups.cpp
    src/bind_json.cpp
    src/bind_types.cpp  # WP-37: signatures of the patch object's functions (.debug$S / .debug$T / type server PDB)
    src/inline_verdict_cache.cpp  # WP-55 (R-62): WP-51's inline-site verdicts across the reloads of one module image
    src/symbol_registry.cpp
    # WP-36 (ADR-0042): proving that an ADDR32NB site is an address displacement. It decodes instructions with the
    # agent's length decoder, which is compiled into this library UNCHANGED (same source file, the broker's flags);
    # the decoder is portable, allocation-free and has no dependency.
    src/imgrel_site.cpp
    # WP-63 (R-69): which statics an inline function's external guard guards, read from the patch's code (same decoder).
    src/guard_code.cpp
    "${PROJECT_SOURCE_DIR}/agent/src/hook/length_decoder.cpp"
    # WP-12: the reload pipeline (portable; the compiler and linker are behind PipelineEnv)
    src/hook_narrowing.cpp
    src/type_layouts.cpp  # WP-72: CML3103, CML3105, CML3106
    src/module_symbols.cpp
    src/patch_image.cpp
    src/source_baseline.cpp
    src/module_audit.cpp
    src/check_command.cpp
    src/license_command.cpp  # ADR-0050
    src/include_scan.cpp  # WP-15: header dependencies
    src/module_index.cpp
    src/module_state.cpp
    src/agent_link.cpp
    src/event_bus.cpp
    src/log_hub.cpp
    src/pipeline.cpp
    src/pipeline_native.cpp
    src/process_reload.cpp  # WP-54: the modules of one process, all or nothing
    # WP-22: patch revert
    src/revert.cpp
    # WP-14: compile on save
    src/save_watcher.cpp
    # WP-20: crash -> patch -> continue
    src/exception_service.cpp
    src/reexecute.cpp  # WP-23: re-execute function after a crash
    src/reload_service.cpp
    # WP-28: failure injection (control commands inject-failure, fault-stages)
    src/fault_injection.cpp
    # WP-21: hot-restart (portable orchestration; restart_win.cpp is the Windows ProcessHost)
    src/restart.cpp
    src/restart_win.cpp)
target_include_directories(cml_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_BINARY_DIR}/generated")
# Only imgrel_site.cpp and guard_code.cpp see the agent's source directory (for "hook/length_decoder.h"); nothing else of
# the agent is used.
set_source_files_properties(src/imgrel_site.cpp src/guard_code.cpp PROPERTIES INCLUDE_DIRECTORIES "${PROJECT_SOURCE_DIR}/agent/src")
target_link_libraries(cml_core PUBLIC cml_util cml_ipc cml_license cml_coff cml_pdb cml_pe cml_toolchain cml_watch)
if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(cml_core PUBLIC Threads::Threads)
endif()
cml_apply_warnings(cml_core)
cml_target_core_style(cml_core)
set_target_properties(cml_core PROPERTIES FOLDER "broker")
