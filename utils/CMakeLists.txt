cmake_minimum_required(VERSION 3.13)

set(IIO_UTILS_TARGETS
    iio_genxml
    iio_info
    iio_attr
    iio_rwdev
    iio_daqiri_bench
    iio_reg
    iio_event
    iio_ping)
if (PTHREAD_LIBRARIES OR ANDROID)
    list(APPEND IIO_UTILS_TARGETS iio_stresstest)
endif ()

if (APPLE)
    if (OSX_FRAMEWORK)
        # Add relative rpath to iio library (which is in the same framework)
        set(CMAKE_INSTALL_RPATH "@executable_path/../..")
    else ()
        set(CMAKE_INSTALL_RPATH "@executable_path/../lib")
    endif ()
    set(CMAKE_BUILD_WITH_INSTALL_RPATH ON)
endif ()

if (WIN32)
    set(LIBIIO_ORIGINAL_FILENAME)
    set(LIBIIO_RC ${CMAKE_CURRENT_BINARY_DIR}/properties.rc)
    configure_file(../properties.rc.cmakein ${LIBIIO_RC} @ONLY)
endif ()

add_library(iio_utils_helper OBJECT iio_common.c gen_code.c)
target_link_libraries(iio_utils_helper LINK_PRIVATE iio iio_common_config)
target_compile_definitions(iio_common_config INTERFACE _POSIX_C_SOURCE=200809L)
if (MSVC)
    target_sources(iio_utils_helper PRIVATE ../deps/wingetopt/src/getopt.c)
    target_include_directories(iio_utils_helper PUBLIC ../deps/wingetopt/src)
    target_compile_definitions(iio_utils_helper PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_link_options(iio_utils_helper PUBLIC /DEBUG)
endif ()
set_target_properties(
    iio_utils_helper
    PROPERTIES C_STANDARD 99
               C_STANDARD_REQUIRED ON
               C_EXTENSIONS OFF)

foreach (test ${IIO_UTILS_TARGETS})
    project(${test} LANGUAGES C)
    add_executable(${test} ${test}.c ${GETOPT_C_FILE} ${LIBIIO_RC})
    set_target_properties(
        ${test}
        PROPERTIES C_STANDARD 99
                   C_STANDARD_REQUIRED ON
                   C_EXTENSIONS OFF)
    if (CMAKE_COMPILER_IS_GNUCC)
        target_compile_definitions(${test} PRIVATE IIO_CHECK_RET)
    endif ()
    target_link_libraries(${test} LINK_PRIVATE iio iio_utils_helper)
    if (MSVC)
        target_link_options(${test} PUBLIC /DEBUG)
    endif ()
    if (WITH_GCOV)
        enable_coverage(${test})
    endif ()
endforeach ()

if (PTHREAD_LIBRARIES)
    set(IIO_TESTS_NEED_PTHREAD iio_rwdev iio_stresstest)

    foreach (test ${IIO_TESTS_NEED_PTHREAD})
        target_link_libraries(${test} LINK_PRIVATE ${PTHREAD_LIBRARIES})
    endforeach ()
endif ()

# Make the test targets available to the main CMakeLists.txt
set(IIO_UTILS_TARGETS
    ${IIO_UTILS_TARGETS}
    PARENT_SCOPE)
