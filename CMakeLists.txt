cmake_minimum_required(VERSION 3.20)
project(hotsplice VERSION 0.1.0 LANGUAGES C CXX)

include(cmake/hotsplice.cmake)

# The whole library is one file that includes the others.
add_library(hotsplice STATIC src/hotsplice.cpp)
target_include_directories(hotsplice PUBLIC include)
target_compile_features(hotsplice PRIVATE cxx_std_17)
if(MSVC)
    target_compile_options(hotsplice PRIVATE /W4 /EHs-c- /GR- /wd4505 /wd4100)
    target_compile_definitions(hotsplice PRIVATE _CRT_SECURE_NO_WARNINGS _HAS_EXCEPTIONS=0)
else()
    # No exceptions, no run-time type information and no C++ standard library: hotsplice links into C programs.
    target_compile_options(hotsplice PRIVATE -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -fno-exceptions -fno-rtti)
    target_link_libraries(hotsplice PRIVATE ${CMAKE_DL_LIBS})
    find_package(Threads REQUIRED)
    target_link_libraries(hotsplice PRIVATE Threads::Threads)
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
    enable_testing()
    add_subdirectory(examples)
    add_subdirectory(tests)
endif()
