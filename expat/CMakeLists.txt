cmake_minimum_required(VERSION 3.10)

get_filename_component(lib_name ${CMAKE_CURRENT_SOURCE_DIR} NAME)
project(${lib_name})

add_definitions(-DHAVE_EXPAT_CONFIG_H=1)

# Expat 2.11 ships one random-source implementation per platform and its own
# build picks exactly one.  The generic src/ glob would compile all of them,
# so select the same two variants fibjs targets need.
file(GLOB src_list "src/*.c")
list(FILTER src_list EXCLUDE REGEX "random_")
if("${BUILD_OS}" STREQUAL "Windows")
    list(APPEND src_list src/random_rand_s.c)
else()
    list(APPEND src_list src/random_dev_urandom.c)
endif()

include(../build_tools/cmake/Library.cmake)
