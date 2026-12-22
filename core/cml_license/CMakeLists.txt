# WP-32: the licensing hook (interface + no-op provider). ADR-0050: offline licence keys and the trial (commercial.h).
cml_add_core_library(cml_license
    SOURCES src/license.cpp src/key.cpp src/commercial.cpp
    LIBS cml_util cml_ipc cml_proc)
target_link_libraries(cml_license PRIVATE cml_third_party_monocypher)

# Both are set by tools/package/package.ps1. Empty (every development build): licences are not enforced.
set(CML_LICENSE_PUBLIC_KEYS "" CACHE STRING "Ed25519 public key(s) that licence keys are checked with: 64 hex digits each, separated by ',' (docs/SELLING.md)")
set(CML_RELEASE_DATE "" CACHE STRING "Day of this release, YYYY-MM-DD; compared with a perpetual licence's last covered release day")
if(NOT CML_LICENSE_PUBLIC_KEYS MATCHES "^[0-9a-fA-F, ]*$")
    message(FATAL_ERROR "CML_LICENSE_PUBLIC_KEYS must be hexadecimal digits; got '${CML_LICENSE_PUBLIC_KEYS}'")
endif()
if(CML_LICENSE_PUBLIC_KEYS AND NOT CML_RELEASE_DATE MATCHES "^[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]$")
    message(FATAL_ERROR "a build that enforces licences needs CML_RELEASE_DATE=YYYY-MM-DD; got '${CML_RELEASE_DATE}'")
endif()
set_property(SOURCE src/commercial.cpp APPEND PROPERTY COMPILE_DEFINITIONS
    "CML_LICENSE_PUBLIC_KEYS=\"${CML_LICENSE_PUBLIC_KEYS}\"" "CML_RELEASE_DATE=\"${CML_RELEASE_DATE}\"")

# WP-32: docs/TROUBLESHOOTING.md has an entry for every diagnostic id defined in code (fails when one is missing).
if(CML_BUILD_TESTS)
    add_test(NAME docs.troubleshooting
        COMMAND ${CMAKE_COMMAND} -DCML_SOURCE_DIR=${PROJECT_SOURCE_DIR} -P ${PROJECT_SOURCE_DIR}/tools/package/check_troubleshooting.cmake)
endif()
