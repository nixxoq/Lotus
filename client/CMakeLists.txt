find_package(Qt6 6.8 REQUIRED COMPONENTS Core Gui Widgets Test Sql Network WebSockets)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(YAML REQUIRED IMPORTED_TARGET yaml-0.1)
include(cmake/MathText.cmake)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

set(CORE_ENGINE_LIB "${CMAKE_CURRENT_SOURCE_DIR}/../shared/ffi/target/release/libcore_engine.a")

file(GLOB_RECURSE CORE_ENGINE_RUST_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/../shared/ffi/src/*.rs"
    "${CMAKE_CURRENT_SOURCE_DIR}/../shared/ffi/include/*.h"
)
set(CORE_ENGINE_DEPS
    ${CORE_ENGINE_RUST_SOURCES}
    "${CMAKE_CURRENT_SOURCE_DIR}/../shared/ffi/Cargo.toml"
    "${CMAKE_CURRENT_SOURCE_DIR}/../shared/ffi/Cargo.lock"
)

add_custom_command(
    OUTPUT ${CORE_ENGINE_LIB}
    COMMAND cargo build --release --offline
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/../shared/ffi
    DEPENDS ${CORE_ENGINE_DEPS}
    COMMENT "Compiling Rust core_engine static library"
)
add_custom_target(cargo_core_engine DEPENDS ${CORE_ENGINE_LIB})

add_library(client_core STATIC
    include/core/byte_preservation.hpp
    src/core/byte_preservation.cpp
    include/core/atomic_file.hpp
    src/core/atomic_file.cpp
    include/core/file_watcher.hpp
    src/core/file_watcher.cpp
    include/core/markdown_renderer.hpp
    src/core/markdown_renderer.cpp
    src/core/math_render.cpp
    src/core/frontmatter.cpp
    src/core/table_edit.cpp
    include/core/vault.hpp
    src/core/vault.cpp
    include/editor/syntax_highlighter.hpp
    src/editor/syntax_highlighter.cpp
    include/editor/markdown_editor.hpp
    src/editor/markdown_editor.cpp
    include/index/markdown_parser.hpp
    src/index/markdown_parser.cpp
    include/index/database.hpp
    src/index/database.cpp
    include/ui/graph_layout.hpp
    src/ui/graph_layout.cpp
    include/ui/graph_view.hpp
    src/ui/graph_view.cpp
    src/ui/editor_context_menu.cpp
    include/core/obsidian_migration.hpp
    src/core/obsidian_migration.cpp
    include/plugin/kb_plugin_api.h
    include/plugin/plugin_manager.hpp
    src/plugin/plugin_manager.cpp
    include/sync/core_engine.h
    include/sync/document_handle.hpp
    include/sync/change_queue.hpp
    src/sync/change_queue.cpp
    include/sync/note_history.hpp
    src/sync/note_history.cpp
    include/sync/checkpoint_recovery.hpp
    src/sync/checkpoint_recovery.cpp
    include/sync/sync_session.hpp
    src/sync/sync_session.cpp
    include/sync/sync_engine.hpp
    src/sync/sync_engine.cpp
    include/sync/sync_worker.hpp
    src/sync/sync_worker.cpp
    include/sync/live_channel.hpp
    src/sync/live_channel.cpp
    include/sync/http_transport.hpp
    src/sync/http_transport.cpp
    src/sync/invite_link.cpp
    include/sync/attachment_types.hpp
    include/sync/attachment_sync.hpp
    src/sync/attachment_sync.cpp
    include/sync/credential_store.hpp
    src/sync/credential_store.cpp
    include/ui/workspace_theme.hpp
    src/ui/workspace_theme.cpp
    include/ui/vault_preview.hpp
    src/ui/vault_preview.cpp
)

add_dependencies(client_core cargo_core_engine)

target_include_directories(client_core PUBLIC
    include
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/ffi/include
)

target_link_libraries(client_core PUBLIC
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Sql
    Qt6::Network
    Qt6::WebSockets
    ${CORE_ENGINE_LIB}
    ${CMAKE_DL_LIBS}
    Threads::Threads
    PkgConfig::YAML
    JKQTPlotter6::JKQTMathText6
    m
)

add_subdirectory(tests)
