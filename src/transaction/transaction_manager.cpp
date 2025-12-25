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

#include <vector>

#include "record/rm_file_handle.h"
#include "system/sm_manager.h"

std::unordered_map<txn_id_t, Transaction*> TransactionManager::txn_map = {};

/**
 * @description: 事务的开始方法
 * @return {Transaction*} 开始事务的指针
 * @param {Transaction*} txn 事务指针，空指针代表需要创建新事务，否则开始已有事务
 * @param {LogManager*} log_manager 日志管理器指针
 */
Transaction* TransactionManager::begin(Transaction* txn, LogManager* log_manager) {
    // Todo:
    // 1. 判断传入事务参数是否为空指针
    // 2. 如果为空指针，创建新事务
    // 3. 把开始事务加入到全局事务表中
    // 4. 返回当前事务指针

    if (txn == nullptr) {
        auto txn_id = next_txn_id_.fetch_add(1);
        txn = new Transaction(txn_id);
        txn->set_start_ts(next_timestamp_.fetch_add(1));
    }

    txn->set_state(TransactionState::GROWING);

    {
        std::unique_lock<std::mutex> lock(latch_);
        TransactionManager::txn_map[txn->get_transaction_id()] = txn;
    }

    // 目前日志中 commit/abort 记录未实现，这里仅在需要时刷盘
    if (log_manager != nullptr) {
        log_manager->flush_log_to_disk();
    }

    return txn;
}

/**
 * @description: 事务的提交方法
 * @param {Transaction*} txn 需要提交的事务
 * @param {LogManager*} log_manager 日志管理器指针
 */
void TransactionManager::commit(Transaction* txn, LogManager* log_manager) {
    if (txn == nullptr) return;

    // 1. 当前系统为 immediate update，写入已生效，无需额外提交写集
    // 2. 释放所有锁（严格 2PL：统一在提交/回滚时释放）
    txn->set_state(TransactionState::SHRINKING);

    // 清理 write_set_
    if (auto ws = txn->get_write_set(); ws != nullptr) {
        for (auto* wr : *ws) {
            delete wr;
        }
        ws->clear();
    }

    // 解锁：拷贝一份，避免遍历时修改集合
    std::vector<LockDataId> locks;
    if (auto ls = txn->get_lock_set(); ls != nullptr) {
        locks.assign(ls->begin(), ls->end());
    }
    for (auto& lid : locks) {
        lock_manager_->unlock(txn, lid);
    }

    // 3. 释放事务相关资源，eg.锁集
    if (auto ls = txn->get_lock_set(); ls != nullptr) {
        ls->clear();
    }

    // 4. 把事务日志刷入磁盘中
    if (log_manager != nullptr) {
        log_manager->flush_log_to_disk();
    }

    // 5. 更新事务状态
    txn->set_state(TransactionState::COMMITTED);
}

/**
 * @description: 事务的终止（回滚）方法
 * @param {Transaction *} txn 需要回滚的事务
 * @param {LogManager} *log_manager 日志管理器指针
 */
void TransactionManager::abort(Transaction* txn, LogManager* log_manager) {
    if (txn == nullptr) return;

    // 1. 回滚所有写操作（逆序回滚）
    // 关键：回滚阶段不能再触发 2PL 的加锁逻辑，否则可能在处理 abort 时二次抛 TransactionAbortException 导致服务进程
    // terminate。 我们在严格 2PL 下本应已持有所有写集涉及的行锁，因此回滚时可跳过加锁。
    try {
        Context ctx(/*lock_mgr*/ nullptr, log_manager, txn);
        auto ws = txn->get_write_set();
        if (ws != nullptr) {
            for (auto it = ws->rbegin(); it != ws->rend(); ++it) {
                WriteRecord* wr = *it;
                if (wr == nullptr) continue;
                const std::string& tab_name = wr->GetTableName();
                auto& tab = sm_manager_->db_.get_table(tab_name);
                auto* fh = sm_manager_->fhs_.at(tab_name).get();

                if (wr->GetWriteType() == WType::INSERT_TUPLE) {
                    // undo insert: delete tuple + delete index entries
                    Rid rid = wr->GetRid();
                    auto rec = fh->get_record(rid, &ctx);
                    for (auto& index : tab.indexes) {
                        auto ih =
                            sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name, index.cols))
                                .get();
                        std::vector<char> key(index.col_tot_len);
                        int off = 0;
                        for (size_t i = 0; i < static_cast<size_t>(index.col_num); ++i) {
                            memcpy(key.data() + off, rec->data + index.cols[i].offset, index.cols[i].len);
                            off += index.cols[i].len;
                        }
                        ih->delete_entry(key.data(), txn);
                    }
                    fh->delete_record(rid, &ctx);
                } else if (wr->GetWriteType() == WType::DELETE_TUPLE) {
                    // undo delete: re-insert tuple at original rid + insert index entries
                    Rid rid = wr->GetRid();
                    auto& old_rec = wr->GetRecord();
                    fh->insert_record(rid, old_rec.data);
                    for (auto& index : tab.indexes) {
                        auto ih =
                            sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name, index.cols))
                                .get();
                        std::vector<char> key(index.col_tot_len);
                        int off = 0;
                        for (size_t i = 0; i < static_cast<size_t>(index.col_num); ++i) {
                            memcpy(key.data() + off, old_rec.data + index.cols[i].offset, index.cols[i].len);
                            off += index.cols[i].len;
                        }
                        ih->insert_entry(key.data(), rid, txn);
                    }
                } else if (wr->GetWriteType() == WType::UPDATE_TUPLE) {
                    // undo update: restore old tuple + fix index entries
                    Rid rid = wr->GetRid();
                    auto cur = fh->get_record(rid, &ctx);
                    // delete index entries for current record
                    for (auto& index : tab.indexes) {
                        auto ih =
                            sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name, index.cols))
                                .get();
                        std::vector<char> key(index.col_tot_len);
                        int off = 0;
                        for (size_t i = 0; i < static_cast<size_t>(index.col_num); ++i) {
                            memcpy(key.data() + off, cur->data + index.cols[i].offset, index.cols[i].len);
                            off += index.cols[i].len;
                        }
                        ih->delete_entry(key.data(), txn);
                    }
                    // restore record
                    auto& old_rec = wr->GetRecord();
                    fh->update_record(rid, old_rec.data, &ctx);
                    // insert index entries for old record
                    for (auto& index : tab.indexes) {
                        auto ih =
                            sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name, index.cols))
                                .get();
                        std::vector<char> key(index.col_tot_len);
                        int off = 0;
                        for (size_t i = 0; i < static_cast<size_t>(index.col_num); ++i) {
                            memcpy(key.data() + off, old_rec.data + index.cols[i].offset, index.cols[i].len);
                            off += index.cols[i].len;
                        }
                        ih->insert_entry(key.data(), rid, txn);
                    }
                }
            }

            // 清理 write_set_（释放 WriteRecord）
            for (auto* wr : *ws) delete wr;
            ws->clear();
        }
    } catch (...) {
        // 回滚过程中出现任何异常：为了保证系统可继续服务，仍然要走完解锁与状态更新。
    }

    // 2. 释放所有锁
    txn->set_state(TransactionState::SHRINKING);
    std::vector<LockDataId> locks;
    if (auto ls = txn->get_lock_set(); ls != nullptr) {
        locks.assign(ls->begin(), ls->end());
    }
    for (auto& lid : locks) {
        lock_manager_->unlock(txn, lid);
    }

    // 3. 清空事务相关资源，eg.锁集
    if (auto ls = txn->get_lock_set(); ls != nullptr) {
        ls->clear();
    }

    // 4. 把事务日志刷入磁盘中
    if (log_manager != nullptr) {
        log_manager->flush_log_to_disk();
    }

    // 5. 更新事务状态
    txn->set_state(TransactionState::ABORTED);
}