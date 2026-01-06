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

#include "record/rm_file_handle.h"
#include "system/sm_manager.h"

std::unordered_map<txn_id_t, Transaction*> TransactionManager::txn_map = {};

namespace {

inline void free_write_set(const std::shared_ptr<std::deque<WriteRecord*>>& write_set) {
    if (write_set == nullptr) return;
    for (auto* wr : *write_set) {
        delete wr;
    }
    write_set->clear();
}

inline void release_all_locks(LockManager* lock_manager, Transaction* txn) {
    if (lock_manager == nullptr || txn == nullptr) return;
    auto lock_set = txn->get_lock_set();
    if (lock_set == nullptr) return;
    // Copy to avoid iterator invalidation if unlock() touches txn->lock_set_.
    std::vector<LockDataId> locks(lock_set->begin(), lock_set->end());
    for (const auto& lid : locks) {
        lock_manager->unlock(txn, lid);
    }
    lock_set->clear();
}

}  // namespace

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
    }
    txn->set_start_ts(next_timestamp_.fetch_add(1));
    txn->set_state(TransactionState::GROWING);

    {
        std::unique_lock<std::mutex> lock(latch_);
        TransactionManager::txn_map[txn->get_transaction_id()] = txn;
    }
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

    // Release all locks (strict 2PL: release at commit).
    release_all_locks(lock_manager_, txn);

    // Clear write set (changes are already applied to storage).
    free_write_set(txn->get_write_set());

    // Flush logs (if implemented).
    if (log_manager != nullptr) {
        log_manager->flush_log_to_disk();
    }

    txn->set_state(TransactionState::COMMITTED);

    // Remove from global txn map and free memory.
    {
        std::unique_lock<std::mutex> lock(latch_);
        auto it = TransactionManager::txn_map.find(txn->get_transaction_id());
        if (it != TransactionManager::txn_map.end()) {
            TransactionManager::txn_map.erase(it);
        }
    }
    delete txn;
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

    // Undo all writes in reverse order.
    auto write_set = txn->get_write_set();
    if (write_set != nullptr) {
        for (auto it = write_set->rbegin(); it != write_set->rend(); ++it) {
            WriteRecord* wr = *it;
            if (wr == nullptr) continue;

            try {
                const std::string& tab_name = wr->GetTableName();
                auto fh_it = sm_manager_->fhs_.find(tab_name);
                if (fh_it == sm_manager_->fhs_.end()) {
                    continue;
                }
                RmFileHandle* fh = fh_it->second.get();
                const Rid rid = wr->GetRid();

                // Index maintenance (best-effort): only if index handles exist in sm_manager_->ihs_.
                auto apply_index_delete = [&](const TabMeta& tab, const char* rec_data) {
                    if (rec_data == nullptr) return;
                    for (const auto& index : tab.indexes) {
                        const std::string ix_name = sm_manager_->get_ix_manager()->get_index_name(tab.name, index.cols);
                        auto ih_it = sm_manager_->ihs_.find(ix_name);
                        if (ih_it == sm_manager_->ihs_.end()) continue;
                        auto* ih = ih_it->second.get();
                        std::unique_ptr<char[]> key = std::make_unique<char[]>(index.col_tot_len);
                        int off = 0;
                        for (int i = 0; i < index.col_num; ++i) {
                            memcpy(key.get() + off, rec_data + index.cols[i].offset, index.cols[i].len);
                            off += index.cols[i].len;
                        }
                        ih->delete_entry(key.get(), txn);
                    }
                };

                auto apply_index_insert = [&](const TabMeta& tab, const char* rec_data) {
                    if (rec_data == nullptr) return;
                    for (const auto& index : tab.indexes) {
                        const std::string ix_name = sm_manager_->get_ix_manager()->get_index_name(tab.name, index.cols);
                        auto ih_it = sm_manager_->ihs_.find(ix_name);
                        if (ih_it == sm_manager_->ihs_.end()) continue;
                        auto* ih = ih_it->second.get();
                        std::unique_ptr<char[]> key = std::make_unique<char[]>(index.col_tot_len);
                        int off = 0;
                        for (int i = 0; i < index.col_num; ++i) {
                            memcpy(key.get() + off, rec_data + index.cols[i].offset, index.cols[i].len);
                            off += index.cols[i].len;
                        }
                        ih->insert_entry(key.get(), rid, txn);
                    }
                };

                TabMeta& tab = sm_manager_->db_.get_table(tab_name);

                switch (wr->GetWriteType()) {
                    case WType::INSERT_TUPLE: {
                        // Delete index entries first, then delete record.
                        auto rec = fh->get_record(rid, nullptr);
                        if (rec != nullptr) {
                            apply_index_delete(tab, rec->data);
                        }
                        fh->delete_record(rid, nullptr);
                        break;
                    }
                    case WType::DELETE_TUPLE: {
                        // Re-insert record then insert index entries.
                        RmRecord& old = wr->GetRecord();
                        fh->insert_record(rid, old.data);
                        apply_index_insert(tab, old.data);
                        break;
                    }
                    case WType::UPDATE_TUPLE: {
                        // Revert index entries if needed: delete new key (current record), insert old key (stored).
                        auto cur = fh->get_record(rid, nullptr);
                        if (cur != nullptr) {
                            apply_index_delete(tab, cur->data);
                        }
                        RmRecord& old = wr->GetRecord();
                        apply_index_insert(tab, old.data);
                        fh->update_record(rid, old.data, nullptr);
                        break;
                    }
                    default:
                        break;
                }
            } catch (...) {
                // Abort should be best-effort and must not throw.
                continue;
            }
        }
    }

    // Release locks and cleanup.
    release_all_locks(lock_manager_, txn);
    free_write_set(txn->get_write_set());

    if (log_manager != nullptr) {
        log_manager->flush_log_to_disk();
    }

    txn->set_state(TransactionState::ABORTED);

    // Remove from global txn map and free memory.
    {
        std::unique_lock<std::mutex> lock(latch_);
        auto it = TransactionManager::txn_map.find(txn->get_transaction_id());
        if (it != TransactionManager::txn_map.end()) {
            TransactionManager::txn_map.erase(it);
        }
    }
    delete txn;
}