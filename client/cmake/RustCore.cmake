find_program(LOTUS_CARGO_EXECUTABLE cargo REQUIRED)
find_program(LOTUS_RUSTC_EXECUTABLE rustc REQUIRED)
set(LOTUS_RUST_TARGET "" CACHE STRING "Rust target triple for the client FFI")
if(NOT LOTUS_RUST_TARGET)
    if(CMAKE_CROSSCOMPILING)
        message(FATAL_ERROR "Set LOTUS_RUST_TARGET explicitly when cross-compiling")
    endif()
    execute_process(COMMAND "${LOTUS_RUSTC_EXECUTABLE}" -vV
        OUTPUT_VARIABLE rust_version RESULT_VARIABLE rust_result)
    if(NOT rust_result EQUAL 0 OR NOT rust_version MATCHES "host: ([^\r\n]+)")
        message(FATAL_ERROR "Cannot determine the native Rust target from rustc -vV")
    endif()
    set(LOTUS_RUST_TARGET "${CMAKE_MATCH_1}" CACHE STRING "Rust target triple for the client FFI" FORCE)
endif()
if(WIN32 AND (NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR
             NOT LOTUS_RUST_TARGET STREQUAL "x86_64-pc-windows-msvc"))
    message(FATAL_ERROR "Lotus Windows builds require x64 MSVC and x86_64-pc-windows-msvc Rust")
endif()
set(LOTUS_CARGO_TARGET_DIR "${CMAKE_BINARY_DIR}/cargo" CACHE PATH "Isolated Cargo output directory")
if(CMAKE_CONFIGURATION_TYPES)
    set(rust_profile "$<IF:$<CONFIG:Debug>,debug,release>")
    set(rust_release "$<$<NOT:$<CONFIG:Debug>>:--release>")
elseif(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(rust_profile debug)
    set(rust_release "")
else()
    set(rust_profile release)
    set(rust_release --release)
endif()
include("${CMAKE_CURRENT_LIST_DIR}/RustArtifact.cmake")
lotus_rust_artifact(LOTUS_CORE_LIB "${LOTUS_CARGO_TARGET_DIR}" "${LOTUS_RUST_TARGET}" "${rust_profile}")
file(GLOB_RECURSE rust_sources CONFIGURE_DEPENDS
    "${PROJECT_SOURCE_DIR}/shared/ffi/src/*.rs"
    "${PROJECT_SOURCE_DIR}/shared/ffi/include/*.h")
add_custom_command(OUTPUT "${LOTUS_CORE_LIB}"
    COMMAND "${LOTUS_CARGO_EXECUTABLE}" build --locked --offline --lib ${rust_release}
        --target "${LOTUS_RUST_TARGET}" --target-dir "${LOTUS_CARGO_TARGET_DIR}"
        --manifest-path "${PROJECT_SOURCE_DIR}/shared/ffi/Cargo.toml"
    DEPENDS ${rust_sources} "${PROJECT_SOURCE_DIR}/shared/ffi/Cargo.toml"
        "${PROJECT_SOURCE_DIR}/shared/ffi/Cargo.lock"
    COMMAND_EXPAND_LISTS VERBATIM
    COMMENT "Building lotus_core (${LOTUS_RUST_TARGET}, ${rust_profile})")
add_custom_target(cargo_lotus_core DEPENDS "${LOTUS_CORE_LIB}")
add_library(lotus_rust_core INTERFACE)
add_dependencies(lotus_rust_core cargo_lotus_core)
target_link_libraries(lotus_rust_core INTERFACE "${LOTUS_CORE_LIB}")
if(WIN32)
    # Rust staticlib does not propagate native Windows system-library dependencies.
    target_link_libraries(lotus_rust_core INTERFACE advapi32 bcrypt kernel32 ntdll userenv ws2_32)
endif()
