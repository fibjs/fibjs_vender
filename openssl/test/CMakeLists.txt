cmake_minimum_required(VERSION 3.10)

get_filename_component(lib_dir ${CMAKE_CURRENT_SOURCE_DIR} DIRECTORY)
get_filename_component(lib_name ${lib_dir} NAME)
project(${lib_name}_test)

set(test_libs openssl exlib)

include_directories(
    ${PROJECT_SOURCE_DIR}/../include
)

include(../../build_tools/cmake/LibraryTest.cmake)

# Run the smoke test from any working directory: the fixtures live next to
# this CMakeLists and are compiled in as absolute paths.
target_compile_definitions(${PROJECT_NAME} PRIVATE
    OPENSSL_TEST_CERT="${CMAKE_CURRENT_SOURCE_DIR}/openssl-test-cert.pem"
    OPENSSL_TEST_KEY="${CMAKE_CURRENT_SOURCE_DIR}/openssl-test-key.pem"
)
