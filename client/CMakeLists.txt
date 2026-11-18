find_package(Qt6 6.8 REQUIRED COMPONENTS Core Gui Widgets Test)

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
    include/core/vault.hpp
    src/core/vault.cpp
    include/core/obsidian_migration.hpp
    src/core/obsidian_migration.cpp
)

target_include_directories(client_core PUBLIC include)

target_link_libraries(client_core PUBLIC
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
)

add_subdirectory(tests)
