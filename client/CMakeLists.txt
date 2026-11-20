find_package(Qt6 6.8 REQUIRED COMPONENTS Core Gui Widgets Test Sql)
find_package(PkgConfig REQUIRED)
pkg_check_modules(YAML REQUIRED IMPORTED_TARGET yaml-0.1)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

add_library(client_core STATIC
    include/core/byte_preservation.hpp
    src/core/byte_preservation.cpp
    include/core/atomic_file.hpp
    src/core/atomic_file.cpp
    include/core/file_watcher.hpp
    src/core/file_watcher.cpp
    src/core/frontmatter.cpp
    include/core/vault.hpp
    src/core/vault.cpp
    include/index/markdown_parser.hpp
    src/index/markdown_parser.cpp
    include/index/database.hpp
    src/index/database.cpp
    include/ui/graph_layout.hpp
    src/ui/graph_layout.cpp
    include/ui/graph_view.hpp
    src/ui/graph_view.cpp
    include/core/obsidian_migration.hpp
    src/core/obsidian_migration.cpp
)

target_include_directories(client_core PUBLIC include)

target_link_libraries(client_core PUBLIC
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Sql
    PkgConfig::YAML
)

add_subdirectory(tests)
