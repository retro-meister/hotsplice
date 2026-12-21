# The test copies tests/project to a scratch folder, builds it, runs it, edits its sources and checks that the
# running program picks the edits up.
if(WIN32)
    # The same checks with MSVC, driven by Python because Windows has no bash of its own.
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_FOUND)
        add_test(NAME reload COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_windows.py ${CMAKE_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/work)
    endif()
else()
    add_test(NAME reload COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run.sh ${CMAKE_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/work)
endif()
if(TEST reload)
    set_tests_properties(reload PROPERTIES TIMEOUT 600)
endif()
