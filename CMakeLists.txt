# Note to contributors that want to add new options:
# Use iio_option() instead of option() when declaring an option that belongs
# to POSIX configuration or MCU configuration. See: libiio/cmake/Utilities.cmake
# Options unrelated to the above configuration can still use the native option().

message(STATUS "cmake version: ${CMAKE_VERSION}")
cmake_minimum_required(VERSION 3.13)

cmake_policy(SET CMP0048 NEW) # project() sets the VERSION variables
project(
    libiio
    LANGUAGES C
    VERSION 1.1.0)

include(cmake/Utilities.cmake)

# Set the default install path to /usr
if (NOT WIN32 AND CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX
        "/usr"
        CACHE PATH "default install path" FORCE)
endif ()

if (MINGW)
    set(WIN32 ON)
endif ()

set(LIBIIO_VERSION_MAJOR ${PROJECT_VERSION_MAJOR})
set(LIBIIO_VERSION_MINOR ${PROJECT_VERSION_MINOR})
set(LIBIIO_VERSION_PATCH ${PROJECT_VERSION_PATCH})
set(VERSION "${PROJECT_VERSION}")
if (WIN32)
    string(TIMESTAMP BUILD_YEAR "%Y")
    string(REPLACE "." "," LIBIIO_FILEVERSION ${VERSION})
endif ()

if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE
        RelWithDebInfo
        CACHE
            STRING
            "Choose the type of build, options are: None(CMAKE_CXX_FLAGS or CMAKE_C_FLAGS used) Debug Release RelWithDebInfo MinSizeRel."
            FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS None Debug Release
                                                 RelWithDebInfo MinSizeRel)
endif ()

iio_option(BUILD_SHARED_LIBS "Build shared libraries" ON "POSIX")
iio_option(CPP_EXAMPLES "Build C++ examples" OFF "POSIX")

add_library(
    iio
    attr.c
    backend.c
    block.c
    buffer.c
    channel.c
    context.c
    device.c
    events.c
    fwu.c
    library.c
    mask.c
    scan.c
    sort.c
    stream.c
    task.c
    utilities.c
    ${CMAKE_CURRENT_BINARY_DIR}/iio-config.h)

if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND NOT ${CMAKE_SYSTEM_NAME}
                                                STREQUAL "Darwin")
    # Specify that the symbols referenced by Libiio should be searched from
    # within Libiio itself first. This makes sure that the library won't
    # call the symbols from the compat layer if the compat layer is used.

    if (BUILD_SHARED_LIBS)
        target_link_options(iio PRIVATE -Wl,-Bsymbolic)
    endif ()
endif ()

# Restrict the exported ABI to the symbols listed in libiio.map. This is what
# turns the 1.0 export surface into a reviewed, frozen list rather than
# whatever the compiler's visibility default happens to leave behind; see the
# comment at the top of that file. Skipped on Windows, where exports come from
# __declspec(dllexport) and PE has no equivalent concept.
if (BUILD_SHARED_LIBS AND NOT WIN32)
    set(LIBIIO_VERSION_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/libiio.map")

    include(CheckCSourceCompiles)
    set(_saved_required_flags "${CMAKE_REQUIRED_FLAGS}")

    # Probe with a throwaway script rather than libiio.map: none of libiio's
    # symbols exist in the test program, which the check below would report as
    # a failure of the linker to support the option at all.
    set(_probe_map "${CMAKE_CURRENT_BINARY_DIR}/version-script-probe.map")
    file(WRITE "${_probe_map}" "PROBE { global: main; local: *; };\n")
    set(CMAKE_REQUIRED_FLAGS
        "${_saved_required_flags} -Wl,--version-script=${_probe_map}")
    check_c_source_compiles("int main(void) { return 0; }"
                            HAS_LD_VERSION_SCRIPT)

    # Optional sources mean that not every symbol in the map is built in every
    # configuration: the iiod client, the XML backend and the locking
    # implementation are all switchable. Whether a listed symbol that is not
    # defined is an error depends on the linker and on how the distribution
    # configured it, so ask for the lenient behaviour explicitly rather than
    # relying on the default.
    set(CMAKE_REQUIRED_FLAGS "${_saved_required_flags} -Wl,--undefined-version")
    check_c_source_compiles("int main(void) { return 0; }"
                            HAS_LD_UNDEFINED_VERSION)

    set(CMAKE_REQUIRED_FLAGS "${_saved_required_flags}")
    unset(_saved_required_flags)
    unset(_probe_map)

    if (HAS_LD_VERSION_SCRIPT)
        target_link_options(iio PRIVATE
                            "-Wl,--version-script=${LIBIIO_VERSION_SCRIPT}")
        if (HAS_LD_UNDEFINED_VERSION)
            target_link_options(iio PRIVATE -Wl,--undefined-version)
        endif ()

        # Relink when the map changes, not just when a source does.
        set_property(
            TARGET iio
            APPEND
            PROPERTY LINK_DEPENDS "${LIBIIO_VERSION_SCRIPT}")
    else ()
        message(
            STATUS
                "Linker does not support --version-script; libiio will export more than libiio.map describes"
        )
    endif ()
endif ()

if (${CMAKE_SYSTEM_NAME} MATCHES "Darwin")
    option(OSX_FRAMEWORK "Create a OSX_FRAMEWORK" ON)
else ()
    set(OSX_FRAMEWORK OFF)
endif ()

if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|MSVC")
    iio_option(LIBIIO_COMPAT "Add compatibility layer for libiio 0.x" ON
               "POSIX")
    if (LIBIIO_COMPAT)
        add_library(iio-compat compat.c)
        if (WIN32)
            target_sources(iio-compat PRIVATE dynamic-windows.c)
            set(LIBIIO1_NAME "$<TARGET_FILE_NAME:iio>")
        else ()
            target_sources(iio-compat PRIVATE dynamic-unix.c)
            target_link_libraries(iio-compat PRIVATE dl)
            if (${CMAKE_SYSTEM_NAME} MATCHES "Darwin")
                if (OSX_FRAMEWORK)
                    set(LIBIIO1_NAME
                        "iio.framework/Versions/${PROJECT_VERSION}/iio")
                else ()
                    set(LIBIIO1_NAME
                        "@loader_path/libiio.${PROJECT_VERSION_MAJOR}.dylib")
                endif ()
            else ()
                set(LIBIIO1_NAME "libiio.so.${PROJECT_VERSION_MAJOR}")
            endif ()
        endif ()
        target_compile_definitions(iio-compat
                                   PRIVATE LIBIIO1_NAME="${LIBIIO1_NAME}")

        target_include_directories(iio-compat PUBLIC ${CMAKE_BINARY_DIR}
                                                     include)
        target_compile_definitions(iio-compat PRIVATE LIBIIO_COMPAT_EXPORTS)
        set(IIO_COMPAT_LIB iio-compat)

        set_target_properties(
            iio-compat
            PROPERTIES OUTPUT_NAME iio
                       NO_SONAME ON
                       VERSION 0.99
                       SOVERSION 0)
        if (NOT WIN32)
            set_target_properties(iio-compat PROPERTIES SUFFIX .so.0)
        endif ()
        if (WITH_GCOV)
            enable_coverage(iio-compat)
        endif ()
    endif ()
endif ()

set(IIO_PUBLIC_HEADERS
    include/iio/iio.h;include/iio/iio-debug.h;include/iio/iio-lock.h;include/iio/iiod-client.h;include/iio/iio-backend.h
)

if (CPP_BINDINGS)
    list(APPEND IIO_PUBLIC_HEADERS bindings/cpp/iio.hpp)
endif ()

# The Makefiles/Ninja generators only embed PUBLIC_HEADER files into a
# FRAMEWORK bundle if those headers are also part of the target's sources;
# unlike the Xcode generator, they don't discover PUBLIC_HEADER files on
# their own. Only needed for the OSX_FRAMEWORK build, so keep it out of
# other builds where it has no effect but confuses tooling that walks
# target sources (e.g. the SPDX license-header scan below).
if (OSX_FRAMEWORK)
    target_sources(iio PRIVATE ${IIO_PUBLIC_HEADERS})
endif ()

set_target_properties(
    iio
    PROPERTIES VERSION ${PROJECT_VERSION}
               SOVERSION ${PROJECT_VERSION_MAJOR}
               PUBLIC_HEADER "${IIO_PUBLIC_HEADERS}")
set(IIO_C_STANDARD 99)
set(IIO_POSIX_C_SOURCE 200809L)
set_target_properties(
    iio ${IIO_COMPAT_LIB}
    PROPERTIES FRAMEWORK ${OSX_FRAMEWORK}
               C_STANDARD ${IIO_C_STANDARD}
               C_STANDARD_REQUIRED ON
               C_EXTENSIONS OFF)
if (WIN32)
    if (MSVC)
        target_link_options(iio PUBLIC /DEBUG)
        set(LIBIIO_WIN32_PREFIX lib)
    endif ()

    # On Windows, DLLs aren't suffixed with the library's version;
    # therefore the libiio 1.x DLL needs to have a different name
    # than the compatibility library.
    set_target_properties(
        iio PROPERTIES OUTPUT_NAME
                       ${LIBIIO_WIN32_PREFIX}iio${PROJECT_VERSION_MAJOR})

    if (IIO_COMPAT_LIB)
        set_target_properties(
            ${IIO_COMPAT_LIB}
            PROPERTIES OUTPUT_NAME libiio
                       PREFIX ""
                       IMPORT_PREFIX "")
    endif ()
endif ()

target_include_directories(iio PUBLIC include ${CMAKE_SOURCE_DIR}
                                      ${CMAKE_BINARY_DIR})

target_compile_definitions(iio PRIVATE LIBIIO_EXPORTS)

target_compile_definitions(
    iio
    PUBLIC # Request Posix 2008.09
           _POSIX_C_SOURCE=${IIO_POSIX_C_SOURCE}
           __XSI_VISIBLE=500
           # Per https://www.mingw.org/wiki/Use_more_recent_defined_functions
           $<$<PLATFORM_ID:MinGW>:_WIN32_WINNT=0x600
           WINVER=0x600>
           # full Single Unix Standard v3 (SUSv3) conformance (the Unix API)
           $<$<PLATFORM_ID:Darwin>:_DARWIN_C_SOURCE>
           # Set -DLIBIIO_STATIC if building statically
           $<$<NOT:$<BOOL:${BUILD_SHARED_LIBS}>>:LIBIIO_STATIC>)

if (${CMAKE_SYSTEM_NAME} MATCHES "FreeBSD|DragonFly|OpenBSD|NetBsd")
    target_compile_definitions(iio PUBLIC __BSD_VISIBLE)
    list(APPEND CMAKE_REQUIRED_DEFINITIONS -D__BSD_VISIBLE=1)
endif ()

include(GNUInstallDirs)

if (BUILD_SHARED_LIBS)
    iio_option(WITH_MODULES "Enable support for dynamically-loaded modules" OFF
               "POSIX")
    if (WITH_MODULES)
        target_sources(iio PRIVATE dynamic.c)
        if (WIN32)
            target_sources(iio PRIVATE dynamic-windows.c)
        else ()
            target_sources(iio PRIVATE dynamic-unix.c)
            target_link_libraries(iio PRIVATE dl)
        endif ()

        # Lets test builds load modules from the build tree; the directory is
        # otherwise fixed at configure time.
        set(IIO_MODULES_DIR_OVERRIDE
            ""
            CACHE PATH "Load modules from here instead of the install dir")
        mark_as_advanced(IIO_MODULES_DIR_OVERRIDE)
        if (IIO_MODULES_DIR_OVERRIDE)
            set(IIO_MODULES_DIR "${IIO_MODULES_DIR_OVERRIDE}")
            # dynamic.c appends the file name directly
            if (NOT IIO_MODULES_DIR MATCHES "[/\\\\]$")
                string(APPEND IIO_MODULES_DIR "/")
            endif ()
            file(TO_NATIVE_PATH "${IIO_MODULES_DIR}" IIO_MODULES_DIR)
        else ()
            file(TO_NATIVE_PATH "${CMAKE_INSTALL_FULL_LIBDIR}/libiio/"
                 IIO_MODULES_DIR)
        endif ()
        string(REPLACE "\\" "\\\\" IIO_MODULES_DIR ${IIO_MODULES_DIR})
    endif ()
endif ()

iio_option(WITH_EXAMPLES "Build examples" OFF "POSIX")
iio_option(WITH_UTILS "Build the Libiio utility programs" ON "POSIX")
iio_option(WITH_IIOD_EMU "Build the IIO device emulator" OFF "POSIX")

if (NOT LOG_LEVEL)
    set(LOG_LEVEL
        Info
        CACHE STRING "Default log level" FORCE)
    set_property(CACHE LOG_LEVEL PROPERTY STRINGS NoLog Error Warning Info
                                          Debug)
endif ()

if (NOT MAX_LOG_LEVEL)
    set(MAX_LOG_LEVEL
        Debug
        CACHE STRING "Maximum log level supported" FORCE)
    set_property(CACHE MAX_LOG_LEVEL PROPERTY STRINGS NoLog Error Warning Info
                                              Debug)
endif ()

set(LEVEL_NoLog 1)
set(LEVEL_Error 2)
set(LEVEL_Warning 3)
set(LEVEL_Info 4)
set(LEVEL_Debug 5)
set(DEFAULT_LOG_LEVEL ${LEVEL_${LOG_LEVEL}})
set(MAX_LOG_LEVEL_VALUE ${LEVEL_${MAX_LOG_LEVEL}})

if (DEFAULT_LOG_LEVEL GREATER MAX_LOG_LEVEL_VALUE)
    message(
        SEND_ERROR
            "Default log level cannot be more than the maximum log level.")
endif ()

add_library(iio_common_config INTERFACE)

if (MSVC)
    string(REPLACE "/RTC1" "" CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
    string(REPLACE "/RTC1" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")

    target_compile_options(
        iio_common_config
        INTERFACE
            /W4
            /wd4200
            /wd4127
            /wd4100
            # Apply Debug flags only when building in debug mode
            # O1: Triggers constant folding to eliminate 'if (0)' blocks
            # Ob1: Allow inline expansion for functions to help prune dead code paths
            $<$<CONFIG:Debug>:/O1
            /Ob1>)
    # Apply Linker flags to strip unreferenced code and data
    # /OPT:REF: Eliminates functions and data that are never referenced
    # /INCREMENTAL:NO: Required to enable /OPT:REF stripping
    target_link_options(iio_common_config INTERFACE $<$<CONFIG:Debug>:/OPT:REF
                        /INCREMENTAL:NO>)
    # W4 displays level 1, 2, 3, and 4 (informational) warnings that aren't off by default
    # C4200: nonstandard extension used : zero-sized array in struct (usb.h)
    # C4127: conditional expression is constant (IIO_ERROR and IIO_DEBUG macros)
    # C4100: unreferenced parameter; same as -Wno-unused-parameter

    set(CMAKE_FIND_LIBRARY_PREFIXES "lib" "")
    set(CMAKE_FIND_LIBRARY_SUFFIXES ".dll.a" ".a" ".lib")

elseif (CMAKE_COMPILER_IS_GNUCC)
    if (NOT WIN32)
        target_compile_options(iio PUBLIC -fvisibility=hidden)
    endif ()

    include(CheckCCompilerFlag)
    check_c_compiler_flag(-Wpedantic HAS_WPEDANTIC)
    check_c_compiler_flag(-Wshadow HAS_WSHADOW)

    target_compile_options(
        iio_common_config
        INTERFACE -Wall -Wextra -Wno-unused-parameter
                  $<$<BOOL:HAS_WPEDANTIC>:-Wpedantic>
                  $<$<BOOL:HAS_WSHADOW>:-Wshadow>)

elseif (CMAKE_C_COMPILER_ID STREQUAL "Clang")
    target_compile_options(iio_common_config INTERFACE -Wall -Wextra -pedantic
                                                       -Wno-unused-parameter)
else ()
    message(STATUS "Unknown compiler, please report upstream")
    message(STATUS "CMAKE_C_COMPILER_ID : " ${CMAKE_C_COMPILER_ID})
    message(STATUS "CFLAGS set to " ${CMAKE_C_FLAGS})
endif ()

target_link_libraries(iio PRIVATE iio_common_config)

include(CheckSymbolExists)
# Run the checks with the same flags used during the actual build, so that
# the probe compilation matches what the compiler will see (e.g. -std=c99
# sets __STRICT_ANSI__ in GCC, which can hide POSIX extensions in MinGW
# headers). IIO_C_STANDARD and IIO_POSIX_C_SOURCE are the single source of
# truth; changing them above automatically updates the checks below.
set(_saved_CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS}")
set(_saved_CMAKE_REQUIRED_DEFINITIONS "${CMAKE_REQUIRED_DEFINITIONS}")
list(APPEND CMAKE_REQUIRED_FLAGS "-std=c${IIO_C_STANDARD}")
list(APPEND CMAKE_REQUIRED_DEFINITIONS
     "-D_POSIX_C_SOURCE=${IIO_POSIX_C_SOURCE}" "-D__XSI_VISIBLE=500")
check_symbol_exists(strdup "string.h" HAS_STRDUP)
check_symbol_exists(strndup "string.h" HAS_STRNDUP)
check_symbol_exists(strerror_r "string.h" HAS_STRERROR_R)
check_symbol_exists(strtok_r "string.h" HAS_STRTOK_R)
check_symbol_exists(newlocale "locale.h" HAS_NEWLOCALE)
check_symbol_exists(clock_gettime "time.h" HAS_CLOCK_GETTIME)
check_symbol_exists(nanosleep "time.h" HAS_NANOSLEEP)
set(CMAKE_REQUIRED_FLAGS "${_saved_CMAKE_REQUIRED_FLAGS}")
set(CMAKE_REQUIRED_DEFINITIONS "${_saved_CMAKE_REQUIRED_DEFINITIONS}")
unset(_saved_CMAKE_REQUIRED_FLAGS)
unset(_saved_CMAKE_REQUIRED_DEFINITIONS)

# For EAI_* codes
include(CheckIncludeFile)
check_include_file("netdb.h" HAVE_NETDB_H)

if (HAS_CLOCK_GETTIME)
    target_compile_definitions(iio PRIVATE CLOCK_GETTIME_AVAILABLE=1)
endif ()

if (HAS_NANOSLEEP)
    target_compile_definitions(iio PRIVATE NANOSLEEP_AVAILABLE=1)
endif ()

iio_option(ENABLE_IPV6 "Define if you want to enable IPv6 support" ON "POSIX")
if (ENABLE_IPV6)
    if (WIN32)
        set(HAVE_IPV6 ON)
    else ()
        check_symbol_exists(in6addr_any "netinet/in.h" HAVE_IPV6)
    endif ()
    if (NOT HAVE_IPV6)
        message(SEND_ERROR "IPv6 is not available in your system.")
    endif ()
endif ()

iio_option(WITH_USB_BACKEND "Enable the libusb backend" ON "POSIX")
if (WITH_USB_BACKEND)
    find_package(PkgConfig)
    if (PkgConfig_FOUND)
        pkg_check_modules(LIBUSB libusb-1.0)
    endif ()
    if (LIBUSB_LINK_LIBRARIES AND LIBUSB_INCLUDE_DIRS)
        set(LIBUSB_LIBRARIES ${LIBUSB_LINK_LIBRARIES})
        set(LIBUSB_INCLUDE_DIR ${LIBUSB_INCLUDE_DIRS})
    else ()
        #Handle FreeBSD libusb and Linux libusb-1.0 libraries
        find_library(LIBUSB_LIBRARIES NAMES usb-1.0 usb)
        find_path(LIBUSB_INCLUDE_DIR libusb.h PATH_SUFFIXES libusb-1.0)
    endif ()
    if (NOT LIBUSB_LIBRARIES OR NOT LIBUSB_INCLUDE_DIR)
        message(
            SEND_ERROR
                "Unable to find libusb-1.0 dependency.\n"
                "If you want to disable the USB backend, set WITH_USB_BACKEND=OFF."
        )
    else ()
        list(APPEND LIBIIO_SCAN_BACKENDS usb)
        set(IIOD_CLIENT 1)
        set(NEED_LIBXML2 1)

        if (WITH_MODULES)
            iio_option(
                WITH_USB_BACKEND_DYNAMIC
                "Build USB backend as a module instead of built-in" ON "POSIX")
        else ()
            set(WITH_USB_BACKEND_DYNAMIC OFF)
        endif ()
        if (WITH_USB_BACKEND_DYNAMIC)
            add_library(iio-usb SHARED usb.c)
            target_link_libraries(iio-usb PRIVATE iio ${LIBUSB_LIBRARIES})
            target_include_directories(iio-usb PRIVATE ${LIBUSB_INCLUDE_DIR})
            set_target_properties(iio-usb PROPERTIES PREFIX lib)
        else ()
            target_include_directories(iio PRIVATE ${LIBUSB_INCLUDE_DIR})
            target_sources(iio PRIVATE usb.c)
            target_link_libraries(iio PRIVATE ${LIBUSB_LIBRARIES})
        endif ()

        set(TEMP ${CMAKE_REQUIRED_LIBRARIES})
        set(TEMP1 ${CMAKE_REQUIRED_INCLUDES})
        list(APPEND CMAKE_REQUIRED_LIBRARIES ${LIBUSB_LIBRARIES})
        list(APPEND CMAKE_REQUIRED_INCLUDES ${LIBUSB_INCLUDE_DIR})
        check_symbol_exists(libusb_get_version libusb.h HAS_LIBUSB_GETVERSION)
        set(CMAKE_REQUIRED_LIBRARIES ${TEMP})
        set(CMAKE_REQUIRED_INCLUDES ${TEMP1})

        if (NOT HAS_LIBUSB_GETVERSION)
            message(SEND_ERROR "Libusb >= 1.0.10 is required.")
        endif ()
    endif ()
endif ()

iio_option(WITH_EMU_BACKEND "Enable the emulation backend" OFF "POSIX")

# make sure all check_symbol_exists are before this point, otherwise they fail
# on some versions of compilers
option(COMPILE_WARNING_AS_ERROR "Make all warnings into errors" OFF)
if (MSVC)
    # why can't different CIs use the same flags?
    # Travis CI      : CI=True & TRAVIS=True
    # Appveyor       : CI=True & APPVEYOR=True
    # Azure Pipelines: TF_BUILD=True
    if (COMPILE_WARNING_AS_ERROR)
        message(STATUS "Setting -Werror")
        target_compile_options(iio PUBLIC /WX)
    endif ()
elseif (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    option(WITH_GCOV "Build with gcov profiling flags" OFF)
    if (WITH_GCOV)
        enable_coverage(iio)
    endif ()
    if (COMPILE_WARNING_AS_ERROR)
        message(STATUS "Setting -Werror")
        target_compile_options(iio PUBLIC -Werror)
    endif ()
else ()
    message(STATUS "Unknown compiler ${CMAKE_C_COMPILER_ID}")
    message(STATUS "GCC ${CMAKE_COMPILER_IS_GNUCC}")
endif ()

option(WITH_LIBTINYIIOD "Build libtinyiiod" OFF)

if (WITH_LIBTINYIIOD)
    set(WITH_EXTERNAL_BACKEND 1)
else ()
    set(WITH_EXTERNAL_BACKEND 0)
endif ()

if (WITH_IIOD_EMU AND NOT WITH_EMU_BACKEND)
    message(STATUS "iiod-emu enabled, but the emulation backend is not: "
                   "set WITH_EMU_BACKEND=ON to be able to run it")
endif ()

if (${CMAKE_SYSTEM_NAME} MATCHES "Linux")
    iio_option(WITH_IIOD "Build the IIO Daemon" ON "POSIX")
    iio_option(WITH_LOCAL_BACKEND "Enable the local backend" ON "POSIX")
endif ()

set(DOXYGEN_INPUT "${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/include/iio")
set(DOXYGEN_STRIP_FROM_PATH "${CMAKE_SOURCE_DIR}")

if (CPP_BINDINGS)
    set(DOXYGEN_ENABLED_SECTIONS CPP_BINDINGS)
    set(DOXYGEN_INPUT "${DOXYGEN_INPUT} ${CMAKE_SOURCE_DIR}/bindings/cpp/")
    set(DOXYGEN_STRIP_FROM_PATH "${CMAKE_SOURCE_DIR}/bindings/cpp/")
    if (CPP_EXAMPLES)
        set(DOXYGEN_CPP_EXAMPLE_PATH
            "${CMAKE_SOURCE_DIR}/bindings/cpp/examples")
    endif ()
endif ()

# Get the GIT hash of the latest commit
include(FindGit OPTIONAL)
if (GIT_FOUND)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --show-toplevel
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE LIBIIO_GIT_REPO
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)

    if ("${LIBIIO_GIT_REPO}" STREQUAL "${CMAKE_CURRENT_SOURCE_DIR}")
        execute_process(
            COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
            OUTPUT_VARIABLE LIBIIO_VERSION_GIT
            OUTPUT_STRIP_TRAILING_WHITESPACE)
    endif ()
endif ()

if (NOT LIBIIO_VERSION_GIT)
    set(LIBIIO_VERSION_GIT v${VERSION})
endif ()

set(LIBIIO_VERSION ${VERSION}.g${LIBIIO_VERSION_GIT})
file(WRITE ${CMAKE_BINARY_DIR}/.version ${LIBIIO_VERSION})

if (WITH_LOCAL_BACKEND)
    target_sources(iio PRIVATE local.c)

    # Link with librt if present
    find_library(LIBRT_LIBRARIES rt)
    if (LIBRT_LIBRARIES)
        target_link_libraries(iio PRIVATE ${LIBRT_LIBRARIES})
    endif ()

    iio_option(WITH_LOCAL_CONFIG
               "Read local context attributes from /etc/libiio.ini" ON "POSIX")
    if (WITH_LOCAL_CONFIG)
        target_sources(iio PRIVATE deps/libini/libini.c)

        # deps/libini declares its entry points with visibility("default"),
        # which overrides -fvisibility=hidden, so they would be exported from
        # libiio under generic names such as ini_open. libini already has a
        # libini_STATIC flag for this case, but only tests it on Windows;
        # define it here so that a subrepo pull which also honours it on GCC
        # fixes this at the source with no further change. Until then the
        # version script in libiio.map keeps them local; see below.
        target_compile_definitions(iio PRIVATE libini_STATIC)
    endif ()

    iio_option(
        WITH_HWMON
        "Add compatibility with the hardware monitoring (hwmon) subsystem" ON
        "POSIX")

    iio_option(WITH_LOCAL_DMABUF_API "Add support for the DMABUF API" ON
               "POSIX")
    if (WITH_LOCAL_DMABUF_API)
        target_sources(iio PRIVATE local-dmabuf.c)
    endif ()

    iio_option(
        WITH_LOCAL_MMAP_API
        "Use the mmap API provided in Analog Devices' kernel (not upstream)" ON
        "POSIX")
    if (WITH_LOCAL_MMAP_API)
        target_sources(iio PRIVATE local-mmap.c)

        find_library(LIBATOMIC_LIBRARIES atomic)
        if (NOT LIBATOMIC_LIBRARIES)
            # Workaround for some distributions, where the libatomic.so is
            # hidden inside /usr/lib/gcc/, where CMake won't search.
            # Point CMake to the .so.1 instead.

            set(OLD_LIBRARY_SUFFIXES ${CMAKE_FIND_LIBRARY_SUFFIXES})
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".so.1")
            find_library(LIBATOMIC_LIBRARIES atomic)
            set(CMAKE_FIND_LIBRARY_SUFFIXES ${OLD_LIBRARY_SUFFIXES})
        endif ()

        if (LIBATOMIC_LIBRARIES)
            target_link_libraries(iio PRIVATE ${LIBATOMIC_LIBRARIES})
        else ()
            target_compile_options(iio PRIVATE -pthread)
        endif ()
    endif ()

    list(APPEND LIBIIO_SCAN_BACKENDS local)
endif ()

iio_option(WITH_SERIAL_BACKEND "Enable the serial backend" ON "POSIX")
if (WITH_SERIAL_BACKEND)
    find_library(LIBSERIALPORT_LIBRARIES serialport)
    find_path(LIBSERIALPORT_INCLUDE_DIR libserialport.h)
    if (NOT LIBSERIALPORT_LIBRARIES OR NOT LIBSERIALPORT_INCLUDE_DIR)
        message(
            WARNING "libserialport not found, serial backend will be disabled.")
        message(
            STATUS "To enable serial backend support, install libserialport:")
        if (${CMAKE_SYSTEM_NAME} MATCHES "Linux")
            # Detect Linux distribution
            if (EXISTS "/etc/os-release")
                file(STRINGS "/etc/os-release" OS_RELEASE)
                string(REGEX MATCH "ID=([a-z]+)" DISTRO_ID "${OS_RELEASE}")
                if (DISTRO_ID)
                    string(REGEX REPLACE "ID=" "" DISTRO "${DISTRO_ID}")
                    if (DISTRO MATCHES "ubuntu|debian")
                        message(
                            STATUS
                                "  Ubuntu/Debian: sudo apt-get install libserialport-dev"
                        )
                    elseif (DISTRO MATCHES "fedora|rhel|centos")
                        message(
                            STATUS
                                "  Fedora/RHEL/CentOS: sudo dnf install libserialport-devel"
                        )
                    elseif (DISTRO MATCHES "arch|manjaro")
                        message(
                            STATUS "  Arch Linux: sudo pacman -S libserialport")
                    elseif (DISTRO MATCHES "opensuse|suse")
                        message(
                            STATUS
                                "  openSUSE: sudo zypper install libserialport-devel"
                        )
                    elseif (DISTRO MATCHES "alpine")
                        message(STATUS "  Alpine: apk add libserialport-dev")
                    else ()
                        message(
                            STATUS
                                "  Package name varies by distribution (typically libserialport-dev or libserialport-devel)"
                        )
                    endif ()
                else ()
                    message(
                        STATUS
                            "  Package name varies by distribution (typically libserialport-dev or libserialport-devel)"
                    )
                endif ()
            else ()
                message(
                    STATUS
                        "  Package name varies by distribution (typically libserialport-dev or libserialport-devel)"
                )
            endif ()
        elseif (${CMAKE_SYSTEM_NAME} MATCHES "Darwin")
            message(STATUS "  macOS: brew install libserialport")
        elseif (${CMAKE_SYSTEM_NAME} MATCHES "FreeBSD")
            message(STATUS "  FreeBSD: pkg install libserialport")
        elseif (WIN32)
            message(
                STATUS
                    "  Windows: See README_BUILD.md for dependency build instructions"
            )
        else ()
            message(
                STATUS "  See README_BUILD.md for installation instructions")
        endif ()
        set(WITH_SERIAL_BACKEND OFF)
    else ()
        file(STRINGS ${LIBSERIALPORT_INCLUDE_DIR}/libserialport.h
             LIBSERIALPORT_VERSION_STR REGEX "SP_PACKAGE_VERSION_STRING")
        string(REGEX REPLACE "#define SP_PACKAGE_VERSION_STRING \"(.*)\"" "\\1"
                             LIBSERIALPORT_VERSION ${LIBSERIALPORT_VERSION_STR})
        if ("${LIBSERIALPORT_VERSION}" VERSION_LESS 0.1.1)
            message(
                SEND_ERROR
                    "The installed version of libserialport is too old. The minimum version supported is 0.1.1."
            )
        endif ()
    endif ()
endif ()

if (WITH_SERIAL_BACKEND)
    set(IIOD_CLIENT 1)
    set(NEED_LIBXML2 1)

    if (WITH_MODULES)
        iio_option(
            WITH_SERIAL_BACKEND_DYNAMIC
            "Build serial backend as a module instead of built-in" ON "POSIX")
    else ()
        set(WITH_SERIAL_BACKEND_DYNAMIC OFF)
    endif ()
    if (WITH_SERIAL_BACKEND_DYNAMIC)
        add_library(iio-serial SHARED serial.c)
        target_link_libraries(iio-serial PRIVATE iio ${LIBSERIALPORT_LIBRARIES})
        target_include_directories(iio-serial
                                   PRIVATE ${LIBSERIALPORT_INCLUDE_DIR})
        set_target_properties(iio-serial PROPERTIES PREFIX lib)
    else ()
        target_sources(iio PRIVATE serial.c)
        target_link_libraries(iio PRIVATE ${LIBSERIALPORT_LIBRARIES})
        target_include_directories(iio PRIVATE ${LIBSERIALPORT_INCLUDE_DIR})
    endif ()
endif ()

iio_option(WITH_ZSTD "Support for ZSTD compressed metadata" ON "POSIX")
if (WITH_ZSTD
    OR (WITH_IIOD
        AND (WITH_USB_BACKEND
             OR WITH_NETWORK_BACKEND
             OR WITH_SERIAL_BACKEND
             OR WITH_AIO
            )
       ))
    find_library(LIBZSTD_LIBRARIES zstd)
    find_path(LIBZSTD_INCLUDE_DIR zstd.h)

    if (NOT LIBZSTD_LIBRARIES OR NOT LIBZSTD_INCLUDE_DIR)
        message(
            SEND_ERROR
                "Unable to find libzstd dependency.\n"
                "If you want to disable ZSTD compression support, set WITH_ZSTD=OFF."
        )
    endif ()

    target_link_libraries(iio PRIVATE ${LIBZSTD_LIBRARIES})
    target_include_directories(iio PRIVATE ${LIBZSTD_INCLUDE_DIR})
endif ()

if (WIN32 AND IIOD_CLIENT)
    target_link_libraries(iio PRIVATE ws2_32)
endif ()

iio_option(WITH_NETWORK_BACKEND "Enable the network backend" ON "POSIX")
if (WITH_NETWORK_BACKEND)
    if (WIN32)
        target_link_libraries(iio PRIVATE wsock32 iphlpapi ws2_32)
    endif ()

    if (${CMAKE_SYSTEM_NAME} MATCHES "Linux")
        include(CheckCSourceCompiles)

        check_c_source_compiles(
            "#include <sys/eventfd.h>\nint main(void) { return eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK); }"
            WITH_NETWORK_EVENTFD)
        if (NOT WITH_NETWORK_EVENTFD)
            check_c_source_compiles(
                "#define _GNU_SOURCE=1\n#include <unistd.h>\n#include <fcntl.h>\nint main(void) { int fd[2]; return pipe2(fd, O_CLOEXEC | O_NONBLOCK); }"
                HAS_PIPE2)
        endif ()

    endif ()

    if (WITH_MODULES)
        iio_option(
            WITH_NETWORK_BACKEND_DYNAMIC
            "Build network backend as a module instead of built-in" ON "POSIX")
    else ()
        set(WITH_NETWORK_BACKEND_DYNAMIC OFF)
    endif ()

    if (WITH_NETWORK_BACKEND_DYNAMIC)
        add_library(iio-ip SHARED network.c)
        target_link_libraries(iio-ip PRIVATE iio)
        set_target_properties(iio-ip PROPERTIES PREFIX lib)
        set(IIO_NETWORK_LIB iio-ip)
    else ()
        target_sources(iio PRIVATE network.c)
        set(IIO_NETWORK_LIB iio)
    endif ()
    if (HAS_PIPE2)
        # Needed for pipe2() in network-unix.c. Applied to both the core
        # library and the network library (which may be a separate module).
        target_compile_definitions(iio PRIVATE _GNU_SOURCE=1)
        if (NOT IIO_NETWORK_LIB STREQUAL "iio")
            target_compile_definitions(${IIO_NETWORK_LIB} PRIVATE _GNU_SOURCE=1)
        endif ()
    endif ()
    if (WIN32)
        target_sources(${IIO_NETWORK_LIB} PRIVATE network-windows.c)
    else ()
        target_sources(${IIO_NETWORK_LIB} PRIVATE network-unix.c)
    endif ()

    iio_option(HAVE_DNS_SD "Enable DNS-SD (ZeroConf) support" ON "POSIX")
    if (NOT HAVE_DNS_SD)

    elseif (${CMAKE_SYSTEM_NAME} MATCHES "Darwin")
        find_library(CORE_SERVICES CoreServices)

        target_sources(${IIO_NETWORK_LIB} PRIVATE dns_sd.c dns_sd_bonjour.c)
        target_link_libraries(${IIO_NETWORK_LIB} PRIVATE ${CORE_SERVICES})
        set(HAVE_BONJOUR ON)
    elseif (WIN32)
        if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
            set_source_files_properties(
                dns_sd_windows.c PROPERTIES COMPILE_FLAGS
                                            "-Wno-unused-function")
        endif ()

        target_sources(${IIO_NETWORK_LIB} PRIVATE dns_sd.c dns_sd_windows.c)

    else ()
        find_library(AVAHI_CLIENT_LIBRARIES avahi-client)
        find_library(AVAHI_COMMON_LIBRARIES avahi-common)
        if (NOT AVAHI_CLIENT_LIBRARIES OR NOT AVAHI_COMMON_LIBRARIES)
            message(
                SEND_ERROR
                    "Unable to find libavahi-common / libavahi-client dependencies.\n"
                    "If you want to disable DNS-SD (ZeroConf) support, set HAVE_DNS_SD=OFF."
            )
        endif ()

        target_sources(${IIO_NETWORK_LIB} PRIVATE dns_sd.c dns_sd_avahi.c)
        target_link_libraries(
            ${IIO_NETWORK_LIB} PRIVATE ${AVAHI_COMMON_LIBRARIES}
                                       ${AVAHI_CLIENT_LIBRARIES})
        set(HAVE_AVAHI ON)
    endif ()

    if (HAVE_DNS_SD)
        list(APPEND LIBIIO_SCAN_BACKENDS ip)
    endif ()

    set(IIOD_CLIENT 1)
    set(NEED_LIBXML2 1)
else ()
    set(HAVE_DNS_SD OFF)
endif ()

iio_option(
    WITH_DAQIRI_BACKEND
    "Build the DAQIRI backend module (requires DAQIRI, C++17, CUDA toolkit)"
    OFF "POSIX")

# DAQIRI-free framing helpers of UDP sample mode (datagram checks and
# sequence tracker, block assembler, Ethernet/IPv4/UDP parser). Only libc and
# libiio's headers: shared by the daqiri module and by its unit tests, which
# link neither DAQIRI nor libiio.
if (WITH_DAQIRI_BACKEND OR (WITH_TESTS AND NOT WIN32))
    add_library(iio_daqiri_framing OBJECT daqiri-udp-stream.c daqiri-asm.c
                                          daqiri-l2.c)
    target_include_directories(
        iio_daqiri_framing PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
                                  ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(iio_daqiri_framing PRIVATE iio_common_config)
    set_target_properties(
        iio_daqiri_framing
        PROPERTIES POSITION_INDEPENDENT_CODE ON
                   C_STANDARD 99
                   C_STANDARD_REQUIRED ON
                   C_EXTENSIONS OFF
                   C_VISIBILITY_PRESET hidden)
endif ()

if (WITH_DAQIRI_BACKEND)
    if (NOT ${CMAKE_SYSTEM_NAME} MATCHES "Linux"
        OR NOT BUILD_SHARED_LIBS
        OR NOT WITH_MODULES)
        message(
            FATAL_ERROR
                "The DAQIRI backend is a Linux-only module: it needs BUILD_SHARED_LIBS=ON and WITH_MODULES=ON."
        )
    endif ()

    enable_language(CXX)
    find_package(daqiri CONFIG REQUIRED)
    find_package(CUDAToolkit REQUIRED)
    find_package(Threads REQUIRED)

    add_library(
        iio-daqiri SHARED daqiri.c daqiri-mgmt.c daqiri-udp.c daqiri-engine.cpp
                          $<TARGET_OBJECTS:iio_daqiri_framing>)
    target_compile_features(iio-daqiri PRIVATE cxx_std_17)
    target_link_libraries(iio-daqiri PRIVATE iio daqiri::daqiri CUDA::cudart
                                             Threads::Threads ${CMAKE_DL_LIBS})
    # C11 for <stdatomic.h> in daqiri-udp.c
    set_target_properties(
        iio-daqiri
        PROPERTIES PREFIX lib
                   C_STANDARD 11
                   C_STANDARD_REQUIRED ON
                   C_VISIBILITY_PRESET hidden
                   CXX_VISIBILITY_PRESET hidden)

    set(IIOD_CLIENT 1)
    set(NEED_LIBXML2 1)
endif ()

iio_option(WITH_XML_BACKEND "Enable the XML backend" ON "POSIX")
if (WITH_XML_BACKEND OR WITH_EMU_BACKEND)
    # Since libxml2-2.9.2, libxml2 provides its own LibXml2-config.cmake, with all
    # variables correctly set.
    # So, try first to find the CMake module provided by libxml2 package, then fallback
    # on the CMake's FindLibXml2.cmake module (which can lack some definition, especially
    # in static build case).
    find_package(LibXml2 QUIET NO_MODULE NO_SYSTEM_ENVIRONMENT_PATH)
    if (DEFINED LIBXML2_VERSION_STRING)
        set(LIBXML2_FOUND ON)
        set(LIBXML2_INCLUDE_DIR ${LIBXML2_INCLUDE_DIRS})
    else ()
        include(FindLibXml2)
    endif ()

    if (NOT LIBXML2_FOUND)
        message(
            SEND_ERROR
                "Unable to find libxml2 dependency.\n"
                "If you want to disable the XML and EMU backends, set WITH_XML_BACKEND=OFF and WITH_EMU_BACKEND=OFF."
        )
    endif ()
endif ()

if (WITH_XML_BACKEND)
    target_sources(iio PRIVATE xml.c)
    target_include_directories(iio PRIVATE ${LIBXML2_INCLUDE_DIR})
    target_link_libraries(iio PRIVATE ${LIBXML2_LIBRARIES})
elseif (NEED_LIBXML2)
    message(
        SEND_ERROR
            "Enabled backends require the XML backend to be enabled as well.\n"
            "If you want to enable the XML backend, set WITH_XML_BACKEND=ON.")
endif ()

if (WITH_EMU_BACKEND)
    if (WITH_MODULES)
        iio_option(WITH_EMU_BACKEND_DYNAMIC "Build EMU backend as a module" ON
                   "POSIX")
    else ()
        set(WITH_EMU_BACKEND_DYNAMIC OFF)
    endif ()

    if (WITH_EMU_BACKEND_DYNAMIC)
        add_library(iio-emu SHARED emu.c)
        target_link_libraries(iio-emu PRIVATE iio ${LIBXML2_LIBRARIES})
        target_include_directories(iio-emu PRIVATE ${LIBXML2_INCLUDE_DIR})
        set_target_properties(iio-emu PROPERTIES PREFIX lib)
    else ()
        target_sources(iio PRIVATE emu.c)
        target_include_directories(iio PRIVATE ${LIBXML2_INCLUDE_DIR})
        target_link_libraries(iio PRIVATE ${LIBXML2_LIBRARIES})
    endif ()
endif ()

if (WITH_LIBTINYIIOD)
    target_sources(iio PRIVATE lock-dummy.c)
elseif (WIN32)
    target_sources(iio PRIVATE lock-windows.c)
else ()
    if (NOT ANDROID)
        find_library(PTHREAD_LIBRARIES pthread)

        if (NOT PTHREAD_LIBRARIES)
            message(SEND_ERROR "Unable to find pthread dependency.")
        endif ()

        target_link_libraries(iio PRIVATE ${PTHREAD_LIBRARIES})

        check_pthread_set_name(HAS_PTHREAD_SETNAME_NP)
        if (HAS_PTHREAD_SETNAME_NP AND ${CMAKE_SYSTEM_NAME} MATCHES "Linux")
            set_source_files_properties(lock.c PROPERTIES COMPILE_FLAGS
                                                          -D_GNU_SOURCE)
        endif ()
    endif ()

    target_sources(iio PRIVATE lock.c)
endif ()

if (WITH_LIBTINYIIOD)
    set(NO_THREADS 1)
else ()
    set(NO_THREADS 0)
endif ()

if (IIOD_CLIENT
    OR WITH_IIOD
    OR WITH_LIBTINYIIOD
    OR WITH_IIOD_EMU)
    add_library(iiod-responder STATIC iiod-responder.c)
    target_include_directories(iiod-responder PRIVATE include
                                                      ${CMAKE_BINARY_DIR})
    set_target_properties(iiod-responder PROPERTIES POSITION_INDEPENDENT_CODE
                                                    ON)

    # Link against exported symbols of Libiio and not the
    # DLL-exported symbols
    target_compile_definitions(iiod-responder PRIVATE LIBIIO_STATIC)

    # Use the same compile options as Libiio
    target_compile_options(
        iiod-responder PUBLIC $<TARGET_PROPERTY:iio,INTERFACE_COMPILE_OPTIONS>)

    if (WITH_GCOV)
        enable_coverage(iiod-responder)
    endif ()
endif ()

if (IIOD_CLIENT)
    target_sources(iio PRIVATE iiod-client.c)
    target_link_libraries(iio PRIVATE iiod-responder)
endif ()

macro (toggle_iio_feature opt str)
    if (${opt})
        list(APPEND IIO_FEATURES_ON ${str})
    else ()
        list(APPEND IIO_FEATURES_OFF ${str})
    endif ()
endmacro ()

macro (toggle_iio_features_for_lists option_list feature_list)
    list(LENGTH ${option_list} OPT_LENGTH)
    if (OPT_LENGTH GREATER 0)
        math(EXPR LEN "${OPT_LENGTH} - 1")

        foreach (idx RANGE ${LEN})
            list(GET ${option_list} ${idx} OPT)
            list(GET ${feature_list} ${idx} FEAT)

            toggle_iio_feature("${OPT}" "${FEAT}")
        endforeach ()
    endif ()
endmacro ()

if (WITH_UTILS)
    add_subdirectory(utils)
endif ()
if (WITH_IIOD_EMU)
    add_subdirectory(iiod-emu)
endif ()
if (WITH_EXAMPLES)
    add_subdirectory(examples)
endif ()
if (WITH_IIOD)
    if (NOT PTHREAD_LIBRARIES)
        message(SEND_ERROR "IIOD requires pthread support.\n"
                           "If you want to disable IIOD, set WITH_IIOD=OFF.")
    endif ()

    add_subdirectory(iiod)
endif ()

if (WITH_LIBTINYIIOD OR WITH_IIOD_EMU)
    add_subdirectory(tinyiiod)
endif ()

if (WITH_LIBTINYIIOD AND ${CMAKE_SYSTEM_NAME} MATCHES "Linux")
    add_subdirectory(examples/tinyiiod-linux)
endif ()

if (((WITH_IIOD AND WITH_AIO) OR IIOD_CLIENT) AND NOT WITH_ZSTD)
    message(SEND_ERROR "Sorry, IIOD async. API requires ZSTD support.\n"
                       "Set WITH_ZSTD=ON to enable it.")
endif ()

if (WIN32)
    set(LIBIIO_ORIGINAL_FILENAME libiio.dll)
    set(LIBIIO_RC ${CMAKE_CURRENT_BINARY_DIR}/properties.rc)
    configure_file(properties.rc.cmakein ${LIBIIO_RC} @ONLY)
endif ()

set(CMAKE_HTML_DEST_DIR "${CMAKE_CURRENT_BINARY_DIR}/html/v${VERSION}")

option(CPP_BINDINGS "Install C++ bindings" OFF)
iio_option(CSHARP_BINDINGS "Install C# bindings" OFF "POSIX")
add_subdirectory(bindings)

option(WITH_MAN "Generate on-line reference manuals (man pages)" OFF)
add_subdirectory(man)

# Testing
option(WITH_TESTS "Enabling unit testing" OFF)
option(TESTS_DEBUG "Enable test debugging" OFF)
if (WITH_TESTS)
    include(CTest)
    enable_testing()
    add_subdirectory(tests)
    if (WITH_GCOV)
        if (NOT ${CMAKE_SYSTEM_NAME} MATCHES "Linux")
            message(FATAL_ERROR "Coverage only supported on Linux")
        endif ()
        # Verify that lcov is installed
        find_program(LCOV_PATH lcov)
        if (NOT LCOV_PATH)
            message(FATAL_ERROR "lcov not found! Aborting...")
        endif ()

        # Add custom target to run tests with coverage
        add_custom_target(
            coverage
            COMMAND ${CMAKE_CTEST_COMMAND} --progress && lcov -c -d
                    ${CMAKE_BINARY_DIR} -o main_coverage.info
            COMMAND lcov --remove main_coverage.info 'deps/*'
                    '/usr/include/libusb-1.0' -o main_coverage.filtered.info
            COMMAND genhtml main_coverage.filtered.info -o coverage
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

        message(STATUS "Coverage flags enabled")
    endif ()

endif ()

include(cmake/Install.cmake)

# Add uninstall target
if (NOT TARGET uninstall)
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/cmake_uninstall.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/cmake_uninstall.cmake" IMMEDIATE @ONLY)

    add_custom_target(
        uninstall COMMAND ${CMAKE_COMMAND} -P
                          ${CMAKE_CURRENT_BINARY_DIR}/cmake_uninstall.cmake)
endif ()

option(LICENSE_CHECK "Print out licenses of files used in binaries" OFF)

string(REPLACE ";" "," LIBIIO_SCAN_BACKENDS "${LIBIIO_SCAN_BACKENDS}")

configure_file(iio-config.h.cmakein ${CMAKE_CURRENT_BINARY_DIR}/iio-config.h
               @ONLY)

toggle_iio_feature("${LIBIIO_COMPAT}" compat)
toggle_iio_feature("${WITH_XML_BACKEND}" xml)
toggle_iio_feature("${WITH_EMU_BACKEND}" emu)
toggle_iio_feature("${WITH_ZSTD}" zstd)
toggle_iio_feature("${WITH_NETWORK_BACKEND}" network)
toggle_iio_feature("${HAVE_DNS_SD}" dns-sd)
toggle_iio_feature("${HAVE_AVAHI}" avahi)
toggle_iio_feature("${HAVE_BONJOUR}" bonjour)
toggle_iio_feature("${ENABLE_IPV6}" ipv6)
toggle_iio_feature("${WITH_SERIAL_BACKEND}" serial)
toggle_iio_feature("${WITH_LOCAL_BACKEND}" local)
toggle_iio_feature("${WITH_LOCAL_DMABUF_API}" local-dmabuf)
toggle_iio_feature("${WITH_LOCAL_MMAP_API}" local-mmap)
toggle_iio_feature("${WITH_HWMON}" hwmon)
toggle_iio_feature("${WITH_USB_BACKEND}" usb)
toggle_iio_feature("${WITH_UTILS}" utils)
toggle_iio_feature("${WITH_IIOD_EMU}" iiod-emu)
toggle_iio_feature("${WITH_EXAMPLES}" examples)
toggle_iio_feature("${WITH_LIBTINYIIOD}" libtinyiiod)
toggle_iio_feature("${WITH_IIOD}" iiod)
toggle_iio_feature("${WITH_MODULES}" modules)
toggle_iio_feature("${WITH_USB_BACKEND_DYNAMIC}" usb-dynamic)
toggle_iio_feature("${WITH_NETWORK_BACKEND_DYNAMIC}" network-dynamic)
toggle_iio_feature("${WITH_SERIAL_BACKEND_DYNAMIC}" serial-dynamic)
toggle_iio_feature("${WITH_EMU_BACKEND_DYNAMIC}" emu-dynamic)
toggle_iio_feature("${WITH_DAQIRI_BACKEND}" daqiri)
toggle_iio_feature("${INSTALL_UDEV_RULE}" udev-rule)
toggle_iio_feature("${INSTALL_IIOD_HOTPLUG_RULE}" iiod-hotplug-rule)
toggle_iio_feature("${BUILD_SHARED_LIBS}" shared-libs)
toggle_iio_feature("${WITH_LOCAL_CONFIG}" local-config)
toggle_iio_feature("${OSX_FRAMEWORK}" osx-framework)
toggle_iio_feature("${COMPILE_WARNING_AS_ERROR}" -Werror)
toggle_iio_feature("${WITH_TESTS}" tests)
toggle_iio_feature("${TESTS_DEBUG}" tests-debug)
toggle_iio_feature("${WITH_GCOV}" gcov)
#add iiod settings
toggle_iio_features_for_lists(IIOD_OPTIONS IIOD_FEATURES)
#add man page settings
toggle_iio_features_for_lists(IIOM_OPTIONS IIOM_FEATURES)
#add binding settings
toggle_iio_features_for_lists(IIOB_OPTIONS IIOB_FEATURES)
list(APPEND IIO_FEATURES_ON ${IIOB_FEATURES_ON})
list(APPEND IIO_FEATURES_OFF ${IIOB_FEATURES_OFF})
toggle_iio_feature("${LICENSE_CHECK}" license_check)

# prepare features lists and print them
string(REPLACE ";" " " IIO_FEATURES_ON "${IIO_FEATURES_ON}")
string(REPLACE ";" " " IIO_FEATURES_OFF "${IIO_FEATURES_OFF}")

message(STATUS "Features enabled : ${IIO_FEATURES_ON}")
message(STATUS "Features disabled: ${IIO_FEATURES_OFF}")
message(
    STATUS
        "Install Path set to '${CMAKE_INSTALL_PREFIX}\', modify with -DCMAKE_INSTALL_PREFIX=/path"
)
message(STATUS "LOG_LEVEL set to \"${LOG_LEVEL}\"")

if (LICENSE_CHECK)
    # Call it from the top-level source directory after all add_subdirectory calls
    include(cmake/Utilities.cmake)
    spdx_check_all_targets(${CMAKE_SOURCE_DIR})
endif ()
