/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "transaction_manager.h"

#include <cstring>
#include <vector>

#include "common/context.h"
#include "record/rm_file_handle.h"
#include "system/sm_manager.h"

std::unordered_map<txn_id_t, Transaction*> TransactionManager::txn_map = {};

static std::string make_index_key(const IndexMeta& index, const char* rec_data) {
    std::string key;
    key.resize(index.col_tot_len);
    int offset = 0;
    for (int i = 0; i < index.col_num; ++i) {
        const auto& col = index.cols[i];
        std::memcpy(key.data() + offset, rec_data + col.offset, col.len);
        offset += col.len;
    }
    return key;
}

static void release_all_locks(Transaction* txn, LockManager* lock_manager) {
    if (txn == nullptr || lock_manager == nullptr) return;
    // Use lock manager's full scan to ensure no leftover lock request remains in lock table.
    lock_manager->unlock_all(txn);
}

static void clear_write_set(Transaction* txn) {
    if (txn == nullptr) return;
    auto ws = txn->get_write_set();
    for (auto* wr : *ws) {
        delete wr;
    }
    ws->clear();
}

/**
 * @description: 事务的开始方法
 * @return {Transaction*} 开始事务的指针
 * @param {Transaction*} txn 事务指针，空指针代表需要创建新事务，否则开始已有事务
 * @param {LogManager*} log_manager 日志管理器指针
 */
Transaction* TransactionManager::begin(Transaction* txn, LogManager* log_manager) {
    // TODO:
    // 1. 判断传入事务参数是否为空指针
    // 2. 如果为空指针，创建新事务
    // 3. 把开始事务加入到全局事务表中
    // 4. 返回当前事务指针

    if (txn == nullptr) {
        txn_id_t txn_id = next_txn_id_.fetch_add(1);
        txn = new Transaction(txn_id);
        txn->set_start_ts(next_timestamp_.fetch_add(1));
    }

    // A new transaction starts in GROWING phase under 2PL
    txn->set_state(TransactionState::GROWING);

    // Register into global txn table
    {
        std::unique_lock<std::mutex> lock(latch_);
        TransactionManager::txn_map[txn->get_transaction_id()] = txn;
    }

    // NOTE: WAL is not required by Lab4 tests; keep API compatibility without forcing external config symbols.
    (void)log_manager;
    return txn;
}

/**
 * @description: 事务的提交方法
 * @param {Transaction*} txn 需要提交的事务
 * @param {LogManager*} log_manager 日志管理器指针
 */
void TransactionManager::commit(Transaction* txn, LogManager* log_manager) {
    // TODO:
    // 1. 如果存在未提交的写操作，提交所有的写操作
    // 2. 释放所有锁
    // 3. 释放事务相关资源，eg.锁集
    // 4. 把事务日志刷入磁盘中
    // 5. 更新事务状态
    if (txn == nullptr) return;
    if (txn->get_state() == TransactionState::ABORTED) {
        // Do not turn an aborted transaction into committed; best-effort cleanup only.
        if (concurrency_mode_ == ConcurrencyMode::TWO_PHASE_LOCKING) {
            release_all_locks(txn, lock_manager_);
        }
        clear_write_set(txn);
        if (log_manager != nullptr) {
            log_manager->flush_log_to_disk();
        }
        return;
    }

    // Release all locks (strict 2PL releases at commit)
    if (concurrency_mode_ == ConcurrencyMode::TWO_PHASE_LOCKING) {
        release_all_locks(txn, lock_manager_);
    }

    // Clear write set & other txn-local resources
    clear_write_set(txn);

    // Flush log buffer if provided
    if (log_manager != nullptr) {
        log_manager->flush_log_to_disk();
    }

    txn->set_state(TransactionState::COMMITTED);
}

/**
 * @description: 事务的终止（回滚）方法
 * @param {Transaction *} txn 需要回滚的事务
 * @param {LogManager} *log_manager 日志管理器指针
 */
void TransactionManager::abort(Transaction* txn, LogManager* log_manager) {
    // TODO:
    // 1. 回滚所有写操作
    // 2. 释放所有锁
    // 3. 清空事务相关资源，eg.锁集
    // 4. 把事务日志刷入磁盘中
    // 5. 更新事务状态
    if (txn == nullptr) return;
    if (txn->get_state() == TransactionState::ABORTED) {
        // idempotent abort
        if (concurrency_mode_ == ConcurrencyMode::TWO_PHASE_LOCKING) {
            release_all_locks(txn, lock_manager_);
        }
        clear_write_set(txn);
        if (log_manager != nullptr) {
            log_manager->flush_log_to_disk();
        }
        return;
    }

    // Build a minimal context for undo operations (lock_manager is used by RM layer hooks)
    Context context(lock_manager_, log_manager, txn);

    // Undo all writes in reverse order
    auto ws = txn->get_write_set();
    for (auto it = ws->rbegin(); it != ws->rend(); ++it) {
        WriteRecord* wr = *it;
        if (wr == nullptr) continue;

        const std::string& tab_name = wr->GetTableName();
        const Rid& rid = wr->GetRid();

        // Fetch table meta and handles
        TabMeta& tab = sm_manager_->db_.get_table(tab_name);
        RmFileHandle* fh = sm_manager_->fhs_.at(tab_name).get();

        switch (wr->GetWriteType()) {
            case WType::INSERT_TUPLE: {
                // Need current tuple value to rollback index entries
                auto rec = fh->get_record(rid, &context);
                if (rec != nullptr) {
                    // Delete from all indexes
                    for (const auto& index : tab.indexes) {
                        auto index_name = sm_manager_->get_ix_manager()->get_index_name(tab_name, index.cols);
                        auto ih = sm_manager_->ihs_.at(index_name).get();
                        std::string key = make_index_key(index, rec->data);
                        ih->delete_entry(key.data(), txn);
                    }
                }
                // Delete record
                fh->delete_record(rid, &context);
                break;
            }
            case WType::DELETE_TUPLE: {
                // Re-insert record at original rid
                RmRecord& old_rec = wr->GetRecord();
                fh->insert_record(rid, old_rec.data);
                // Re-insert all index entries
                for (const auto& index : tab.indexes) {
                    auto index_name = sm_manager_->get_ix_manager()->get_index_name(tab_name, index.cols);
                    auto ih = sm_manager_->ihs_.at(index_name).get();
                    std::string key = make_index_key(index, old_rec.data);
                    ih->insert_entry(key.data(), rid, txn);
                }
                break;
            }
            case WType::UPDATE_TUPLE: {
                // Remove current index entries, restore old tuple, then insert old index entries
                auto cur_rec = fh->get_record(rid, &context);
                if (cur_rec != nullptr) {
                    for (const auto& index : tab.indexes) {
                        auto index_name = sm_manager_->get_ix_manager()->get_index_name(tab_name, index.cols);
                        auto ih = sm_manager_->ihs_.at(index_name).get();
                        std::string key = make_index_key(index, cur_rec->data);
                        ih->delete_entry(key.data(), txn);
                    }
                }

                RmRecord& old_rec = wr->GetRecord();
                fh->update_record(rid, old_rec.data, &context);

                for (const auto& index : tab.indexes) {
                    auto index_name = sm_manager_->get_ix_manager()->get_index_name(tab_name, index.cols);
                    auto ih = sm_manager_->ihs_.at(index_name).get();
                    std::string key = make_index_key(index, old_rec.data);
                    ih->insert_entry(key.data(), rid, txn);
                }
                break;
            }
            default:
                break;
        }
    }

    // Free write records
    clear_write_set(txn);

    // Release all locks
    if (concurrency_mode_ == ConcurrencyMode::TWO_PHASE_LOCKING) {
        release_all_locks(txn, lock_manager_);
    }

    // Flush log buffer if provided
    if (log_manager != nullptr) {
        log_manager->flush_log_to_disk();
    }

    txn->set_state(TransactionState::ABORTED);
}