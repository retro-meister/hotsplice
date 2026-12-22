cmake_minimum_required(VERSION 3.20)
project(hotsplice_test_project LANGUAGES C CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 17)
add_subdirectory(${HOTSPLICE_DIR} hotsplice)

add_library(helper STATIC helper.cpp)
add_library(shlib SHARED shlib.cpp shlib_inner.cpp)
target_compile_definitions(shlib PRIVATE SHLIB_BUILD)
add_executable(host main.cpp logic.cpp rich.cpp other.c uses.cpp)
target_link_libraries(host PRIVATE helper shlib)
hotsplice_enable(host helper shlib)
target_compile_definitions(host PRIVATE TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
