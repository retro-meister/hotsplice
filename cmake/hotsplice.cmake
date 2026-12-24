# hotsplice_enable(target...)
#
# Makes the targets reloadable: adds the compiler and linker flags hotsplice needs, defines HOTSPLICE_ENABLED=1 and links
# the hotsplice library. Call it for the executable and for every library of yours that it uses, static or shared.
#
# It does nothing in Release and MinSizeRel builds. There, hotsplice.h turns every call into a no-op.

set(HOTSPLICE_OFF_CONFIGS "Release;MinSizeRel" CACHE STRING "Build configurations in which hotsplice is switched off")

function(hotsplice_enable)
    set(on "$<NOT:$<IN_LIST:$<CONFIG>,${HOTSPLICE_OFF_CONFIGS}>>")
    foreach(target ${ARGN})
        get_target_property(hotsplice_include hotsplice INTERFACE_INCLUDE_DIRECTORIES)
        target_include_directories(${target} PRIVATE ${hotsplice_include})
        target_compile_definitions(${target} PRIVATE "$<${on}:HOTSPLICE_ENABLED=1>")
        get_target_property(type ${target} TYPE)
        # hotsplice itself goes into the executable only. One copy looks after every module.
        if(type STREQUAL "EXECUTABLE")
            target_link_libraries(${target} PRIVATE "$<${on}:hotsplice>")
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
            if(APPLE AND NOT type STREQUAL "STATIC_LIBRARY" AND NOT type STREQUAL "OBJECT_LIBRARY")
                # In optimized builds Apple's linker merges identical functions, and then also drops the room before
                # every function.
                target_link_options(${target} PRIVATE "$<${on}:LINKER:-no_deduplicate>")
            endif()
        endif()
    endforeach()
endfunction()
