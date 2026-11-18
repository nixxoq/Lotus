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

add_executable(test_atomic_file test_atomic_file.cpp)
target_link_libraries(test_atomic_file PRIVATE client_core Qt6::Test)
target_link_options(test_atomic_file PRIVATE
    -Wl,--wrap=renameat2 -Wl,--wrap=fsync -Wl,--wrap=close -Wl,--wrap=write)
add_test(NAME test_atomic_file COMMAND test_atomic_file)
set_tests_properties(test_atomic_file PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
