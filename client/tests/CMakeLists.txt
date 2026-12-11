add_test(NAME test_rust_artifacts COMMAND ${CMAKE_COMMAND} -P "${CMAKE_CURRENT_SOURCE_DIR}/rust_artifacts.cmake")
add_executable(test_rust_link test_rust_link.cpp)
target_link_libraries(test_rust_link PRIVATE lotus_rust_core Qt6::Core Qt6::Test)
target_include_directories(test_rust_link PRIVATE ../include ../../shared/ffi/include)
add_test(NAME test_rust_link COMMAND test_rust_link)

if(WIN32)
    set(LOTUS_WINDOWS_TEST_ENV
        "PATH=path_list_prepend:$<TARGET_FILE_DIR:JKQTPlotter6::JKQTMathText6>"
        "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>"
    )
    set(LOTUS_WINDOWS_QTEST_ENV
        "QT_QPA_PLATFORM=offscreen"
        "QT_FORCE_STDERR_LOGGING=1"
    )
    set_tests_properties(test_rust_link PROPERTIES
        ENVIRONMENT "QT_FORCE_STDERR_LOGGING=1"
        ENVIRONMENT_MODIFICATION "${LOTUS_WINDOWS_TEST_ENV}"
    )

    # Unix syscall --wrap fault fixtures and Linux server subprocesses are tested on Linux.
    foreach(name test_preview test_command_palette test_markdown_links test_http_transport
                 test_watcher test_fts_sync test_graph test_migration test_credentials test_workspace)
        add_executable(${name} ${name}.cpp)
        target_link_libraries(${name} PRIVATE client_core Qt6::Test)
        add_test(NAME ${name} COMMAND ${name} -o -,txt)
        set_tests_properties(${name} PROPERTIES
            ENVIRONMENT "${LOTUS_WINDOWS_QTEST_ENV}"
            ENVIRONMENT_MODIFICATION "${LOTUS_WINDOWS_TEST_ENV}"
        )
    endforeach()
    add_executable(test_sync test_sync.cpp)
    target_include_directories(test_sync PRIVATE ../include ${CMAKE_CURRENT_SOURCE_DIR}/../../shared/ffi/include)
    target_link_libraries(test_sync PRIVATE client_core Qt6::Test Threads::Threads)
    add_test(NAME test_sync COMMAND test_sync -o -,txt)
    set_tests_properties(test_sync PROPERTIES
        ENVIRONMENT "${LOTUS_WINDOWS_QTEST_ENV}"
        ENVIRONMENT_MODIFICATION "${LOTUS_WINDOWS_TEST_ENV}"
    )

    add_library(sample_plugin MODULE sample_plugin.c)
    target_include_directories(sample_plugin PRIVATE ../include)
    add_executable(test_plugin test_plugin.cpp)
    target_include_directories(test_plugin PRIVATE ../include)
    target_compile_definitions(test_plugin PRIVATE SAMPLE_PLUGIN_PATH="$<TARGET_FILE:sample_plugin>")
    target_link_libraries(test_plugin PRIVATE client_core Qt6::Core Qt6::Test)
    add_dependencies(test_plugin sample_plugin)
    add_test(NAME test_plugin COMMAND test_plugin -o -,txt)
    set_tests_properties(test_plugin PROPERTIES
        ENVIRONMENT "${LOTUS_WINDOWS_QTEST_ENV}"
        ENVIRONMENT_MODIFICATION "${LOTUS_WINDOWS_TEST_ENV}"
    )

    add_executable(test_roundtrip test_roundtrip.cpp)
    target_include_directories(test_roundtrip PRIVATE ../include)
    target_compile_definitions(test_roundtrip PRIVATE TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
    target_link_libraries(test_roundtrip PRIVATE client_core Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test)
    add_test(NAME test_roundtrip COMMAND test_roundtrip -o -,txt)
    set_tests_properties(test_roundtrip PROPERTIES
        ENVIRONMENT "${LOTUS_WINDOWS_QTEST_ENV}"
        ENVIRONMENT_MODIFICATION "${LOTUS_WINDOWS_TEST_ENV}"
    )

    add_executable(test_windows_storage
        test_windows_storage.cpp
        ../src/core/app_paths.cpp
        ../src/core/atomic_file_windows.cpp
        ../src/core/vault_windows.cpp
        ../src/sync/credential_store_windows.cpp
        ../src/sync/uri_handler_windows.cpp
    )
    target_include_directories(test_windows_storage PRIVATE ../include)
    target_compile_definitions(test_windows_storage PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _WIN32_WINNT=0x0A00
        WINVER=0x0A00
        LOTUS_TEST_FAULT_INJECTION
    )
    target_compile_options(test_windows_storage PRIVATE /utf-8)
    target_link_libraries(test_windows_storage PRIVATE Qt6::Core Qt6::Test advapi32 crypt32)
    add_test(NAME test_windows_storage COMMAND test_windows_storage -o -,txt)
    set_tests_properties(test_windows_storage PROPERTIES
        ENVIRONMENT "QT_FORCE_STDERR_LOGGING=1"
        ENVIRONMENT_MODIFICATION "${LOTUS_WINDOWS_TEST_ENV}"
    )
    return()
endif()

add_executable(test_roundtrip
    test_roundtrip.cpp
)

target_include_directories(test_roundtrip PRIVATE
    ../include
)

target_compile_definitions(test_roundtrip PRIVATE
    TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
)

target_link_libraries(test_roundtrip PRIVATE
    client_core
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Test
)

add_test(NAME test_roundtrip COMMAND test_roundtrip)
set_tests_properties(test_roundtrip PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_watcher
    test_watcher.cpp
)

target_include_directories(test_watcher PRIVATE
    ../include
)

target_link_libraries(test_watcher PRIVATE
    client_core
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Test
)

add_test(NAME test_watcher COMMAND test_watcher)
set_tests_properties(test_watcher PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_fts_sync
    test_fts_sync.cpp
)

target_include_directories(test_fts_sync PRIVATE
    ../include
)

target_link_libraries(test_fts_sync PRIVATE
    client_core
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Sql
    Qt6::Test
)

add_test(NAME test_fts_sync COMMAND test_fts_sync)
set_tests_properties(test_fts_sync PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_preview
    test_preview.cpp
)

target_include_directories(test_preview PRIVATE
    ../include
)

target_link_libraries(test_preview PRIVATE
    client_core
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Test
)

add_test(NAME test_preview COMMAND test_preview)
set_tests_properties(test_preview PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_graph
    test_graph.cpp
)

target_include_directories(test_graph PRIVATE
    ../include
)

target_link_libraries(test_graph PRIVATE
    client_core
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Sql
    Qt6::Test
)

add_test(NAME test_graph COMMAND test_graph)
set_tests_properties(test_graph PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_command_palette
    test_command_palette.cpp
)

target_include_directories(test_command_palette PRIVATE
    ../include
)

target_link_libraries(test_command_palette PRIVATE
    client_core
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Test
)

add_test(NAME test_command_palette COMMAND test_command_palette)
set_tests_properties(test_command_palette PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_migration
    test_migration.cpp
)

target_include_directories(test_migration PRIVATE
    ../include
)

target_link_libraries(test_migration PRIVATE
    client_core
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Test
)

add_test(NAME test_migration COMMAND test_migration)
set_tests_properties(test_migration PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_library(sample_plugin MODULE
    sample_plugin.c
)

target_include_directories(sample_plugin PRIVATE
    ../include
)

add_executable(test_plugin
    test_plugin.cpp
)

target_include_directories(test_plugin PRIVATE
    ../include
)

target_compile_definitions(test_plugin PRIVATE
    SAMPLE_PLUGIN_PATH="$<TARGET_FILE:sample_plugin>"
)

target_link_libraries(test_plugin PRIVATE
    client_core
    Qt6::Core
    Qt6::Test
)

add_dependencies(test_plugin sample_plugin)

add_test(NAME test_plugin COMMAND test_plugin)
set_tests_properties(test_plugin PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(test_sync
    test_sync.cpp
)

target_include_directories(test_sync PRIVATE
    ../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../shared/ffi/include
)

target_link_libraries(test_sync PRIVATE
    client_core
    Qt6::Core
    Qt6::Sql
    Qt6::Network
    Qt6::Test
    Threads::Threads
)

add_test(NAME test_sync COMMAND test_sync)
set_tests_properties(test_sync PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

set(LOTUS_SERVER_BIN "${CMAKE_CURRENT_SOURCE_DIR}/../../server/target/release/lotus-server")

file(GLOB_RECURSE LOTUS_SERVER_RUST_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/../../server/src/*.rs"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../server/tests/*.rs"
)
set(LOTUS_SERVER_DEPS
    ${LOTUS_SERVER_RUST_SOURCES}
    "${CMAKE_CURRENT_SOURCE_DIR}/../../server/Cargo.toml"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../server/Cargo.lock"
)

add_custom_command(
    OUTPUT ${LOTUS_SERVER_BIN}
    COMMAND cargo build --release --offline
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../../server"
    DEPENDS ${LOTUS_SERVER_DEPS}
    COMMENT "Compiling Rust lotus_server release binary"
)
add_custom_target(cargo_lotus_server DEPENDS ${LOTUS_SERVER_BIN})

add_executable(test_real_sync
    test_real_sync.cpp
)

target_include_directories(test_real_sync PRIVATE
    ../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../shared/ffi/include
)

target_compile_definitions(test_real_sync PRIVATE
    LOTUS_SERVER_BIN="${LOTUS_SERVER_BIN}"
)

target_link_libraries(test_real_sync PRIVATE
    client_core
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Sql
    Qt6::Network
    Qt6::Test
    Threads::Threads
)

add_dependencies(test_real_sync cargo_lotus_server)

add_test(NAME test_real_sync COMMAND test_real_sync)
set_tests_properties(test_real_sync PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

foreach(test_name test_editor_sync test_http_transport test_credentials test_sync_session test_checkpoint_recovery test_markdown_links test_attachment_sync test_note_history)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${test_name}.cpp")
        add_executable(${test_name} ${test_name}.cpp)
        target_link_libraries(${test_name} PRIVATE client_core Qt6::Test)
        add_test(NAME ${test_name} COMMAND ${test_name})
        set_tests_properties(${test_name} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    endif()
endforeach()

target_compile_definitions(test_note_history PRIVATE LOTUS_SERVER_BIN="${LOTUS_SERVER_BIN}")
add_dependencies(test_note_history cargo_lotus_server)

target_link_options(test_checkpoint_recovery PRIVATE -Wl,--wrap=renameat2 -Wl,--wrap=fsync)
target_link_options(test_sync_session PRIVATE -Wl,--wrap=openat)
target_link_options(test_editor_sync PRIVATE -Wl,--wrap=fstatat -Wl,--wrap=write)
target_link_options(test_attachment_sync PRIVATE -Wl,--wrap=fsync)

add_executable(test_atomic_file test_atomic_file.cpp)
target_link_libraries(test_atomic_file PRIVATE client_core Qt6::Test)
target_link_options(test_atomic_file PRIVATE
    -Wl,--wrap=renameat2 -Wl,--wrap=renameat -Wl,--wrap=linkat -Wl,--wrap=fsync -Wl,--wrap=close -Wl,--wrap=write)
add_test(NAME test_atomic_file COMMAND test_atomic_file)
set_tests_properties(test_atomic_file PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")


add_executable(test_workspace test_workspace.cpp)
target_link_libraries(test_workspace PRIVATE client_core Qt6::Test)
add_test(NAME test_workspace COMMAND test_workspace)
set_tests_properties(test_workspace PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(compile_sync_headers OBJECT compile_sync_headers.cpp)
    target_link_libraries(compile_sync_headers PRIVATE client_core)
endif()
