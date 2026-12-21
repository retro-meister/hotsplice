cmake_minimum_required(VERSION 3.20)
project(hotsplice_test_project LANGUAGES C CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 17)
add_subdirectory(${HOTSPLICE_DIR} hotsplice)

add_library(helper STATIC helper.cpp)
add_executable(host main.cpp logic.cpp rich.cpp other.c)
target_link_libraries(host PRIVATE helper)
hotsplice_enable(host helper)
target_compile_definitions(host PRIVATE TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
