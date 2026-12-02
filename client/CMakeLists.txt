find_package(Qt6 6.8 REQUIRED COMPONENTS Core Gui Widgets Test Sql Network WebSockets WebEngineCore WebEngineWidgets)
find_package(Threads REQUIRED)
if(WIN32)
    find_package(yaml CONFIG REQUIRED)
    set(LOTUS_YAML_TARGET yaml)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(YAML REQUIRED IMPORTED_TARGET yaml-0.1)
    set(LOTUS_YAML_TARGET PkgConfig::YAML)
endif()
include(cmake/MathText.cmake)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

include(cmake/RustCore.cmake)
if(WIN32)
    set(LOTUS_PLATFORM_SOURCES
        src/core/atomic_file_windows.cpp
        src/core/vault_windows.cpp
        src/sync/credential_store_windows.cpp
        include/sync/uri_handler_windows.hpp
        src/sync/uri_handler_windows.cpp
    )
else()
    set(LOTUS_PLATFORM_SOURCES
        src/core/atomic_file.cpp
        src/core/vault.cpp
        src/sync/credential_store.cpp
    )
endif()

add_library(client_core STATIC
    include/core/app_paths.hpp
    src/core/app_paths.cpp
    include/core/byte_preservation.hpp
    src/core/byte_preservation.cpp
    include/core/atomic_file.hpp
    ${LOTUS_PLATFORM_SOURCES}
    include/core/file_watcher.hpp
    src/core/file_watcher.cpp
    include/core/markdown_renderer.hpp
    src/core/markdown_renderer.cpp
    include/core/geogebra_block.hpp
    src/core/geogebra_block.cpp
    src/core/math_render.cpp
    src/core/frontmatter.cpp
    src/core/table_edit.cpp
    include/core/vault.hpp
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
    include/core/fuzzy_matcher.hpp
    src/core/fuzzy_matcher.cpp
    include/ui/command_palette.hpp
    src/ui/command_palette.cpp
    src/ui/editor_context_menu.cpp
    include/core/obsidian_migration.hpp
    src/core/obsidian_migration.cpp
    include/plugin/lotus_plugin_api.h
    include/plugin/plugin_manager.hpp
    src/plugin/plugin_manager.cpp
    include/sync/lotus_core.h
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
    include/ui/workspace_theme.hpp
    src/ui/workspace_theme.cpp
    src/ui/main_window_workspace.cpp
    src/ui/main_window_sharing.cpp
    src/ui/main_window_inspector.cpp
    src/ui/main_window_search.cpp
    src/ui/main_window_link_completion.cpp
    src/ui/main_window_history.cpp
    src/ui/main_window_organization.cpp
    src/ui/main_window_images.cpp
    src/ui/image_mime.cpp
    src/ui/live_preview_images.cpp
    include/ui/vault_search.hpp
    src/ui/vault_search.cpp
    include/ui/main_window.hpp
    src/ui/main_window.cpp
    include/ui/vault_preview.hpp
    src/ui/vault_preview.cpp
    include/ui/geogebra_scheme.hpp
    src/ui/geogebra_scheme.cpp
    include/ui/geogebra_widget.hpp
    src/ui/geogebra_widget.cpp
    include/ui/live_preview.hpp
    src/ui/live_preview.cpp
    src/ui/live_preview_tables.cpp
    include/ui/peer_overlay.hpp
    src/ui/peer_overlay.cpp
)

add_dependencies(client_core cargo_lotus_core)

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
    Qt6::WebEngineCore
    Qt6::WebEngineWidgets
    lotus_rust_core
    ${CMAKE_DL_LIBS}
    Threads::Threads
    ${LOTUS_YAML_TARGET}
    JKQTPlotter6::JKQTMathText6
)

qt_add_executable(lotus
    src/main.cpp
)

target_include_directories(lotus PRIVATE
    include
)

target_link_libraries(lotus PRIVATE
    client_core
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Sql
    Qt6::Network
)

if(WIN32)
    target_compile_definitions(client_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 WINVER=0x0A00)
    target_link_libraries(client_core PUBLIC advapi32 crypt32)
    target_compile_options(client_core PRIVATE /utf-8)
    set_target_properties(lotus PROPERTIES OUTPUT_NAME Lotus WIN32_EXECUTABLE TRUE)
    target_sources(lotus PRIVATE packaging/lotus.manifest)
else()
    target_link_libraries(client_core PUBLIC m)
endif()

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(attachment_demo EXCLUDE_FROM_ALL tools/attachment_demo.cpp)
    target_link_libraries(attachment_demo PRIVATE client_core)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(GNUInstallDirs)
    install(TARGETS lotus RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(FILES packaging/lotus.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    set_target_properties(lotus PROPERTIES INSTALL_RPATH "\$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
endif()
