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

foreach(test_name test_markdown_links)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${test_name}.cpp")
        add_executable(${test_name} ${test_name}.cpp)
        target_link_libraries(${test_name} PRIVATE client_core Qt6::Test)
        add_test(NAME ${test_name} COMMAND ${test_name})
        set_tests_properties(${test_name} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    endif()
endforeach()

add_executable(test_atomic_file test_atomic_file.cpp)
target_link_libraries(test_atomic_file PRIVATE client_core Qt6::Test)
target_link_options(test_atomic_file PRIVATE
    -Wl,--wrap=renameat2 -Wl,--wrap=fsync -Wl,--wrap=close -Wl,--wrap=write)
add_test(NAME test_atomic_file COMMAND test_atomic_file)
set_tests_properties(test_atomic_file PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
