/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/context.h"
#include "index/ix.h"
#include "parser/ast.h"
#include "record/rm.h"
#include "sm_meta.h"

/* 系统管理器，负责元数据管理和DDL语句的执行 */
class SmManager {
   public:
    DbMeta db_;                                                           // 当前打开的数据库的元数据
    std::unordered_map<std::string, std::unique_ptr<RmFileHandle>> fhs_;  // 表名 -> 数据文件的句柄

   private:
    DiskManager* disk_manager_;
    RmManager* rm_manager_;
    IxManager* ix_manager_;
    std::unordered_map<std::string, std::unique_ptr<IxIndexHandle>> ihs_;  // 索引文件名 -> 索引文件的句柄
    std::mutex ihs_latch_;  // 保护ihs_，索引文件可能在多个线程执行语句时被首次打开
    std::atomic<bool> incomplete_rollback_{false};

   public:
    SmManager(DiskManager* disk_manager, BufferPoolManager*, RmManager* rm_manager, IxManager* ix_manager)
        : disk_manager_(disk_manager), rm_manager_(rm_manager), ix_manager_(ix_manager) {}

    void create_db(const std::string& db_name);

    void open_db(const std::string& db_name);

    void close_db();

    /* 事务没有完整地回滚，数据已经不一致：关闭时不再视为正常关闭 */
    void report_incomplete_rollback();

    void show_tables(Context* context);

    void desc_table(const std::string& tab_name, Context* context);

    void create_table(const std::string& tab_name, const std::vector<ColDef>& col_defs, Context* context);

    void drop_table(const std::string& tab_name, Context* context);

    void create_index(const std::string& tab_name, const std::vector<std::string>& col_names, Context* context);

    void drop_index(const std::string& tab_name, const std::vector<std::string>& col_names, Context* context);

    // 索引访问与维护
    IxIndexHandle* get_index_handle(const std::string& tab_name, const IndexMeta& index);

    void insert_index_entries(const std::string& tab_name, const char* record, const Rid& rid, Context* context,
                              const char* old_record = nullptr);

    void delete_index_entries(const std::string& tab_name, const char* record, const Rid& rid, Context* context,
                              const char* new_record = nullptr);

    void undo_index_insert(const std::string& tab_name, const char* record, const Rid& rid, Context* context,
                           const char* old_record = nullptr);

    void undo_index_delete(const std::string& tab_name, const char* record, const Rid& rid, Context* context);

   private:
    void flush_meta();

    void remove_stale_file(const std::string& file_name);

    void close_index_handle(const std::string& tab_name, const IndexMeta& index);

    template <typename F>
    void for_each_changed_index(const std::string& tab_name, const char* record, const char* other_record, F f);
};
