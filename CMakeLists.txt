cmake_minimum_required(VERSION 3.16)

option(VITABAKE_HOST_BUILD "Build host-only runtime library without VitaSDK" OFF)
option(VITABAKE_BUILD_TESTS "Build host unit tests" OFF)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VITASDK} AND NOT VITABAKE_HOST_BUILD AND NOT VITABAKE_BUILD_TESTS)
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain")
endif()

project(VitaBake VERSION 1.0.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(VITABAKE_SOURCES
    src/vbake_sbank.c
    src/vbake_tbank.c
)
if(VITA)
    list(APPEND VITABAKE_SOURCES src/vbake_gxm.c)
endif()

add_library(VitaBakeRT STATIC ${VITABAKE_SOURCES})
add_library(VitaBake::VitaBakeRT ALIAS VitaBakeRT)

target_include_directories(VitaBakeRT PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_compile_options(VitaBakeRT PRIVATE
    -Wall -Wextra -Wpedantic -Wno-unused-parameter
)

if(VITA)
    target_compile_options(VitaBakeRT PRIVATE -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard)
    target_link_libraries(VitaBakeRT PUBLIC
        SceGxm_stub
        SceKernelDmacMgr_stub
        SceIofilemgr_stub
        SceSysmem_stub
        SceLibKernel_stub
    )
elseif(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(VitaBakeRT PUBLIC Threads::Threads)
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS VitaBakeRT
    EXPORT VitaBakeTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

install(DIRECTORY include/vitabake
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(FILES
    cmake/VitaBake.cmake
    tools/vitabake.py
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaBake
)

configure_package_config_file(
    cmake/VitaBakeConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/VitaBakeConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaBake
)

write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/VitaBakeConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

configure_file(
    cmake/vitabake.pc.in
    "${CMAKE_CURRENT_BINARY_DIR}/vitabake.pc"
    @ONLY
)

install(EXPORT VitaBakeTargets
    FILE VitaBakeTargets.cmake
    NAMESPACE VitaBake::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaBake
)

install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/VitaBakeConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/VitaBakeConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaBake
)

install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/vitabake.pc"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)

if(VITABAKE_BUILD_TESTS)
    enable_testing()
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_executable(test_vitabake_host tests/test_vitabake_host.c)
    target_link_libraries(test_vitabake_host PRIVATE VitaBakeRT)
    add_test(NAME test_vitabake_host
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_host_tests.py"
                "$<TARGET_FILE:test_vitabake_host>"
                "${CMAKE_CURRENT_BINARY_DIR}/test_fixtures"
    )

    add_executable(test_vgxb_writer
        tests/test_vgxb_writer.c
        vita_baker/vgxb_writer.c
    )
    target_include_directories(test_vgxb_writer PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/vita_baker"
    )
    target_compile_options(test_vgxb_writer PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(test_vgxb_writer PRIVATE VitaBakeRT)
    add_test(NAME test_vgxb_writer
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_vgxb_writer_test.py"
                "$<TARGET_FILE:test_vgxb_writer>"
                "${CMAKE_CURRENT_BINARY_DIR}/test_vgxb_writer_fixtures"
    )
endif()
