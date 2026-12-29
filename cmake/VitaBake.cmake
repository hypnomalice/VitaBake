# SPDX-License-Identifier: MIT
# VitaBake CMake Integration — Offline Shader & Texture Baking at Build Time
#
# Usage:
#   find_package(VitaBake REQUIRED)
#   vitabake_add_shader_bank(my_shaders
#       OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/shaders.vgxb"
#       SOURCES shaders/basic_v.cg shaders/basic_f.cg
#       AUDIT_MD "${CMAKE_CURRENT_BINARY_DIR}/shader_audit.md"
#       HEADER "${CMAKE_CURRENT_BINARY_DIR}/shader_ids.h"
#   )
#   add_dependencies(my_app my_shaders)

find_package(Python3 COMPONENTS Interpreter QUIET)

set(_VITABAKE_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/vitabake.py")
if(NOT EXISTS "${_VITABAKE_SCRIPT}")
    set(_VITABAKE_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/../tools/vitabake.py")
endif()

function(vitabake_add_shader_bank TARGET_NAME)
    cmake_parse_arguments(VB
        "FAST_PRECISION;NO_STRIP;AUDIT"
        "OUTPUT;OPT;HEADER;AUDIT_MD;AUDIT_JSON;TOOLS_DIR;CACHE_DIR"
        "SOURCES;INCLUDES;DEFINES"
        ${ARGN}
    )
    if(NOT VB_OUTPUT OR NOT VB_SOURCES)
        message(FATAL_ERROR "vitabake_add_shader_bank: OUTPUT and SOURCES are required")
    endif()
    set(_py "${Python3_EXECUTABLE}")
    if(NOT _py)
        set(_py "python3")
    endif()

    set(_cmd "${_py}" "${_VITABAKE_SCRIPT}")
    if(VB_TOOLS_DIR)
        list(APPEND _cmd --tools-dir "${VB_TOOLS_DIR}")
    endif()
    list(APPEND _cmd shaders ${VB_SOURCES} -o "${VB_OUTPUT}")
    if(VB_OPT)
        list(APPEND _cmd -O "${VB_OPT}")
    endif()
    if(VB_FAST_PRECISION)
        list(APPEND _cmd --fast-precision)
    endif()
    if(VB_NO_STRIP)
        list(APPEND _cmd --no-strip)
    endif()
    if(VB_AUDIT)
        list(APPEND _cmd --audit)
    endif()
    if(VB_AUDIT_MD)
        list(APPEND _cmd --audit-md "${VB_AUDIT_MD}")
    endif()
    if(VB_AUDIT_JSON)
        list(APPEND _cmd --audit-json "${VB_AUDIT_JSON}")
    endif()
    if(VB_HEADER)
        list(APPEND _cmd --emit-header "${VB_HEADER}")
    endif()
    if(VB_CACHE_DIR)
        list(APPEND _cmd --cache-dir "${VB_CACHE_DIR}")
    endif()
    foreach(_inc ${VB_INCLUDES})
        list(APPEND _cmd -I "${_inc}")
    endforeach()
    foreach(_def ${VB_DEFINES})
        list(APPEND _cmd -D "${_def}")
    endforeach()

    set(_byproducts)
    if(VB_HEADER)
        list(APPEND _byproducts "${VB_HEADER}")
    endif()
    if(VB_AUDIT_MD)
        list(APPEND _byproducts "${VB_AUDIT_MD}")
    endif()
    if(VB_AUDIT_JSON)
        list(APPEND _byproducts "${VB_AUDIT_JSON}")
    endif()

    add_custom_command(
        OUTPUT "${VB_OUTPUT}"
        BYPRODUCTS ${_byproducts}
        COMMAND ${_cmd}
        DEPENDS ${VB_SOURCES} "${_VITABAKE_SCRIPT}"
        COMMENT "[VitaBake] Baking shader bank ${VB_OUTPUT}"
        VERBATIM
    )
    add_custom_target(${TARGET_NAME} ALL DEPENDS "${VB_OUTPUT}")
endfunction()

function(vitabake_add_texture_bank TARGET_NAME)
    cmake_parse_arguments(VB
        "NO_MIPS;LINEAR;SRGB"
        "OUTPUT;FORMAT;HEADER;TOOLS_DIR"
        "INPUTS"
        ${ARGN}
    )
    if(NOT VB_OUTPUT OR NOT VB_INPUTS)
        message(FATAL_ERROR "vitabake_add_texture_bank: OUTPUT and INPUTS are required")
    endif()
    set(_py "${Python3_EXECUTABLE}")
    if(NOT _py)
        set(_py "python3")
    endif()

    set(_cmd "${_py}" "${_VITABAKE_SCRIPT}")
    if(VB_TOOLS_DIR)
        list(APPEND _cmd --tools-dir "${VB_TOOLS_DIR}")
    endif()
    list(APPEND _cmd textures ${VB_INPUTS} -o "${VB_OUTPUT}")
    if(VB_FORMAT)
        list(APPEND _cmd -f "${VB_FORMAT}")
    endif()
    if(VB_NO_MIPS)
        list(APPEND _cmd --no-mips)
    endif()
    if(VB_LINEAR)
        list(APPEND _cmd --linear)
    endif()
    if(VB_SRGB)
        list(APPEND _cmd --srgb)
    endif()
    if(VB_HEADER)
        list(APPEND _cmd --emit-header "${VB_HEADER}")
    endif()

    set(_byproducts)
    if(VB_HEADER)
        list(APPEND _byproducts "${VB_HEADER}")
    endif()

    add_custom_command(
        OUTPUT "${VB_OUTPUT}"
        BYPRODUCTS ${_byproducts}
        COMMAND ${_cmd}
        DEPENDS ${VB_INPUTS} "${_VITABAKE_SCRIPT}"
        COMMENT "[VitaBake] Baking texture bank ${VB_OUTPUT}"
        VERBATIM
    )
    add_custom_target(${TARGET_NAME} ALL DEPENDS "${VB_OUTPUT}")
endfunction()
