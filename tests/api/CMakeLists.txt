enable_testing()

# API test targets
set(API_TEST_TARGETS
    test_error_handling
    test_scan
    test_toplevel
    test_context
    test_device
    test_events
    test_fwu
    test_hwmon
    test_channel
    test_attr
    test_attr_threads
    test_typed_attr
    test_buffer
    test_lowlevel)

# Share header-only test utilities without creating an empty archive.
add_library(test_common INTERFACE)
target_include_directories(test_common INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_common INTERFACE iio iio_tests_config)

# Build each API test
foreach (test ${API_TEST_TARGETS})
    add_executable(${test} ${test}.c)
    target_link_libraries(${test} PRIVATE test_common iio)
    target_include_directories(
        ${test}
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../
                ${CMAKE_SOURCE_DIR}/include ${CMAKE_BINARY_DIR})
    # Lets tests load a specific fixture instead of the context under test.
    # Only defined when the XML backend is available to open one, so that a test
    # finding this defined but the fixture unusable can treat that as a failure
    # rather than skipping.
    if (WITH_XML_BACKEND)
        target_compile_definitions(
            ${test}
            PRIVATE TESTS_XMLS_DIR="${CMAKE_SOURCE_DIR}/tests/resources/xmls")
    endif ()
    if (WITH_EMU_BACKEND)
        target_compile_definitions(${test} PRIVATE TESTS_WITH_EMU=1)
    endif ()
    set_target_properties(
        ${test}
        PROPERTIES C_STANDARD 99
                   C_STANDARD_REQUIRED ON
                   C_EXTENSIONS OFF)

    # Add as CTest
    add_test(NAME ${test} COMMAND ${test})
    set_tests_properties(${test} PROPERTIES LABELS "api")
    if (WITH_GCOV)
        enable_coverage(${test})
    endif ()
endforeach ()

# emu tests
if (WITH_EMU_BACKEND)
    file(GLOB EMU_XML_FILES "${CMAKE_SOURCE_DIR}/tests/resources/xmls/*.xml")
    foreach (xml_file ${EMU_XML_FILES})
        get_filename_component(xml_name ${xml_file} NAME_WE)
        foreach (test ${API_TEST_TARGETS})
            add_test(NAME ${test}_emu_${xml_name} COMMAND ${test})
            set_tests_properties(
                ${test}_emu_${xml_name}
                PROPERTIES ENVIRONMENT "TESTS_API_URI=emu:${xml_file}" LABELS
                           "emu;${xml_name}")
        endforeach ()
    endforeach ()
endif ()

# Concurrent binary-protocol attribute reads against iiod-emu
if (WITH_IIOD_EMU AND WITH_NETWORK_BACKEND)
    add_dependencies(test_attr_threads iiod-emu)
    add_test(
        NAME attr_threads_ip_emu
        COMMAND
            ${CMAKE_SOURCE_DIR}/tests/daqiri/with_emu.sh
            ${CMAKE_SOURCE_DIR}/tests/resources/xmls/fmcomms2.xml
            ${CMAKE_COMMAND} -E env TESTS_API_URI=ip:127.0.0.1
            $<TARGET_FILE:test_attr_threads>)
    set_tests_properties(
        attr_threads_ip_emu
        PROPERTIES LABELS
                   "api;iiod-emu"
                   ENVIRONMENT
                   "IIOD_EMU=$<TARGET_FILE:iiod-emu>"
                   RESOURCE_LOCK
                   iiod-emu-30431
                   TIMEOUT
                   120)
endif ()

# Master test runner
add_executable(run_all_api_tests run_all_api_tests.c)
target_link_libraries(run_all_api_tests PRIVATE test_common iio)
target_include_directories(
    run_all_api_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
                              ${CMAKE_SOURCE_DIR}/include ${CMAKE_BINARY_DIR})
set_target_properties(
    run_all_api_tests
    PROPERTIES C_STANDARD 99
               C_STANDARD_REQUIRED ON
               C_EXTENSIONS OFF)

# Make targets available to parent scope
set(API_TEST_TARGETS
    ${API_TEST_TARGETS}
    PARENT_SCOPE)
