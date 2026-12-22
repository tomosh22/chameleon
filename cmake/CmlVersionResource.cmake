# cml_add_version_resource(<target> <description> [ICON <file.ico>])
#
# What Explorer, antivirus products and the signing dialogs show for a shipped binary: product, version, company. The icon gets
# resource id 1, so Explorer uses it and the program can load it with LoadIconW(instance, MAKEINTRESOURCEW(1)).
set(CML_COMPANY_NAME "Chameleon" CACHE STRING "CompanyName of the version resources: the legal entity that sells the product")
set(_cml_version_rc_in "${CMAKE_CURRENT_LIST_DIR}/version.rc.in")

function(cml_add_version_resource target description)
    if(NOT WIN32)
        return()
    endif()
    cmake_parse_arguments(PARSE_ARGV 2 arg "" "ICON" "")
    if(NOT CMAKE_RC_COMPILER_LOADED)  # MSVC and clang-cl enable it with C++
        enable_language(RC)
    endif()
    get_target_property(_type ${target} TYPE)
    if(_type STREQUAL "EXECUTABLE")
        set(CML_RC_FILE "${target}.exe")
        set(CML_RC_FILETYPE "0x1L")  # VFT_APP
    else()
        set(CML_RC_FILE "${target}.dll")
        set(CML_RC_FILETYPE "0x2L")  # VFT_DLL
    endif()
    set(CML_RC_NAME "${target}")
    set(CML_RC_DESCRIPTION "${description}")
    set(CML_RC_ICON "")
    if(arg_ICON)
        set(CML_RC_ICON "1 ICON \"${arg_ICON}\"")
    endif()
    set(_rc "${CMAKE_CURRENT_BINARY_DIR}/${target}_version.rc")
    configure_file("${_cml_version_rc_in}" "${_rc}" @ONLY)
    target_sources(${target} PRIVATE "${_rc}")
endfunction()
