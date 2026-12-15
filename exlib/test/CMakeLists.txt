cmake_minimum_required(VERSION 3.10)

get_filename_component(lib_dir ${CMAKE_CURRENT_SOURCE_DIR} DIRECTORY)
get_filename_component(lib_name ${lib_dir} NAME)
project(${lib_name}_test)

set(test_libs gtest)

include(../../build_tools/cmake/LibraryTest.cmake)

if(NOT CMAKE_HOST_SYSTEM_NAME STREQUAL "Windows")
    if(BUILD_ARCH STREQUAL "loong64ow")
        set(ctx_arch loong64)
    else()
        set(ctx_arch ${BUILD_ARCH})
    endif()
    target_include_directories(${lib_name}_test PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../src/ctx/${ctx_arch}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../src/ctx/common")
endif()
