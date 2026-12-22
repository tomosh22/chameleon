add_executable(cml_broker src/main.cpp)
target_link_libraries(cml_broker PRIVATE cml_core cml_license cml_util)
if(WIN32)
    target_link_libraries(cml_broker PRIVATE shell32)  # CommandLineToArgvW
    cml_add_version_resource(cml_broker "Chameleon broker" ICON "${PROJECT_SOURCE_DIR}/broker/cml_ui/res/chameleon.ico")
endif()
cml_apply_warnings(cml_broker)
cml_target_core_style(cml_broker)
set_target_properties(cml_broker PROPERTIES FOLDER "broker")
