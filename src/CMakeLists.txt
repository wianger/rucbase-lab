# 除main函数以外的全部代码
find_package(BISON 3.2 REQUIRED)
find_package(FLEX REQUIRED)
find_package(Threads REQUIRED)

# 生成的代码放在构建目录中，不修改源码目录
bison_target(yacc parser/yacc.y ${CMAKE_CURRENT_BINARY_DIR}/yacc.tab.cpp
        DEFINES_FILE ${CMAKE_CURRENT_BINARY_DIR}/yacc.tab.h)
flex_target(lex parser/lex.l ${CMAKE_CURRENT_BINARY_DIR}/lex.yy.cpp)
add_flex_bison_dependency(lex yacc)

add_library(rmdb_core STATIC
        ${BISON_yacc_OUTPUT_SOURCE} ${FLEX_lex_OUTPUTS}
        analyze/analyze.cpp
        execution/execution_manager.cpp
        index/ix_index_handle.cpp
        index/ix_scan.cpp
        optimizer/planner.cpp
        record/rm_file_handle.cpp
        record/rm_scan.cpp
        replacer/lru_replacer.cpp
        storage/buffer_pool_manager.cpp
        storage/disk_manager.cpp
        system/sm_manager.cpp
        transaction/concurrency/lock_manager.cpp
        transaction/transaction_manager.cpp)
target_include_directories(rmdb_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} PRIVATE parser ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(rmdb_core PUBLIC Threads::Threads)

add_executable(rmdb rmdb.cpp)
target_link_libraries(rmdb rmdb_core)

add_subdirectory(test)
