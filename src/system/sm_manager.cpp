/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "sm_manager.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>

#include "record_printer.h"

namespace {

/* 从记录中按顺序取出索引字段，拼接为索引键 */
std::vector<char> make_index_key(const IndexMeta& index, const char* record) {
    std::vector<char> key(index.col_tot_len);
    int offset = 0;
    for (auto& col : index.cols) {
        memcpy(key.data() + offset, record + col.offset, col.len);
        offset += col.len;
    }
    return key;
}

/* DDL也会在单元测试中脱离事务执行，此时不需要加锁 */
bool has_txn(Context* context) { return context != nullptr && context->txn_ != nullptr; }

}  // namespace

/**
 * @description: 创建数据库，所有的数据库相关文件都放在数据库同名文件夹下
 */
void SmManager::create_db(const std::string& db_name) {
    disk_manager_->create_dir(db_name);
    std::ofstream(std::filesystem::path(db_name) / DB_META_NAME) << DbMeta{};
}

/**
 * @description: 打开数据库，进入数据库对应的文件夹，并加载数据库元数据和相关文件
 */
void SmManager::open_db(const std::string& db_name) {
    if (chdir(db_name.c_str()) < 0) {
        throw UnixError();
    }
    // 两个服务端同时写入会损坏数据，因此独占数据库目录。文件锁在进程结束时由操作系统释放
    if (flock(open(".", O_RDONLY | O_CLOEXEC), LOCK_EX | LOCK_NB) < 0) {
        throw InternalError("Database is being used by another server: " + db_name);
    }
    if (disk_manager_->is_file(DiskManager::UNCLEAN_MARKER)) {
        throw InternalError(
            "Database was not closed cleanly and its data may be inconsistent. To open it anyway, delete " + db_name +
            "/" + DiskManager::UNCLEAN_MARKER);
    }
    std::ifstream ifs(DB_META_NAME);
    if (!(ifs >> db_)) {
        throw InternalError("Database is corrupted: cannot read " + DB_META_NAME);
    }
    for (auto& [tab_name, tab] : db_.tabs) {
        auto it = fhs_.emplace(tab_name, rm_manager_->open_file(tab_name)).first;
        rm_manager_->check_file(it->second.get());
        for (auto& index : tab.indexes) {
            ix_manager_->check_index(get_index_handle(tab_name, index));
        }
    }
}

/**
 * @description: 把数据库相关的元数据刷入磁盘中
 */
void SmManager::flush_meta() {
    // 先写入临时文件再原子地替换：写入中途失败（例如磁盘已满）时，原来的元数据保持完整
    const std::string tmp_name = DB_META_NAME + ".tmp";
    std::ofstream ofs(tmp_name);
    ofs << db_;
    ofs.close();
    if (!ofs || rename(tmp_name.c_str(), DB_META_NAME.c_str()) < 0) {
        throw UnixError();
    }
}

/**
 * @description: 关闭数据库并把数据落盘
 */
void SmManager::close_db() {
    std::string failed;
    // 某个文件写入失败（例如磁盘已满）时，继续保存其余的文件
    auto save = [&](const std::string& name, auto close) {
        try {
            close();
        } catch (RMDBError& e) {
            failed += "\n  " + name + ": " + e.what();
        }
    };
    save(DB_META_NAME, [&] { flush_meta(); });
    for (auto& entry : fhs_) {
        save(entry.first, [&] { rm_manager_->close_file(entry.second.get()); });
    }
    for (auto& entry : ihs_) {
        save(entry.first, [&] { ix_manager_->close_index(entry.second.get()); });
    }
    if (incomplete_rollback_) {
        failed += "\n  some transactions were not rolled back completely";
    }
    if (!failed.empty()) {
        throw InternalError("Failed to save the database:" + failed);
    }
    disk_manager_->clear_unclean();
}

void SmManager::report_incomplete_rollback() {
    incomplete_rollback_ = true;
    try {
        disk_manager_->mark_unclean();
    } catch (RMDBError& e) {
        std::cerr << e.what() << std::endl;  // 关闭数据库时仍然会报告错误
    }
}

/**
 * @description: 显示所有的表，结果同时写入output.txt
 */
void SmManager::show_tables(Context* context) {
    RecordPrinter printer(1, context);
    printer.print_header({"Tables"});
    std::string output = output_line({"Tables"});
    for (auto& [tab_name, _] : db_.tabs) {
        printer.print_record({tab_name});
        output += output_line({tab_name});
    }
    printer.print_separator();
    std::ofstream("output.txt", std::ios::app) << output;
}

/**
 * @description: 显示表的字段
 */
void SmManager::desc_table(const std::string& tab_name, Context* context) {
    const TabMeta& tab = db_.get_table(tab_name);
    RecordPrinter printer(3, context);
    printer.print_header({"Field", "Type", "Index"});
    for (auto& col : tab.cols) {
        const bool indexed = std::any_of(tab.indexes.begin(), tab.indexes.end(), [&](const IndexMeta& index) {
            const auto names = index.col_names();
            return std::count(names.begin(), names.end(), col.name) > 0;
        });
        printer.print_record({col.name, coltype2str(col.type), indexed ? "YES" : "NO"});
    }
    printer.print_separator();
}

/**
 * @description: 创建表
 * @param {string&} tab_name 表的名称
 * @param {vector<ColDef>&} col_defs 表的字段
 * @param {Context*} context
 */
void SmManager::create_table(const std::string& tab_name, const std::vector<ColDef>& col_defs, Context* context) {
    if (db_.tabs.count(tab_name)) {
        throw TableExistsError(tab_name);
    }
    // Create table meta
    int curr_offset = 0;
    TabMeta tab;
    tab.name = tab_name;
    std::set<std::string> col_names;
    for (auto& col_def : col_defs) {
        if (!col_names.insert(col_def.name).second) {
            throw InternalError("Duplicate column name: " + col_def.name);
        }
        if (col_def.len <= 0 || col_def.len > RM_MAX_RECORD_SIZE) {  // 同时避免curr_offset溢出
            throw InvalidColLengthError(col_def.len);
        }
        tab.cols.push_back({tab_name, col_def.name, col_def.type, col_def.len, curr_offset});
        curr_offset += col_def.len;
    }
    remove_stale_file(tab_name);
    rm_manager_->create_file(tab_name, curr_offset);
    fhs_.emplace(tab_name, rm_manager_->open_file(tab_name));
    db_.tabs[tab_name] = tab;
    flush_meta();
}

/**
 * @description: 删除表
 * @param {string&} tab_name 表的名称
 * @param {Context*} context
 */
void SmManager::drop_table(const std::string& tab_name, Context* context) {
    TabMeta& tab = db_.get_table(tab_name);
    RmFileHandle* fh = fhs_.at(tab_name).get();
    if (has_txn(context)) {
        context->lock_mgr_->lock_exclusive_on_table(context->txn_, fh->GetFd());
        // DDL不支持回滚：表被删除后，当前事务之前对它的写操作也不再需要撤销
        std::erase_if(context->txn_->get_write_set(),
                      [&](const WriteRecord& record) { return record.tab_name == tab_name; });
    }
    // 先更新元数据再删除文件：中途失败时只会残留无用的文件，而不会使元数据引用不存在的文件
    const std::vector<IndexMeta> indexes = std::move(tab.indexes);
    for (auto& index : indexes) {
        close_index_handle(tab_name, index);
    }
    rm_manager_->close_file(fh);
    fhs_.erase(tab_name);
    db_.tabs.erase(tab_name);
    flush_meta();
    for (auto& index : indexes) {
        ix_manager_->destroy_index(tab_name, index.col_names());
    }
    rm_manager_->destroy_file(tab_name);
}

/**
 * @description: 创建索引，并为表中已有的记录建立索引项
 * @param {string&} tab_name 表的名称
 * @param {vector<string>&} col_names 索引包含的字段名称
 * @param {Context*} context
 * @note 索引是唯一索引，已有记录中存在重复键时创建失败
 */
void SmManager::create_index(const std::string& tab_name, const std::vector<std::string>& col_names, Context* context) {
    TabMeta& tab = db_.get_table(tab_name);
    const std::string index_name = IxManager::get_index_name(tab_name, col_names);
    if (tab.find_index(col_names) != tab.indexes.end()) {
        throw IndexExistsError(index_name);
    }
    IndexMeta index;
    if (std::set<std::string>(col_names.begin(), col_names.end()).size() != col_names.size()) {
        throw InternalError("Duplicate column in index");
    }
    for (auto& col_name : col_names) {
        auto col = std::find_if(tab.cols.begin(), tab.cols.end(), [&](auto& c) { return c.name == col_name; });
        if (col == tab.cols.end()) {
            throw ColumnNotFoundError(col_name);
        }
        index.cols.push_back(*col);
        index.col_tot_len += col->len;
    }
    RmFileHandle* fh = fhs_.at(tab_name).get();
    if (has_txn(context)) {
        // DDL不支持回滚，如果事务之后回滚了对该表的修改，恢复的记录可能与索引中的键重复
        for (auto& record : context->txn_->get_write_set()) {
            if (record.tab_name == tab_name) {
                throw InternalError("Cannot create index: table has uncommitted changes: " + tab_name);
            }
        }
        // 只读取表中的数据，阻止其他事务的写操作即可
        context->lock_mgr_->lock_shared_on_table(context->txn_, fh->GetFd());
    }

    remove_stale_file(index_name);
    ix_manager_->create_index(tab_name, index);
    bool duplicate = false;
    {
        auto ih = ix_manager_->open_index(tab_name, col_names);
        for (RmScan scan(fh); !scan.is_end() && !duplicate; scan.next()) {
            auto record = fh->get_record(scan.rid(), nullptr);
            auto key = make_index_key(index, record->data);
            duplicate = ih->insert_entry(key.data(), scan.rid(), static_cast<Transaction*>(nullptr)) == IX_NO_PAGE;
        }
        // 建立完成后关闭文件使索引落盘，首次使用时由get_index_handle重新打开。官方单元测试会自行打开该文件，因此不能一直保持打开
        ix_manager_->close_index(ih.get());
    }
    if (duplicate) {
        ix_manager_->destroy_index(tab_name, col_names);
        throw DuplicateKeyError(index_name);
    }
    tab.indexes.push_back(std::move(index));
    flush_meta();
}

/**
 * @description: 删除索引
 * @param {string&} tab_name 表名称
 * @param {vector<string>&} col_names 索引包含的字段名称
 * @param {Context*} context
 */
void SmManager::drop_index(const std::string& tab_name, const std::vector<std::string>& col_names, Context* context) {
    TabMeta& tab = db_.get_table(tab_name);
    auto index = tab.find_index(col_names);
    if (index == tab.indexes.end()) {
        throw IndexNotFoundError(IxManager::get_index_name(tab_name, col_names));
    }
    if (has_txn(context)) {
        // 其他事务可能依赖该索引上的间隙锁避免幻读，因此需要等价于独占整张表
        context->lock_mgr_->lock_exclusive_on_table(context->txn_, fhs_.at(tab_name)->GetFd());
    }
    close_index_handle(tab_name, *index);
    tab.indexes.erase(index);
    flush_meta();
    ix_manager_->destroy_index(tab_name, col_names);
}

/**
 * @description: 获取索引句柄，索引文件尚未打开时将其打开
 */
IxIndexHandle* SmManager::get_index_handle(const std::string& tab_name, const IndexMeta& index) {
    const auto col_names = index.col_names();
    std::scoped_lock lock{ihs_latch_};
    auto& ih = ihs_[IxManager::get_index_name(tab_name, col_names)];
    if (ih == nullptr) {
        ih = ix_manager_->open_index(tab_name, col_names);
    }
    return ih.get();
}

void SmManager::close_index_handle(const std::string& tab_name, const IndexMeta& index) {
    std::scoped_lock lock{ihs_latch_};
    auto it = ihs_.find(IxManager::get_index_name(tab_name, index.col_names()));
    if (it != ihs_.end()) {
        ix_manager_->close_index(it->second.get());
        ihs_.erase(it);
    }
}

/**
 * @description: 创建文件之前，清除此前失败的DDL或异常退出残留的同名文件。元数据中没有记录，因此它不属于任何表或索引
 */
void SmManager::remove_stale_file(const std::string& file_name) {
    if (disk_manager_->is_file(file_name)) {
        disk_manager_->destroy_file(file_name);
    }
}

/**
 * @description: 对record的索引键与other_record不同的每个索引，调用f(索引句柄, record的索引键)
 * @param {char*} other_record 更新操作的另一个版本，索引键没有变化的索引会被跳过；插入和删除操作传入nullptr
 */
template <typename F>
void SmManager::for_each_changed_index(const std::string& tab_name, const char* record, const char* other_record, F f) {
    for (auto& index : db_.get_table(tab_name).indexes) {
        auto key = make_index_key(index, record);
        if (other_record == nullptr || key != make_index_key(index, other_record)) {
            f(get_index_handle(tab_name, index), key.data());
        }
    }
}

/* 记录插入或更新（旧记录为old_record）之后，在表的所有索引中插入对应的索引项 */
void SmManager::insert_index_entries(const std::string& tab_name, const char* record, const Rid& rid, Context* context,
                                     const char* old_record) {
    const int tab_fd = fhs_.at(tab_name)->GetFd();
    for_each_changed_index(tab_name, record, old_record,
                           [&](IxIndexHandle* ih, const char* key) { ih->insert_entry(key, rid, tab_fd, context); });
}

/* 记录删除或更新（新记录为new_record）之后，在表的所有索引中删除旧的索引项 */
void SmManager::delete_index_entries(const std::string& tab_name, const char* record, const Rid& rid, Context* context,
                                     const char* new_record) {
    for_each_changed_index(tab_name, record, new_record,
                           [&](IxIndexHandle* ih, const char* key) { ih->delete_entry(key, rid, context); });
}

/* 撤销insert_index_entries，允许只有部分索引被修改过 */
void SmManager::undo_index_insert(const std::string& tab_name, const char* record, const Rid& rid, Context* context,
                                  const char* old_record) {
    for_each_changed_index(tab_name, record, old_record,
                           [&](IxIndexHandle* ih, const char* key) { ih->undo_insert(key, rid, context); });
}

/* 撤销delete_index_entries，允许只有部分索引被修改过 */
void SmManager::undo_index_delete(const std::string& tab_name, const char* record, const Rid& rid, Context* context) {
    for_each_changed_index(tab_name, record, nullptr,
                           [&](IxIndexHandle* ih, const char* key) { ih->undo_delete(key, rid, context); });
}
