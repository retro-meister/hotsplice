# splice_enable(target...)
#
# Makes the targets reloadable: adds the compiler and linker flags Splice needs, defines SPLICE_ENABLED=1 and links
# the Splice library. Call it for the executable and for every static library of yours that goes into it.
#
# It does nothing in Release and MinSizeRel builds. There, splice.h turns every call into a no-op.

set(SPLICE_OFF_CONFIGS "Release;MinSizeRel" CACHE STRING "Build configurations in which Splice is switched off")

function(splice_enable)
    set(on "$<NOT:$<IN_LIST:$<CONFIG>,${SPLICE_OFF_CONFIGS}>>")
    foreach(target ${ARGN})
        get_target_property(splice_include splice INTERFACE_INCLUDE_DIRECTORIES)
        target_include_directories(${target} PRIVATE ${splice_include})
        target_compile_definitions(${target} PRIVATE "$<${on}:SPLICE_ENABLED=1>")
        get_target_property(type ${target} TYPE)
        if(NOT type STREQUAL "STATIC_LIBRARY" AND NOT type STREQUAL "OBJECT_LIBRARY")
            target_link_libraries(${target} PRIVATE "$<${on}:splice>")
        endif()

        if(MSVC)
            # /Gy and /Gw give every function and variable its own section. Debug information must be on (/Zi or
            # /Z7), which CMake's Debug and RelWithDebInfo configurations already do.
            target_compile_options(${target} PRIVATE "$<${on}:/Gy;/Gw>")
            if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR CMAKE_C_COMPILER_ID STREQUAL "Clang")
                target_compile_options(${target} PRIVATE "$<${on}:-hotpatch>")
            endif()
            if(NOT type STREQUAL "STATIC_LIBRARY" AND NOT type STREQUAL "OBJECT_LIBRARY")
                # /FUNCTIONPADMIN leaves room before each function for a jump. /OPT:NOREF and /OPT:NOICF keep every
                # function, and keep identical functions apart.
                target_link_options(${target} PRIVATE "$<${on}:/DEBUG:FULL;/FUNCTIONPADMIN:16;/OPT:NOREF;/OPT:NOICF;/INCREMENTAL:NO>")
            endif()
        else()
            # Room for a jump at the start of every function, and debug info to tell which file each symbol is from.
            if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64|ARM64")
                target_compile_options(${target} PRIVATE "$<${on}:-fpatchable-function-entry=5,4>")
            else()
                # Functions start on a 16-byte boundary so the address written before each one sits in one cache
                # line and can be replaced in a single step.
                target_compile_options(${target} PRIVATE "$<${on}:-fpatchable-function-entry=18,16;-falign-functions=16>")
            endif()
            target_compile_options(${target} PRIVATE "$<${on}:-g;-fno-omit-frame-pointer>")
        endif()
    endforeach()
endfunction()
