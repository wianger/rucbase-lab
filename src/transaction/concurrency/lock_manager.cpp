/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "lock_manager.h"

namespace {

using LockMode = LockManager::LockMode;

inline bool is_record_lock_mode(LockMode mode) {
    return mode == LockMode::SHARED || mode == LockMode::EXLUCSIVE;
}

inline bool is_table_lock_mode(LockMode mode) {
    return mode == LockMode::SHARED || mode == LockMode::EXLUCSIVE || mode == LockMode::INTENTION_SHARED ||
           mode == LockMode::INTENTION_EXCLUSIVE || mode == LockMode::S_IX;
}

inline bool is_gap_lock_mode(LockMode mode) {
    return mode == LockMode::GAP_SHARED || mode == LockMode::INSERT_INTENTION;
}

inline bool compatible_record(LockMode req, LockMode held) {
    // Record locks: S compatible with S; X conflicts with any.
    if (!is_record_lock_mode(req) || !is_record_lock_mode(held)) return false;
    if (req == LockMode::SHARED && held == LockMode::SHARED) return true;
    return false;
}

inline bool compatible_gap(LockMode req, LockMode held) {
    // InnoDB-style: gap shared locks conflict with insert intention; insert intention locks are compatible with each other.
    if (!is_gap_lock_mode(req) || !is_gap_lock_mode(held)) return false;
    if (req == LockMode::GAP_SHARED && held == LockMode::GAP_SHARED) return true;
    if (req == LockMode::INSERT_INTENTION && held == LockMode::INSERT_INTENTION) return true;
    return false;
}

inline bool compatible_table(LockMode req, LockMode held) {
    // Multi-granularity table locks (IS/IX/S/SIX/X), standard compatibility matrix:
    //      IS   IX   S   SIX   X
    // IS    Y    Y   Y    Y    N
    // IX    Y    Y   N    N    N
    // S     Y    N   Y    N    N
    // SIX   Y    N   N    N    N
    // X     N    N   N    N    N
    if (!is_table_lock_mode(req) || !is_table_lock_mode(held)) return false;
    if (req == LockMode::EXLUCSIVE || held == LockMode::EXLUCSIVE) return false;

    if (req == LockMode::INTENTION_SHARED) {
        // IS is compatible with everything except X (handled above)
        return true;
    }
    if (req == LockMode::INTENTION_EXCLUSIVE) {
        return held == LockMode::INTENTION_SHARED || held == LockMode::INTENTION_EXCLUSIVE;
    }
    if (req == LockMode::SHARED) {
        return held == LockMode::INTENTION_SHARED || held == LockMode::SHARED;
    }
    if (req == LockMode::S_IX) {
        return held == LockMode::INTENTION_SHARED;
    }
    return false;
}

inline bool compatible(LockDataType type, LockMode req, LockMode held) {
    if (type == LockDataType::RECORD) return compatible_record(req, held);
    if (type == LockDataType::TABLE) return compatible_table(req, held);
    if (type == LockDataType::GAP) return compatible_gap(req, held);
    return false;
}

inline bool sufficient_record(LockMode held, LockMode req) {
    if (held == LockMode::EXLUCSIVE) return true;
    return held == req;
}

inline bool sufficient_table(LockMode held, LockMode req) {
    if (held == LockMode::EXLUCSIVE) return true;
    if (held == req) return true;
    switch (req) {
        case LockMode::INTENTION_SHARED:
            return true;  // any table lock implies IS
        case LockMode::INTENTION_EXCLUSIVE:
            return held == LockMode::INTENTION_EXCLUSIVE || held == LockMode::S_IX;
        case LockMode::SHARED:
            return held == LockMode::SHARED || held == LockMode::S_IX;
        case LockMode::S_IX:
            return held == LockMode::S_IX;
        case LockMode::EXLUCSIVE:
            return held == LockMode::EXLUCSIVE;
        default:
            return false;
    }
}

inline bool sufficient(LockDataType type, LockMode held, LockMode req) {
    if (type == LockDataType::RECORD) return sufficient_record(held, req);
    if (type == LockDataType::TABLE) return sufficient_table(held, req);
    if (type == LockDataType::GAP) return held == req;
    return false;
}

}  // namespace

bool LockManager::lock_impl(Transaction* txn, const LockDataId& lock_data_id, LockMode lock_mode) {
    if (txn == nullptr) return false;

    // 2PL: cannot acquire new locks after releasing (SHRINKING)
    if (txn->get_state() == TransactionState::SHRINKING) {
        throw TransactionAbortException(txn->get_transaction_id(), AbortReason::LOCK_ON_SHIRINKING);
    }
    if (txn->get_state() == TransactionState::DEFAULT) {
        txn->set_state(TransactionState::GROWING);
    }

    std::unique_lock<std::mutex> lock(latch_);
    auto& queue = lock_table_[lock_data_id];

    // If the txn already has a granted lock on this object, check if it's sufficient or needs upgrade.
    for (auto& req : queue.request_queue_) {
        if (req.txn_id_ != txn->get_transaction_id()) continue;
        if (req.granted_ && sufficient(lock_data_id.type_, req.lock_mode_, lock_mode)) {
            txn->get_lock_set()->insert(lock_data_id);
            return true;
        }

        // Upgrade path (no-wait): abort immediately if conflicts exist.
        for (const auto& other : queue.request_queue_) {
            if (!other.granted_) continue;
            if (other.txn_id_ == txn->get_transaction_id()) continue;
            if (!compatible(lock_data_id.type_, lock_mode, other.lock_mode_)) {
                throw TransactionAbortException(txn->get_transaction_id(), AbortReason::DEADLOCK_PREVENTION);
            }
        }
        req.lock_mode_ = lock_mode;
        req.granted_ = true;
        txn->get_lock_set()->insert(lock_data_id);
        return true;
    }

    // New request (no-wait): check compatibility with granted locks
    for (const auto& other : queue.request_queue_) {
        if (!other.granted_) continue;
        if (other.txn_id_ == txn->get_transaction_id()) continue;
        if (!compatible(lock_data_id.type_, lock_mode, other.lock_mode_)) {
            throw TransactionAbortException(txn->get_transaction_id(), AbortReason::DEADLOCK_PREVENTION);
        }
    }

    queue.request_queue_.emplace_back(txn->get_transaction_id(), lock_mode);
    queue.request_queue_.back().granted_ = true;
    txn->get_lock_set()->insert(lock_data_id);
    return true;
}

/**
 * @description: 申请行级共享锁
 * @return {bool} 加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {Rid&} rid 加锁的目标记录ID 记录所在的表的fd
 * @param {int} tab_fd
 */
bool LockManager::lock_shared_on_record(Transaction* txn, const Rid& rid, int tab_fd) {
    LockDataId lock_id(tab_fd, rid, LockDataType::RECORD);
    return lock_impl(txn, lock_id, LockMode::SHARED);
}

/**
 * @description: 申请行级排他锁
 * @return {bool} 加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {Rid&} rid 加锁的目标记录ID
 * @param {int} tab_fd 记录所在的表的fd
 */
bool LockManager::lock_exclusive_on_record(Transaction* txn, const Rid& rid, int tab_fd) {
    LockDataId lock_id(tab_fd, rid, LockDataType::RECORD);
    return lock_impl(txn, lock_id, LockMode::EXLUCSIVE);
}

/**
 * @description: 申请表级读锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_shared_on_table(Transaction* txn, int tab_fd) {
    LockDataId lock_id(tab_fd, LockDataType::TABLE);
    return lock_impl(txn, lock_id, LockMode::SHARED);
}

/**
 * @description: 申请表级写锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_exclusive_on_table(Transaction* txn, int tab_fd) {
    LockDataId lock_id(tab_fd, LockDataType::TABLE);
    return lock_impl(txn, lock_id, LockMode::EXLUCSIVE);
}

/**
 * @description: 申请表级意向读锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_IS_on_table(Transaction* txn, int tab_fd) {
    LockDataId lock_id(tab_fd, LockDataType::TABLE);
    return lock_impl(txn, lock_id, LockMode::INTENTION_SHARED);
}

/**
 * @description: 申请表级意向写锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_IX_on_table(Transaction* txn, int tab_fd) {
    LockDataId lock_id(tab_fd, LockDataType::TABLE);
    return lock_impl(txn, lock_id, LockMode::INTENTION_EXCLUSIVE);
}

/**
 * @description: 释放锁
 * @return {bool} 返回解锁是否成功
 * @param {Transaction*} txn 要释放锁的事务对象指针
 * @param {LockDataId} lock_data_id 要释放的锁ID
 */
bool LockManager::unlock(Transaction* txn, LockDataId lock_data_id) {
    if (txn == nullptr) return false;

    std::unique_lock<std::mutex> lock(latch_);
    auto it = lock_table_.find(lock_data_id);
    if (it == lock_table_.end()) return false;

    auto& queue = it->second;
    for (auto req_it = queue.request_queue_.begin(); req_it != queue.request_queue_.end(); ++req_it) {
        if (req_it->txn_id_ != txn->get_transaction_id()) continue;
        queue.request_queue_.erase(req_it);
        break;
    }
    if (queue.request_queue_.empty()) {
        lock_table_.erase(it);
    }
    lock.unlock();

    // Update txn lock set
    txn->get_lock_set()->erase(lock_data_id);
    if (txn->get_state() == TransactionState::GROWING) {
        txn->set_state(TransactionState::SHRINKING);
    }
    return true;
}

bool LockManager::unlock_all(Transaction* txn) {
    if (txn == nullptr) return false;
    std::unique_lock<std::mutex> lock(latch_);
    for (auto it = lock_table_.begin(); it != lock_table_.end();) {
        auto& queue = it->second;
        for (auto req_it = queue.request_queue_.begin(); req_it != queue.request_queue_.end();) {
            if (req_it->txn_id_ == txn->get_transaction_id()) {
                req_it = queue.request_queue_.erase(req_it);
            } else {
                ++req_it;
            }
        }
        if (queue.request_queue_.empty()) {
            it = lock_table_.erase(it);
        } else {
            ++it;
        }
    }
    lock.unlock();

    // Update txn lock set
    txn->get_lock_set()->clear();
    if (txn->get_state() == TransactionState::GROWING) {
        txn->set_state(TransactionState::SHRINKING);
    }
    return true;
}

bool LockManager::lock_shared_on_gap(Transaction* txn, const LockDataId& gap_id) {
    assert(gap_id.type_ == LockDataType::GAP);
    return lock_impl(txn, gap_id, LockMode::GAP_SHARED);
}

bool LockManager::lock_insert_intention_on_gap(Transaction* txn, const LockDataId& gap_id) {
    assert(gap_id.type_ == LockDataType::GAP);
    return lock_impl(txn, gap_id, LockMode::INSERT_INTENTION);
}