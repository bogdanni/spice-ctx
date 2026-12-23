cmake_minimum_required(VERSION 3.20)
if(CMAKE_HOST_APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum macOS version")
endif()
project(spice_ctx VERSION 0.2.0 LANGUAGES C)

option(SPICE_CTX_TSAN "Build with ThreadSanitizer (-fsanitize=thread)" OFF)
option(SPICE_CTX_ASAN "Build with AddressSanitizer (-fsanitize=address)" OFF)
option(SPICE_CTX_BUILD_TESTS "Build parity, concurrency, and benchmark tests" ON)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Use LTO for optimized builds when supported. Explicit CMake IPO settings
# take precedence; keep Debug and sanitizer builds without LTO.
set(SPICE_CTX_IPO_ACTIVE OFF)
if(NOT DEFINED CMAKE_INTERPROCEDURAL_OPTIMIZATION AND NOT SPICE_CTX_TSAN AND NOT SPICE_CTX_ASAN)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT SPICE_CTX_IPO_SUPPORTED LANGUAGES C)
    if(SPICE_CTX_IPO_SUPPORTED)
        foreach(config RELEASE RELWITHDEBINFO MINSIZEREL)
            if(NOT DEFINED CMAKE_INTERPROCEDURAL_OPTIMIZATION_${config})
                set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_${config} ON)
            endif()
        endforeach()
        if(CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo|MinSizeRel)$")
            set(SPICE_CTX_IPO_ACTIVE ON)
        endif()
    else()
        message(STATUS "LTO is not supported by this toolchain; building without it")
    endif()
elseif(CMAKE_INTERPROCEDURAL_OPTIMIZATION)
    set(SPICE_CTX_IPO_ACTIVE ON)
endif()

include(CheckCCompilerFlag)
set(SPICE_COMMON_C_FLAGS "")
if(MSVC)
    list(APPEND SPICE_COMMON_C_FLAGS /fp:precise /D_CRT_SECURE_NO_WARNINGS)
else()
    list(APPEND SPICE_COMMON_C_FLAGS -ffp-contract=off)
    if(NOT APPLE)
        list(APPEND SPICE_COMMON_C_FLAGS -ffunction-sections -fdata-sections)
    endif()
    check_c_compiler_flag("-ffile-prefix-map=${CMAKE_SOURCE_DIR}=." SPICE_HAVE_FILE_PREFIX_MAP)
    if(SPICE_HAVE_FILE_PREFIX_MAP)
        list(APPEND SPICE_COMMON_C_FLAGS
            "-ffile-prefix-map=${CMAKE_SOURCE_DIR}=."
            "-ffile-prefix-map=${CMAKE_BINARY_DIR}=."
        )
    endif()
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)
if(WIN32)
    set(SPICE_EXTRA_LIBS "")
else()
    find_package(Threads REQUIRED)
    set(SPICE_EXTRA_LIBS Threads::Threads m)
endif()

set(UPSTREAM_DIR "${CMAKE_SOURCE_DIR}/.cache/upstream")
set(F2C_SRC_DIR "${UPSTREAM_DIR}/f2c/src")
set(SPICELIB_FORTRAN_DIR "${UPSTREAM_DIR}/spicelib/toolkit/src/spicelib")
set(CSPICE_SRC_DIR "${UPSTREAM_DIR}/cspice/cspice/src/cspice")

if(NOT EXISTS "${F2C_SRC_DIR}/main.c"
   OR NOT EXISTS "${SPICELIB_FORTRAN_DIR}/spkezp.f"
   OR NOT EXISTS "${CSPICE_SRC_DIR}/spkezp_c.c")
    message(FATAL_ERROR
        "Upstream sources not found in ${UPSTREAM_DIR}.\n"
        "Run: python3 scripts/fetch_upstream.py")
endif()

# Verify extracted upstream digests match upstream.json pins
file(READ "${CMAKE_SOURCE_DIR}/upstream.json" UPSTREAM_JSON_TEXT)
foreach(up_name f2c spicelib cspice)
    string(JSON up_expected GET "${UPSTREAM_JSON_TEXT}" "${up_name}" "sha256")
    set(up_stamp "${UPSTREAM_DIR}/${up_name}/.sha256")
    if(NOT EXISTS "${up_stamp}")
        message(FATAL_ERROR "Missing ${up_stamp}. Run: python3 scripts/fetch_upstream.py")
    endif()
    file(READ "${up_stamp}" up_actual)
    string(STRIP "${up_actual}" up_actual)
    if(NOT up_actual STREQUAL "${up_expected}")
        message(FATAL_ERROR
            "Extracted upstream '${up_name}' digest mismatch:\n"
            "  expected: ${up_expected}\n"
            "  actual:   ${up_actual}\n"
            "Run: python3 scripts/fetch_upstream.py")
    endif()
endforeach()

# ---------------------------------------------------------------------------
# Step 1: Build host f2c, translate SPICELIB .f, and adapt CSPICE wrappers
# ---------------------------------------------------------------------------
set(GEN_DIR "${CMAKE_BINARY_DIR}/generated")
set(WRAPPER_GEN_DIR "${CMAKE_BINARY_DIR}/generated-wrappers")
set(GEN_STAMP "${GEN_DIR}/.stamp")

file(GLOB SPICELIB_FORTRAN_SOURCES CONFIGURE_DEPENDS "${SPICELIB_FORTRAN_DIR}/*.f")
list(SORT SPICELIB_FORTRAN_SOURCES)

set(SPICELIB_GEN_SOURCES "")
foreach(f_file ${SPICELIB_FORTRAN_SOURCES})
    get_filename_component(base "${f_file}" NAME_WE)
    list(APPEND SPICELIB_GEN_SOURCES "${GEN_DIR}/src/${base}.c")
endforeach()

set(GEN_INPUT_FILES
    "${CMAKE_SOURCE_DIR}/translator/hoist_context.py"
    "${CMAKE_SOURCE_DIR}/translator/adapt_cspice_wrappers.py"
    "${CMAKE_SOURCE_DIR}/scripts/generate_spicelib.py"
    "${CMAKE_SOURCE_DIR}/upstream.json"
)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${GEN_INPUT_FILES})

set(GEN_HASH_ACCUM "")
foreach(in_file ${GEN_INPUT_FILES})
    file(SHA256 "${in_file}" in_sha)
    string(APPEND GEN_HASH_ACCUM "${in_sha}")
endforeach()
string(SHA256 GEN_INPUT_HASH "${GEN_HASH_ACCUM}")

set(CURRENT_STAMP "")
if(EXISTS "${GEN_STAMP}")
    file(READ "${GEN_STAMP}" CURRENT_STAMP)
    string(STRIP "${CURRENT_STAMP}" CURRENT_STAMP)
endif()

if(NOT CURRENT_STAMP STREQUAL "${GEN_INPUT_HASH}"
   OR NOT EXISTS "${WRAPPER_GEN_DIR}/wrapper_sources.txt")
    message(STATUS "Building f2c, translating SPICELIB, and adapting explicit-context CSPICE wrappers...")
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/generate_spicelib.py"
            --f2c-src "${F2C_SRC_DIR}"
            --fortran-dir "${SPICELIB_FORTRAN_DIR}"
            --cspice-src "${CSPICE_SRC_DIR}"
            --work-dir "${CMAKE_BINARY_DIR}"
            --cc "${CMAKE_C_COMPILER}"
            --stamp-hash "${GEN_INPUT_HASH}"
        RESULT_VARIABLE gen_rc
    )
    if(NOT gen_rc EQUAL 0)
        message(FATAL_ERROR "SPICELIB/wrapper generation failed with exit code ${gen_rc}")
    endif()
endif()

file(STRINGS "${WRAPPER_GEN_DIR}/wrapper_sources.txt" WRAPPER_GEN_SOURCES)

# ---------------------------------------------------------------------------
# Step 2: Compile translated SPICELIB objects (0 writable globals, 0 TLS)
# ---------------------------------------------------------------------------
add_library(spicelib_objs OBJECT ${SPICELIB_GEN_SOURCES})
target_include_directories(spicelib_objs PRIVATE
    "${CMAKE_SOURCE_DIR}/runtime"
    "${GEN_DIR}/include"
)
if(MSVC)
    target_compile_options(spicelib_objs PRIVATE /W0 ${SPICE_COMMON_C_FLAGS})
else()
    target_compile_options(spicelib_objs PRIVATE
        -std=gnu11
        -fno-strict-aliasing
        ${SPICE_COMMON_C_FLAGS}
        -Wno-parentheses
        -Wno-dangling-else
        -Wno-unused-variable
        -Wno-unused-but-set-variable
        -Wno-incompatible-pointer-types
        -Wno-tautological-compare
    )
    if(NOT WIN32)
        target_compile_options(spicelib_objs PRIVATE -fvisibility=hidden)
        if(NOT APPLE)
            # f2c Fortran EQUIVALENCE/assumed-size char arrays trigger false
            # positives under glibc _FORTIFY_SOURCE=3 when LTO inlines s_copy.
            target_compile_options(spicelib_objs PRIVATE -U_FORTIFY_SOURCE)
        endif()
    endif()
    if(CMAKE_C_COMPILER_ID MATCHES "Clang")
        target_compile_options(spicelib_objs PRIVATE
            -Wno-logical-op-parentheses
            -Wno-deprecated-non-prototype
            -Wno-shift-op-parentheses
        )
    endif()
endif()

add_library(spicelib_archive STATIC $<TARGET_OBJECTS:spicelib_objs>)

# ---------------------------------------------------------------------------
# Step 3: Compile adapted explicit-context CSPICE wrapper objects (0 globals, 0 TLS)
# ---------------------------------------------------------------------------
function(configure_wrapper_obj_target tgt)
    target_include_directories(${tgt} PRIVATE
        "${CMAKE_SOURCE_DIR}/api"
        "${WRAPPER_GEN_DIR}/public_include"
        "${WRAPPER_GEN_DIR}/private_include"
        "${CMAKE_SOURCE_DIR}/runtime"
        "${GEN_DIR}/include"
    )
    if(MSVC)
        target_compile_options(${tgt} PRIVATE /W0 ${SPICE_COMMON_C_FLAGS})
    else()
        target_compile_options(${tgt} PRIVATE
            -std=gnu11
            -fno-strict-aliasing
            ${SPICE_COMMON_C_FLAGS}
            -Wno-parentheses
            -Wno-dangling-else
            -Wno-unused-variable
            -Wno-unused-but-set-variable
            -Wno-unused-parameter
            -Wno-incompatible-pointer-types
            -Wno-pointer-sign
            -Wno-tautological-compare
            -Wno-sign-compare
            -Wno-format
            -Wno-format-security
            -Wno-stringop-overflow
            -Wno-stringop-truncation
            -Wno-array-bounds
            -Wno-restrict
        )
        if(NOT WIN32)
            target_compile_options(${tgt} PRIVATE -fvisibility=hidden)
            if(NOT APPLE)
                target_compile_options(${tgt} PRIVATE -U_FORTIFY_SOURCE)
            endif()
        endif()
        if(CMAKE_C_COMPILER_ID MATCHES "Clang")
            target_compile_options(${tgt} PRIVATE
                -Wno-logical-op-parentheses
                -Wno-deprecated-non-prototype
                -Wno-shift-op-parentheses
                -Wno-unknown-warning-option
            )
        endif()
    endif()
endfunction()

add_library(cspice_wrapper_objs OBJECT ${WRAPPER_GEN_SOURCES})
target_compile_definitions(cspice_wrapper_objs PRIVATE SPICE_CTX_SHARED SPICE_CTX_BUILDING)
configure_wrapper_obj_target(cspice_wrapper_objs)

# On Windows, static archives must not embed __declspec(dllexport) wrapper objects.
if(WIN32)
    add_library(cspice_wrapper_objs_static OBJECT ${WRAPPER_GEN_SOURCES})
    configure_wrapper_obj_target(cspice_wrapper_objs_static)
    set(SPICE_STATIC_WRAPPER_OBJS $<TARGET_OBJECTS:cspice_wrapper_objs_static>)
else()
    set(SPICE_STATIC_WRAPPER_OBJS $<TARGET_OBJECTS:cspice_wrapper_objs>)
endif()

# ---------------------------------------------------------------------------
# Step 4: Build libspicectx (static + shared) with full explicit-context API
# ---------------------------------------------------------------------------
set(RUNTIME_SOURCES
    runtime/mmap_cache.c
    runtime/f2c_rt.c
    runtime/daf_readers.c
    runtime/spk_cache.c
    runtime/dynframe_cache.c
    runtime/name_cache.c
    runtime/time_cache.c
    runtime/gf_sync.c
    runtime/spice_ctx.c
    api/spice_ctx_batch.c
)

if(UNIX AND NOT APPLE)
    set_source_files_properties(runtime/f2c_rt.c PROPERTIES COMPILE_OPTIONS "-U_FORTIFY_SOURCE")
endif()

add_library(spicectx STATIC
    ${RUNTIME_SOURCES}
    ${SPICE_STATIC_WRAPPER_OBJS}
    $<TARGET_OBJECTS:spicelib_objs>
)
target_include_directories(spicectx
    PUBLIC  "${CMAKE_SOURCE_DIR}/api" "${WRAPPER_GEN_DIR}/public_include"
    PRIVATE "${WRAPPER_GEN_DIR}/private_include" "${CMAKE_SOURCE_DIR}/runtime" "${GEN_DIR}/include"
)
if(WIN32)
    set_target_properties(spicectx PROPERTIES OUTPUT_NAME "spicectx_static")
endif()
if(MSVC)
    target_compile_options(spicectx PRIVATE /W3 ${SPICE_COMMON_C_FLAGS})
else()
    target_compile_options(spicectx PRIVATE -std=gnu11 -Wall -Wextra ${SPICE_COMMON_C_FLAGS})
    if(NOT WIN32)
        target_compile_options(spicectx PRIVATE -fvisibility=hidden)
    endif()
endif()
target_link_libraries(spicectx PUBLIC ${SPICE_EXTRA_LIBS})

add_library(spicectx_shared SHARED
    ${RUNTIME_SOURCES}
    $<TARGET_OBJECTS:cspice_wrapper_objs>
)
set_target_properties(spicectx_shared PROPERTIES
    OUTPUT_NAME "spicectx"
)
target_compile_definitions(spicectx_shared
    PRIVATE   SPICE_CTX_SHARED SPICE_CTX_BUILDING
    INTERFACE SPICE_CTX_SHARED
)
target_include_directories(spicectx_shared
    PUBLIC  "${CMAKE_SOURCE_DIR}/api" "${WRAPPER_GEN_DIR}/public_include"
    PRIVATE "${WRAPPER_GEN_DIR}/private_include" "${CMAKE_SOURCE_DIR}/runtime" "${GEN_DIR}/include"
)
if(MSVC)
    target_compile_options(spicectx_shared PRIVATE /W3 ${SPICE_COMMON_C_FLAGS})
else()
    target_compile_options(spicectx_shared PRIVATE -std=gnu11 -Wall -Wextra ${SPICE_COMMON_C_FLAGS})
    if(NOT WIN32)
        target_compile_options(spicectx_shared PRIVATE -fvisibility=hidden)
    endif()
endif()
target_link_libraries(spicectx_shared PRIVATE spicelib_archive PUBLIC ${SPICE_EXTRA_LIBS})

if(WIN32)
    set_target_properties(spicectx_shared PROPERTIES PREFIX "")
    if(MINGW)
        target_link_options(spicectx_shared PRIVATE
            -static -static-libgcc
            -Wl,--gc-sections
            -Wl,--no-insert-timestamp,--major-subsystem-version,5,--minor-subsystem-version,2
            "$<$<CONFIG:Release>:LINKER:--strip-all>"
        )
    elseif(MSVC)
        target_link_options(spicectx_shared PRIVATE /Brepro)
        if(CMAKE_VS_PLATFORM_NAME STREQUAL "ARM64" OR CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
            target_link_options(spicectx_shared PRIVATE /SUBSYSTEM:WINDOWS,6.02)
        else()
            target_link_options(spicectx_shared PRIVATE /SUBSYSTEM:WINDOWS,6.00)
        endif()
    endif()
elseif(APPLE)
    set_target_properties(spicectx_shared PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "@loader_path"
    )
    target_link_options(spicectx_shared PRIVATE
        -Wl,-dead_strip
        "$<$<CONFIG:Release>:LINKER:-x>"
    )
elseif(UNIX)
    set_target_properties(spicectx_shared PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "$ORIGIN"
        LINK_DEPENDS "${CMAKE_SOURCE_DIR}/cmake/spice_ctx.map"
    )
    target_link_options(spicectx_shared PRIVATE
        -static-libgcc
        -Wl,--gc-sections
        "-Wl,--version-script=${CMAKE_SOURCE_DIR}/cmake/spice_ctx.map"
        -Wl,-Bsymbolic-functions
        -Wl,-z,defs
        -Wl,--build-id=sha1
        "$<$<CONFIG:Release>:LINKER:--strip-all>"
    )
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
        target_link_options(spicectx_shared PRIVATE -fno-strict-aliasing -ffp-contract=off)
    endif()
endif()

if(SPICE_CTX_TSAN)
    foreach(tgt spicelib_objs cspice_wrapper_objs spicectx spicectx_shared)
        target_compile_options(${tgt} PRIVATE -fsanitize=thread -g)
        target_link_options(${tgt} PUBLIC -fsanitize=thread)
    endforeach()
endif()

if(SPICE_CTX_ASAN)
    foreach(tgt spicelib_objs cspice_wrapper_objs spicectx spicectx_shared)
        target_compile_options(${tgt} PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=all -g)
        target_link_options(${tgt} PUBLIC -fsanitize=address,undefined -fno-sanitize-recover=all)
    endforeach()
endif()

# ---------------------------------------------------------------------------
# Step 5: Tests (zero-globals/zero-TLS gates + concurrency + bench)
# ---------------------------------------------------------------------------
if(SPICE_CTX_BUILD_TESTS)
    enable_testing()

    if(NOT WIN32 AND NOT SPICE_CTX_IPO_ACTIVE AND NOT SPICE_CTX_ASAN)
        add_test(
            NAME check_zero_writable_globals_spicelib
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/check_no_globals.py"
                "${CMAKE_BINARY_DIR}/CMakeFiles/spicelib_objs.dir"
        )
        add_test(
            NAME check_zero_writable_globals_wrappers
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/check_no_globals.py"
                "${CMAKE_BINARY_DIR}/CMakeFiles/cspice_wrapper_objs.dir"
        )
    endif()

    add_executable(test_concurrency tests/concurrency/test_concurrency.c)
    target_link_libraries(test_concurrency PRIVATE spicectx_shared)
    if(MSVC)
        target_compile_options(test_concurrency PRIVATE /W3 ${SPICE_COMMON_C_FLAGS})
    else()
        target_compile_options(test_concurrency PRIVATE -std=gnu11 -Wall -Wextra ${SPICE_COMMON_C_FLAGS})
        if(MINGW)
            target_link_options(test_concurrency PRIVATE -static-libgcc)
        elseif(CMAKE_C_COMPILER_ID STREQUAL "GNU")
            target_link_options(test_concurrency PRIVATE -fno-strict-aliasing -ffp-contract=off)
        endif()
    endif()
    if(SPICE_CTX_ASAN)
        target_compile_definitions(test_concurrency PRIVATE SPICE_CTX_TEST_ASAN)
    endif()
    add_test(NAME test_concurrency COMMAND test_concurrency)

    if(NOT WIN32)
        add_executable(bench_spicectx tests/bench/bench_spicectx.c)
        target_link_libraries(bench_spicectx PRIVATE spicectx)
        target_compile_options(bench_spicectx PRIVATE -std=gnu11 -Wall -Wextra -O2 ${SPICE_COMMON_C_FLAGS})
        if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
            target_link_options(bench_spicectx PRIVATE -fno-strict-aliasing -ffp-contract=off)
        endif()
    endif()
endif()

# ---------------------------------------------------------------------------
# Step 6: Install rules + pkg-config (spice_ctx.pc)
# ---------------------------------------------------------------------------
include(GNUInstallDirs)

install(TARGETS spicectx spicectx_shared
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

install(FILES "${CMAKE_SOURCE_DIR}/api/spice_ctx.h"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/spice_ctx"
)
install(DIRECTORY "${WRAPPER_GEN_DIR}/public_include/"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/spice_ctx"
    FILES_MATCHING PATTERN "*.h"
)

if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
    set(SPICE_PC_PREFIX "${CMAKE_INSTALL_PREFIX}")
    set(SPICE_PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
else()
    file(RELATIVE_PATH SPICE_PC_PREFIX_REL
        "${CMAKE_BINARY_DIR}/${CMAKE_INSTALL_LIBDIR}/pkgconfig"
        "${CMAKE_BINARY_DIR}")
    string(REGEX REPLACE "/$" "" SPICE_PC_PREFIX_REL "${SPICE_PC_PREFIX_REL}")
    set(SPICE_PC_PREFIX "\${pcfiledir}/${SPICE_PC_PREFIX_REL}")
    set(SPICE_PC_LIBDIR "\${exec_prefix}/${CMAKE_INSTALL_LIBDIR}")
endif()
if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
    set(SPICE_PC_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}/spice_ctx")
else()
    set(SPICE_PC_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}/spice_ctx")
endif()
if(WIN32)
    set(SPICE_PC_LIBS_PRIVATE "")
else()
    set(SPICE_PC_LIBS_PRIVATE "-lpthread -lm")
endif()

configure_file(
    "${CMAKE_SOURCE_DIR}/cmake/spice_ctx.pc.in"
    "${CMAKE_BINARY_DIR}/spice_ctx.pc"
    @ONLY
)
install(FILES "${CMAKE_BINARY_DIR}/spice_ctx.pc"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig"
)
install(FILES
    "${CMAKE_SOURCE_DIR}/LICENSE"
    "${CMAKE_SOURCE_DIR}/THIRD_PARTY_NOTICES.md"
    DESTINATION "${CMAKE_INSTALL_DOCDIR}"
)

file(WRITE "${CMAKE_BINARY_DIR}/compiler.txt" "${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}\n")
