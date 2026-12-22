# WP-32: unit.license (the licensing hook and its no-op provider), ADR-0050 (licence keys, the trial)
cml_add_unit_test(license
    SOURCES test_license.cpp test_commercial.cpp
    LIBS cml_license)
