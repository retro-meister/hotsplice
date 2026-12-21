# The test copies tests/project to a scratch folder, builds it, runs it, edits its sources and checks that the
# running program picks the edits up.
if(NOT WIN32)
    add_test(NAME reload COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run.sh ${CMAKE_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/work)
    set_tests_properties(reload PROPERTIES TIMEOUT 600)
endif()
