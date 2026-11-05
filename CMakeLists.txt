cmake_minimum_required(VERSION 3.16)
project(VLTreeData LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Let editor language servers use the same flags and include paths as the build.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(vl_storage
    src/db/database.cc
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
