cmake_minimum_required(VERSION 3.16)
project(VLTreeData LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Let editor language servers use the same flags and include paths as the build.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(vl_storage
    src/db/key_value_store.cc
    src/record/serializer.cc
    src/cli/parser.cc
    src/db/database.cc
    src/storage/write_ahead_log.cc
    src/storage/disk_manager.cc
    src/storage/buffer_pool.cc
    src/storage/lru_replacer.cc
    src/record/record_page.cc
    src/record/record_manager.cc
    src/index/bplus_tree.cc
    src/index/bplus_internal_page.cc
    src/index/bplus_leaf_page.cc
)

target_include_directories(vl_storage PUBLIC src)

enable_testing()

add_executable(record_page_test tests/record_page_test.cc)
target_link_libraries(record_page_test PRIVATE vl_storage)

add_test(NAME record_page_test COMMAND record_page_test)

add_executable(disk_manager_test tests/disk_manager_test.cc)
target_link_libraries(disk_manager_test PRIVATE vl_storage)

add_test(NAME disk_manager_test COMMAND disk_manager_test)

add_executable(buffer_pool_test tests/buffer_pool_test.cc)
target_link_libraries(buffer_pool_test PRIVATE vl_storage)

add_test(NAME buffer_pool_test COMMAND buffer_pool_test)

add_executable(database_test tests/database_test.cc)
target_link_libraries(database_test PRIVATE vl_storage)
add_test(NAME database_test COMMAND database_test)

add_executable(storage_failure_test tests/storage_failure_test.cc)
target_link_libraries(storage_failure_test PRIVATE vl_storage)
add_test(NAME storage_failure_test COMMAND storage_failure_test)

add_executable(database_record_test tests/database_record_test.cc)
target_link_libraries(database_record_test PRIVATE vl_storage)
add_test(NAME database_record_test COMMAND database_record_test)

add_executable(bplus_tree_test tests/bplus_tree_test.cc)
target_link_libraries(bplus_tree_test PRIVATE vl_storage)
add_test(NAME bplus_tree_test COMMAND bplus_tree_test)

add_executable(database_bench benchmarks/database_bench.cc)
target_link_libraries(database_bench PRIVATE vl_storage)
target_compile_definitions(database_bench PRIVATE VL_BUILD_TYPE="$<CONFIG>")
add_test(NAME database_bench_smoke COMMAND database_bench --records 400 --pool 1 --repeats 1)
add_test(NAME database_bench_invalid COMMAND database_bench --records 0)
set_tests_properties(database_bench_invalid PROPERTIES WILL_FAIL TRUE)

add_executable(vl_tree main.cc)
target_link_libraries(vl_tree PRIVATE vl_storage)

add_executable(key_value_store_test tests/key_value_store_test.cc)
target_link_libraries(key_value_store_test PRIVATE vl_storage)
add_test(NAME key_value_store_test COMMAND key_value_store_test)
add_test(NAME cli_test COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:vl_tree> -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_test.cmake)

add_executable(wal_test tests/wal_test.cc)
target_link_libraries(wal_test PRIVATE vl_storage)
add_test(NAME wal_test COMMAND wal_test)
