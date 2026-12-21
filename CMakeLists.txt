cmake_minimum_required(VERSION 3.20)
project(splice VERSION 0.1.0 LANGUAGES C CXX)

include(cmake/splice.cmake)

# The whole library is one file that includes the others.
add_library(splice STATIC src/splice.cpp)
target_include_directories(splice PUBLIC include)
target_compile_features(splice PRIVATE cxx_std_17)
if(MSVC)
    target_compile_options(splice PRIVATE /W4 /EHs-c- /GR- /wd4505 /wd4100)
    target_compile_definitions(splice PRIVATE _CRT_SECURE_NO_WARNINGS _HAS_EXCEPTIONS=0)
else()
    # No exceptions, no run-time type information and no C++ standard library: Splice links into C programs.
    target_compile_options(splice PRIVATE -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -fno-exceptions -fno-rtti)
    target_link_libraries(splice PRIVATE ${CMAKE_DL_LIBS})
    find_package(Threads REQUIRED)
    target_link_libraries(splice PRIVATE Threads::Threads)
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
    enable_testing()
    add_subdirectory(examples)
    add_subdirectory(tests)
endif()
