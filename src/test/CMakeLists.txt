# GoogleTest单元测试。使用ctest运行全部测试；它们在各自的目录中执行，因此可以并行：ctest -j8
foreach(source storage/disk_manager_test storage/lru_replacer_test storage/buffer_pool_manager_test
               storage/buffer_pool_extra_test
               storage/record_manager_test index/b_plus_tree_insert_test index/b_plus_tree_delete_test
               index/b_plus_tree_concurrent_test index/b_plus_tree_extra_test transaction/lock_manager_test)
    get_filename_component(name ${source} NAME)
    add_executable(${name} ${source}.cpp)
    target_link_libraries(${name} rmdb_core gtest_main)
    set(dir ${CMAKE_BINARY_DIR}/unit_test/${name})
    file(MAKE_DIRECTORY ${dir})
    add_test(NAME ${name} COMMAND ${name} WORKING_DIRECTORY ${dir})
endforeach()

# SQL测试与端到端测试，通过启动真正的服务端进行
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    add_test(NAME sql_test COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_sql_tests.py
                                   --build ${CMAKE_BINARY_DIR})
    add_test(NAME e2e_test COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/e2e_test.py
                                   --build ${CMAKE_BINARY_DIR})
endif()
