include(CheckIncludeFiles)
include(ProcessorCount)
include(Utils)

set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

# Generate compile_commands.json file for IDEs code completion support
set(CMAKE_EXPORT_COMPILE_COMMANDS 1)

processorcount(VALKEY_PROCESSOR_COUNT)
message(STATUS "Processor count: ${VALKEY_PROCESSOR_COUNT}")

# Installed executables will have this permissions
set(VALKEY_EXE_PERMISSIONS
    OWNER_EXECUTE
    OWNER_WRITE
    OWNER_READ
    GROUP_EXECUTE
    GROUP_READ
    WORLD_EXECUTE
    WORLD_READ)

set(VALKEY_SERVER_CFLAGS "")
set(VALKEY_SERVER_LDFLAGS "")

# ----------------------------------------------------
# Helper functions & macros
# ----------------------------------------------------
macro (add_valkey_server_compiler_options value)
    set(VALKEY_SERVER_CFLAGS "${VALKEY_SERVER_CFLAGS} ${value}")
endmacro ()

macro (add_valkey_server_linker_option value)
    list(APPEND VALKEY_SERVER_LDFLAGS ${value})
endmacro ()

macro (get_valkey_server_linker_option return_value)
    list(JOIN VALKEY_SERVER_LDFLAGS " " ${value} ${return_value})
endmacro ()

set(IS_FREEBSD 0)
if (CMAKE_SYSTEM_NAME MATCHES "^.*BSD$|DragonFly")
    message(STATUS "Building for FreeBSD compatible system")
    set(IS_FREEBSD 1)
    include_directories("/usr/local/include")
    add_valkey_server_compiler_options("-DUSE_BACKTRACE")
endif ()

# Helper function for creating symbolic link so that: link -> source
macro (valkey_create_symlink source link)
  add_custom_command(
    TARGET ${source} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E create_symlink
            "$<TARGET_FILE_NAME:${source}>"
            "$<TARGET_FILE_DIR:${source}>/${link}"
    VERBATIM
  )
endmacro ()

# Install a binary
macro (valkey_install_bin target)
    # Install cli tool and create a redis symbolic link
    install(
        TARGETS ${target}
        DESTINATION ${CMAKE_INSTALL_BINDIR}
        PERMISSIONS ${VALKEY_EXE_PERMISSIONS}
        COMPONENT "valkey")
endmacro ()

# Helper function that defines, builds and installs `target` In addition, it creates a symbolic link between the target
# and `link_name`
macro (valkey_build_and_install_bin target sources ld_flags libs link_name)
    add_executable(${target} ${sources})

    if (USE_JEMALLOC
        OR USE_TCMALLOC
        OR USE_TCMALLOC_MINIMAL)
        # Using custom allocator
        target_link_libraries(${target} PRIVATE ${ALLOCATOR_LIB})
    endif ()

    # Place this line last to ensure that ${ld_flags} is placed last on the linker line
    target_link_libraries(${target} PRIVATE ${libs} ${ld_flags})
    target_link_libraries(${target} PRIVATE valkey::valkey)
    if (USE_TLS)
        # Add required libraries needed for TLS
        target_link_libraries(${target} PRIVATE OpenSSL::SSL valkey::valkey_tls)
    endif ()

    if (USE_RDMA)
        # Add required libraries needed for RDMA
        target_link_libraries(${target} PRIVATE valkey::valkey_rdma)
    endif ()

    if (IS_FREEBSD)
        target_link_libraries(${target} PRIVATE execinfo)
    endif ()

    # Enable all warnings + fail on warning
    target_compile_options(${target} PRIVATE -Werror -Wall)

    # Install cli tool and create a redis symbolic link
    valkey_install_bin(${target})
    valkey_create_symlink(${target} ${link_name})
endmacro ()

# Determine if we are building in Release or Debug mode
if (CMAKE_BUILD_TYPE MATCHES Debug OR CMAKE_BUILD_TYPE MATCHES DebugFull)
    set(VALKEY_DEBUG_BUILD 1)
    set(VALKEY_RELEASE_BUILD 0)
    message(STATUS "Building in debug mode")
else ()
    set(VALKEY_DEBUG_BUILD 0)
    set(VALKEY_RELEASE_BUILD 1)
    message(STATUS "Building in release mode")
endif ()

# ----------------------------------------------------
# Helper functions - end
# ----------------------------------------------------

# ----------------------------------------------------
# Build options (allocator, tls, rdma et al)
# ----------------------------------------------------

if (NOT BUILD_MALLOC)
    if (APPLE)
        set(BUILD_MALLOC "libc")
    elseif (UNIX)
        set(BUILD_MALLOC "jemalloc")
    endif ()
endif ()

# User may pass different allocator library. Using -DBUILD_MALLOC=<libname>, make sure it is a valid value
set(USE_SYSTEM_JEMALLOC_LIB 0)
if (BUILD_MALLOC)
    if ("${BUILD_MALLOC}" STREQUAL "jemalloc")
        set(MALLOC_LIB "jemalloc")
        set(ALLOCATOR_LIB "jemalloc")
        add_valkey_server_compiler_options("-DUSE_JEMALLOC")
        set(USE_JEMALLOC 1)
    elseif ("${BUILD_MALLOC}" STREQUAL "system-jemalloc")
        # The jemalloc installed on the system, built without the je_ prefix. JEMALLOC_NO_DEMANGLE keeps the je_*
        # names that jemalloc.h maps to the unprefixed functions, so the call sites stay unchanged.
        set(MALLOC_LIB "system-jemalloc")
        set(ALLOCATOR_LIB "jemalloc")
        add_valkey_server_compiler_options("-DUSE_JEMALLOC")
        add_valkey_server_compiler_options("-DJEMALLOC_NO_DEMANGLE")
        set(USE_JEMALLOC 1)
        set(USE_SYSTEM_JEMALLOC_LIB 1)
    elseif ("${BUILD_MALLOC}" STREQUAL "libc")
        set(MALLOC_LIB "libc")
    elseif ("${BUILD_MALLOC}" STREQUAL "tcmalloc")
        set(MALLOC_LIB "tcmalloc")
        valkey_pkg_config(libtcmalloc ALLOCATOR_LIB)

        add_valkey_server_compiler_options("-DUSE_TCMALLOC")
        set(USE_TCMALLOC 1)
    elseif ("${BUILD_MALLOC}" STREQUAL "tcmalloc_minimal")
        set(MALLOC_LIB "tcmalloc_minimal")
        valkey_pkg_config(libtcmalloc_minimal ALLOCATOR_LIB)

        add_valkey_server_compiler_options("-DUSE_TCMALLOC")
        set(USE_TCMALLOC_MINIMAL 1)
    else ()
        message(FATAL_ERROR "BUILD_MALLOC can be one of: jemalloc, system-jemalloc, libc, tcmalloc or tcmalloc_minimal")
    endif ()
endif ()

message(STATUS "Using ${MALLOC_LIB}")

# TLS support
if (BUILD_TLS)
    valkey_parse_build_option(${BUILD_TLS} USE_TLS)
    if (USE_TLS EQUAL 1)
        # Only search for OpenSSL if needed
        find_package(OpenSSL REQUIRED)
        message(STATUS "OpenSSL include dir: ${OPENSSL_INCLUDE_DIR}")
        message(STATUS "OpenSSL libraries: ${OPENSSL_LIBRARIES}")
        include_directories(${OPENSSL_INCLUDE_DIR})
    endif ()

    if (USE_TLS EQUAL 1)
        add_valkey_server_compiler_options("-DUSE_OPENSSL=1")
        add_valkey_server_compiler_options("-DBUILD_TLS_MODULE=0")
    else ()
        # Build TLS as a module RDMA can only be built as a module. So disable it
        message(WARNING "BUILD_TLS can be one of: [ON | OFF | 1 | 0], but '${BUILD_TLS}' was provided")
        message(STATUS "TLS support is disabled")
        set(USE_TLS 0)
    endif ()
else ()
    # By default, TLS is disabled
    message(STATUS "TLS is disabled")
    set(USE_TLS 0)
endif ()

if (BUILD_RDMA)
    set(BUILD_RDMA_MODULE 0)
    # RDMA support (Linux only)
    if (LINUX AND NOT APPLE)
        valkey_parse_build_option(${BUILD_RDMA} USE_RDMA)
        find_package(PkgConfig REQUIRED)
        # Locate librdmacm & libibverbs, fail if we can't find them
        valkey_pkg_config(librdmacm RDMACM_LIBS)
        valkey_pkg_config(libibverbs IBVERBS_LIBS)
        message(STATUS "${RDMACM_LIBS};${IBVERBS_LIBS}")
        list(APPEND RDMA_LIBS "${RDMACM_LIBS};${IBVERBS_LIBS}")

        if (USE_RDMA EQUAL 2) # Module
            message(STATUS "Building RDMA as module")
            add_valkey_server_compiler_options("-DUSE_RDMA=2")
            set(BUILD_RDMA_MODULE 2)
        elseif (USE_RDMA EQUAL 1) # Builtin
            message(STATUS "Building RDMA as builtin")
            add_valkey_server_compiler_options("-DUSE_RDMA=1")
            add_valkey_server_compiler_options("-DBUILD_RDMA_MODULE=0")
            list(APPEND SERVER_LIBS "${RDMA_LIBS}")
        endif ()
    else ()
        message(WARNING "RDMA is only supported on Linux platforms")
    endif ()
else ()
    # By default, RDMA is disabled
    message(STATUS "RDMA is disabled")
    set(USE_RDMA 0)
endif ()

# Systemd support (auto-detect by default, matching Make build behaviour)
# Pass -DUSE_SYSTEMD=no to disable, -DUSE_SYSTEMD=yes to require.
if (NOT "${USE_SYSTEMD}" STREQUAL "no")
    find_package(PkgConfig QUIET)
    if (PKG_CONFIG_FOUND)
        pkg_check_modules(LIBSYSTEMD libsystemd)
        if (LIBSYSTEMD_FOUND)
            add_valkey_server_compiler_options("-DHAVE_LIBSYSTEMD")
            list(APPEND SERVER_LIBS "${LIBSYSTEMD_LIBRARIES}")
            message(STATUS "Building with systemd support: ${LIBSYSTEMD_LIBRARIES}")
        elseif ("${USE_SYSTEMD}" STREQUAL "yes")
            message(FATAL_ERROR "USE_SYSTEMD=yes but libsystemd was not found")
        else ()
            message(STATUS "libsystemd not found, building without systemd support")
        endif ()
    elseif ("${USE_SYSTEMD}" STREQUAL "yes")
        message(FATAL_ERROR "USE_SYSTEMD=yes but pkg-config is not available")
    else ()
        message(STATUS "pkg-config not found, building without systemd support")
    endif ()
else ()
    message(STATUS "Systemd support disabled")
endif ()

set(BUILDING_ARM64 0)
set(BUILDING_ARM32 0)

if ("${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "arm64" OR "${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "aarch64")
    set(BUILDING_ARM64 1)
endif ()

if ("${CMAKE_SYSTEM_PROCESSOR}" STREQUAL "arm")
    set(BUILDING_ARM32 1)
endif ()

message(STATUS "Building on ${CMAKE_HOST_SYSTEM_NAME}")
if (BUILDING_ARM64)
    message(STATUS "Compiling valkey for ARM64")
    add_valkey_server_linker_option("-funwind-tables")
endif ()

if (APPLE)
    add_valkey_server_linker_option("-Wl,-export_dynamic")
    add_valkey_server_linker_option("-ldl")
elseif (UNIX)
    add_valkey_server_linker_option("-rdynamic")
    add_valkey_server_linker_option("-pthread")
    add_valkey_server_linker_option("-ldl")
    add_valkey_server_linker_option("-lm")
endif ()

if (VALKEY_DEBUG_BUILD)
    # Debug build, use enable "-fno-omit-frame-pointer"
    add_valkey_server_compiler_options("-fno-omit-frame-pointer")
endif ()

# Check for Atomic
check_include_files(stdatomic.h HAVE_C11_ATOMIC)
if (HAVE_C11_ATOMIC)
    add_valkey_server_compiler_options("-std=gnu11")
else ()
    add_valkey_server_compiler_options("-std=c99")
endif ()

# Sanitizer
if (BUILD_SANITIZER)
    # Common CFLAGS
    list(APPEND VALKEY_SANITIZER_CFLAGS "-fno-sanitize-recover=all")
    list(APPEND VALKEY_SANITIZER_CFLAGS "-fno-omit-frame-pointer")
    if ("${BUILD_SANITIZER}" STREQUAL "address")
        list(APPEND VALKEY_SANITIZER_CFLAGS "-fsanitize=address")
        list(APPEND VALKEY_SANITIZER_LDFLAGS "-fsanitize=address")
    elseif ("${BUILD_SANITIZER}" STREQUAL "thread")
        list(APPEND VALKEY_SANITIZER_CFLAGS "-fsanitize=thread")
        list(APPEND VALKEY_SANITIZER_LDFLAGS "-fsanitize=thread")
    elseif ("${BUILD_SANITIZER}" STREQUAL "undefined")
        list(APPEND VALKEY_SANITIZER_CFLAGS "-fsanitize=undefined")
        list(APPEND VALKEY_SANITIZER_LDFLAGS "-fsanitize=undefined")
    else ()
        message(FATAL_ERROR "Unknown sanitizer: ${BUILD_SANITIZER}")
    endif ()
endif ()

include_directories("${CMAKE_SOURCE_DIR}/deps/libvalkey/include")
include_directories("${CMAKE_SOURCE_DIR}/src/modules/lua")
include_directories("${CMAKE_SOURCE_DIR}/deps/linenoise")
include_directories("${CMAKE_SOURCE_DIR}/deps/hdr_histogram")
include_directories("${CMAKE_SOURCE_DIR}/deps/fpconv")
include_directories("${CMAKE_SOURCE_DIR}/deps/lz4")

string(TOLOWER "${BUILD_ZSTD}" BUILD_ZSTD_LOWER)
if (NOT "${BUILD_ZSTD_LOWER}" MATCHES "^(yes|no|on|off|1|0)$")
    message(FATAL_ERROR "BUILD_ZSTD can be one of: [yes | no | on | off | 1 | 0], but '${BUILD_ZSTD}' was provided")
endif ()

set(USE_ZSTD 0)
if (BUILD_ZSTD)
    unset(ZSTD_STATIC_LIBRARY CACHE)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(ZSTD REQUIRED libzstd>=1.4.7)
    find_library(
        ZSTD_STATIC_LIBRARY
        NAMES libzstd.a zstd_static.lib
        HINTS ${ZSTD_LIBRARY_DIRS})
    if (NOT ZSTD_STATIC_LIBRARY)
        message(FATAL_ERROR "BUILD_ZSTD=yes requires the static libzstd archive")
    endif ()
    message(STATUS "Zstandard support is enabled")
    set(USE_ZSTD 1)
    add_valkey_server_compiler_options("-DHAVE_ZSTD")
    add_library(valkey_zstd STATIC IMPORTED GLOBAL)
    set(ZSTD_PRIVATE_LIBRARIES "${ZSTD_STATIC_LIBRARIES}")
    list(REMOVE_ITEM ZSTD_PRIVATE_LIBRARIES zstd)
    set_target_properties(
        valkey_zstd
        PROPERTIES IMPORTED_LOCATION "${ZSTD_STATIC_LIBRARY}"
                   INTERFACE_COMPILE_OPTIONS "${ZSTD_STATIC_CFLAGS_OTHER}"
                   INTERFACE_INCLUDE_DIRECTORIES "${ZSTD_STATIC_INCLUDE_DIRS}"
                   INTERFACE_LINK_LIBRARIES "${ZSTD_PRIVATE_LIBRARIES}"
                   INTERFACE_LINK_OPTIONS "${ZSTD_STATIC_LDFLAGS_OTHER}")
else ()
    message(STATUS "Zstandard support is disabled")
endif ()

add_subdirectory("${CMAKE_SOURCE_DIR}/deps")

# Common compiler flags
add_valkey_server_compiler_options("-pedantic")

if (NOT BUILD_LUA)
    message(STATUS "Lua scripting engine is disabled")
endif()

# ----------------------------------------------------
# Build options (allocator, tls, rdma et al) - end
# ----------------------------------------------------

# -------------------------------------------------
# Code Generation section
# -------------------------------------------------
# Generated files go to <build>/generated, not src/, so builds leave the source
# tree unchanged.
set(VALKEY_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${VALKEY_GENERATED_DIR}")

# Targets that use release.h link valkey_release_header, which carries the
# include path and the release_header dependency. The sources use <release.h>,
# so a src/release.h left by the Makefile build is never picked up.
add_library(valkey_release_header INTERFACE)
target_include_directories(valkey_release_header INTERFACE "${VALKEY_GENERATED_DIR}")
# release.h includes "version.h", which lives in src/.
file(WRITE "${VALKEY_GENERATED_DIR}/version.h.in" "#include \"${CMAKE_SOURCE_DIR}/src/version.h\"\n")
configure_file("${VALKEY_GENERATED_DIR}/version.h.in" "${VALKEY_GENERATED_DIR}/version.h" COPYONLY)

find_program(PYTHON_EXE python3)
if (PYTHON_EXE)
    # Python based code generation
    message(STATUS "Found python3: ${PYTHON_EXE}")
    # Rule for generating commands.def file from json files
    message(STATUS "Adding target generate_commands_def")
    file(GLOB COMMAND_FILES_JSON "${CMAKE_SOURCE_DIR}/src/commands/*.json")
    add_custom_command(
        OUTPUT ${CMAKE_BINARY_DIR}/commands_def_generated
        DEPENDS ${COMMAND_FILES_JSON} ${CMAKE_SOURCE_DIR}/utils/generate-command-code.py
        COMMAND ${PYTHON_EXE} ${CMAKE_SOURCE_DIR}/utils/generate-command-code.py
        COMMAND touch ${CMAKE_BINARY_DIR}/commands_def_generated
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/src")
    add_custom_target(generate_commands_def DEPENDS ${CMAKE_BINARY_DIR}/commands_def_generated)

    # Rule for generating fmtargs.h
    message(STATUS "Adding target generate_fmtargs_h")
    # The temp file sits next to fmtargs.h so mv is an atomic rename, and its
    # name is unique to this build folder so two build folders never share it
    string(MD5 BUILD_DIR_HASH "${CMAKE_BINARY_DIR}")
    string(SUBSTRING "${BUILD_DIR_HASH}" 0 8 BUILD_DIR_HASH)
    set(FMTARGS_TMP "fmtargs.h.${BUILD_DIR_HASH}.tmp")
    add_custom_command(
        OUTPUT ${CMAKE_BINARY_DIR}/fmtargs_generated
        DEPENDS ${CMAKE_SOURCE_DIR}/utils/generate-fmtargs.py
        COMMAND sed '/Everything/,$$d' fmtargs.h > ${FMTARGS_TMP}
        COMMAND ${PYTHON_EXE} ${CMAKE_SOURCE_DIR}/utils/generate-fmtargs.py >> ${FMTARGS_TMP}
        # Replace fmtargs.h only if it changed, so an unchanged file keeps its timestamp
        COMMAND sh -c 'cmp -s ${FMTARGS_TMP} fmtargs.h || mv -f ${FMTARGS_TMP} fmtargs.h'
        COMMAND rm -f ${FMTARGS_TMP}
        COMMAND touch ${CMAKE_BINARY_DIR}/fmtargs_generated
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/src")
    add_custom_target(generate_fmtargs_h DEPENDS ${CMAKE_BINARY_DIR}/fmtargs_generated)
else ()
    # Fake targets
    add_custom_target(generate_commands_def)
    add_custom_target(generate_fmtargs_h)
endif ()

# Generate release.h file (always)
add_custom_target(
    release_header
    COMMAND ${CMAKE_COMMAND} -E env "RELEASE_H_DIR=${VALKEY_GENERATED_DIR}" sh "${CMAKE_SOURCE_DIR}/src/mkreleasehdr.sh"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/src")
add_dependencies(valkey_release_header release_header)

# -------------------------------------------------
# Code Generation section - end
# -------------------------------------------------

# ----------------------------------------------------------
# All our source files are defined in SourceFiles.cmake file
# ----------------------------------------------------------
include(SourceFiles)

# Clear the below variables from the cache
unset(CMAKE_C_FLAGS CACHE)
unset(VALKEY_SERVER_LDFLAGS CACHE)
unset(VALKEY_SERVER_CFLAGS CACHE)
unset(PYTHON_EXE CACHE)
unset(HAVE_C11_ATOMIC CACHE)
unset(USE_TLS CACHE)
unset(USE_RDMA CACHE)
unset(BUILD_TLS CACHE)
unset(BUILD_RDMA CACHE)
unset(BUILD_ZSTD CACHE)
unset(BUILD_MALLOC CACHE)
unset(USE_JEMALLOC CACHE)
unset(USE_SYSTEM_JEMALLOC_LIB CACHE)
unset(BUILD_TLS_MODULE CACHE)
unset(BUILD_TLS_BUILTIN CACHE)
