# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    if(DEFINED ENV{VITASDK})
        set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain")
    else()
        message(FATAL_ERROR "Please set VITASDK or pass -DCMAKE_TOOLCHAIN_FILE=<vitasdk>/share/vita.toolchain.cmake")
    endif()
endif()

project(vitabake_shader_baker VERSION 1.0.0 LANGUAGES C)

include("${VITASDK}/share/vita.cmake" REQUIRED)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

find_package(VitaBake REQUIRED)

add_executable(vitabake_shader_baker
    main.c
    vgxb_writer.c
)

target_compile_options(vitabake_shader_baker PRIVATE
    -Wall -Wextra -Werror
    -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard
)

target_link_libraries(vitabake_shader_baker PRIVATE
    VitaBake::VitaBakeRT
    vitashark
    SceShaccCgExt
    SceShaccCg_stub
    taihen_stub
    SceDisplay_stub
    SceCtrl_stub
    SceIofilemgr_stub
    SceSysmem_stub
    SceKernelThreadMgr_stub
    SceLibKernel_stub
    m
)

vita_create_self(vitabake_shader_baker.self vitabake_shader_baker UNSAFE)
vita_create_vpk(vitabake_shader_baker.vpk "VBAK00001" vitabake_shader_baker.self
    VERSION "01.00"
    NAME "VitaBake Shader Baker"
)
