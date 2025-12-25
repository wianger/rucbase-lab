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
using GroupLockMode = LockManager::GroupLockMode;

inline GroupLockMode ToGroupMode(LockMode mode) {
    switch (mode) {
        case LockMode::INTENTION_SHARED:
            return GroupLockMode::IS;
        case LockMode::INTENTION_EXCLUSIVE:
            return GroupLockMode::IX;
        case LockMode::SHARED:
            return GroupLockMode::S;
        case LockMode::EXLUCSIVE:
            return GroupLockMode::X;
        case LockMode::S_IX:
            return GroupLockMode::SIX;
        default:
            return GroupLockMode::NON_LOCK;
    }
}

inline bool IsCompatible(LockMode granted, LockMode req) {
    // Multi-granularity compatibility matrix
    // IS: compatible with IS, IX, S, SIX
    // IX: compatible with IS, IX
    // S : compatible with IS, S
    // SIX: compatible with IS
    // X : compatible with none
    switch (granted) {
        case LockMode::INTENTION_SHARED: {
            return req != LockMode::EXLUCSIVE;
        }
        case LockMode::INTENTION_EXCLUSIVE: {
            return (req == LockMode::INTENTION_SHARED || req == LockMode::INTENTION_EXCLUSIVE);
        }
        case LockMode::SHARED: {
            return (req == LockMode::INTENTION_SHARED || req == LockMode::SHARED);
        }
        case LockMode::S_IX: {
            return req == LockMode::INTENTION_SHARED;
        }
        case LockMode::EXLUCSIVE: {
            return false;
        }
        default:
            return true;
    }
}

inline int Strength(LockMode mode) {
    // A total order consistent with the compatibility matrix (used only for choosing "stronger" lock)
    switch (mode) {
        case LockMode::INTENTION_SHARED:
            return 1;
        case LockMode::INTENTION_EXCLUSIVE:
            return 2;
        case LockMode::SHARED:
            return 3;
        case LockMode::S_IX:
            return 4;
        case LockMode::EXLUCSIVE:
            return 5;
        default:
            return 0;
    }
}

inline void RecomputeGroupMode(LockManager::LockRequestQueue& queue) {
    GroupLockMode gm = GroupLockMode::NON_LOCK;
    int best = 0;
    for (auto& req : queue.request_queue_) {
        if (!req.granted_) continue;
        int s = Strength(req.lock_mode_);
        if (s > best) {
            best = s;
            gm = ToGroupMode(req.lock_mode_);
        }
    }
    queue.group_lock_mode_ = gm;
}

inline void EnsureGrowingPhase(Transaction* txn) {
    if (txn == nullptr) return;
    if (txn->get_state() == TransactionState::SHRINKING) {
        throw TransactionAbortException(txn->get_transaction_id(), AbortReason::LOCK_ON_SHIRINKING);
    }
    if (txn->get_state() == TransactionState::DEFAULT) {
        txn->set_state(TransactionState::GROWING);
    }
}

// Generic lock acquisition (no-wait): grant immediately or throw to abort
bool AcquireLockNoWait(std::mutex& latch, std::unordered_map<LockDataId, LockManager::LockRequestQueue>& lock_table,
                       Transaction* txn, const LockDataId& lock_id, LockMode req_mode) {
    EnsureGrowingPhase(txn);
    txn_id_t tid = txn->get_transaction_id();

    std::unique_lock<std::mutex> lk(latch);
    auto& queue = lock_table[lock_id];  // create if not exists

    // If already requested/granted by this txn, consider upgrade
    for (auto& req : queue.request_queue_) {
        if (req.txn_id_ != tid) continue;
        if (!req.granted_) {
            // no-wait: we don't keep waiting requests; treat as conflict
            throw TransactionAbortException(tid, AbortReason::DEADLOCK_PREVENTION);
        }
        if (req.lock_mode_ == req_mode || Strength(req.lock_mode_) >= Strength(req_mode)) {
            // already holds same/stronger lock
            return true;
        }
        // upgrade
        for (auto& other : queue.request_queue_) {
            if (!other.granted_) continue;
            if (other.txn_id_ == tid) continue;
            if (!IsCompatible(other.lock_mode_, req_mode)) {
                throw TransactionAbortException(tid, AbortReason::DEADLOCK_PREVENTION);
            }
        }
        req.lock_mode_ = req_mode;
        req.granted_ = true;
        RecomputeGroupMode(queue);
        return true;
    }

    // Check compatibility with all granted locks by other txns
    for (auto& other : queue.request_queue_) {
        if (!other.granted_) continue;
        if (other.txn_id_ == tid) continue;
        if (!IsCompatible(other.lock_mode_, req_mode)) {
            throw TransactionAbortException(tid, AbortReason::DEADLOCK_PREVENTION);
        }
    }

    // Grant new request
    queue.request_queue_.emplace_back(tid, req_mode);
    queue.request_queue_.back().granted_ = true;
    RecomputeGroupMode(queue);

    // record in txn lock set
    txn->get_lock_set()->insert(lock_id);
    return true;
}

}  // namespace

/**
 * @description: 申请行级共享锁
 * @return {bool} 加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {Rid&} rid 加锁的目标记录ID 记录所在的表的fd
 * @param {int} tab_fd
 */
bool LockManager::lock_shared_on_record(Transaction* txn, const Rid& rid, int tab_fd) {
    LockDataId lock_id(tab_fd, rid, LockDataType::RECORD);
    return AcquireLockNoWait(latch_, lock_table_, txn, lock_id, LockMode::SHARED);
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
    return AcquireLockNoWait(latch_, lock_table_, txn, lock_id, LockMode::EXLUCSIVE);
}

/**
 * @description: 申请表级读锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_shared_on_table(Transaction* txn, int tab_fd) {
    LockDataId lock_id(tab_fd, LockDataType::TABLE);
    return AcquireLockNoWait(latch_, lock_table_, txn, lock_id, LockMode::SHARED);
}

/**
 * @description: 申请表级写锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_exclusive_on_table(Transaction* txn, int tab_fd) {
    LockDataId lock_id(tab_fd, LockDataType::TABLE);
    return AcquireLockNoWait(latch_, lock_table_, txn, lock_id, LockMode::EXLUCSIVE);
}

/**
 * @description: 申请表级意向读锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_IS_on_table(Transaction* txn, int tab_fd) {
    LockDataId lock_id(tab_fd, LockDataType::TABLE);
    return AcquireLockNoWait(latch_, lock_table_, txn, lock_id, LockMode::INTENTION_SHARED);
}

/**
 * @description: 申请表级意向写锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_IX_on_table(Transaction* txn, int tab_fd) {
    LockDataId lock_id(tab_fd, LockDataType::TABLE);
    return AcquireLockNoWait(latch_, lock_table_, txn, lock_id, LockMode::INTENTION_EXCLUSIVE);
}

/**
 * @description: 释放锁
 * @return {bool} 返回解锁是否成功
 * @param {Transaction*} txn 要释放锁的事务对象指针
 * @param {LockDataId} lock_data_id 要释放的锁ID
 */
bool LockManager::unlock(Transaction* txn, LockDataId lock_data_id) {
    if (txn == nullptr) return false;
    txn_id_t tid = txn->get_transaction_id();

    std::unique_lock<std::mutex> lk(latch_);
    auto it = lock_table_.find(lock_data_id);
    if (it == lock_table_.end()) return false;
    auto& queue = it->second;

    bool removed = false;
    for (auto req_it = queue.request_queue_.begin(); req_it != queue.request_queue_.end(); ++req_it) {
        if (req_it->txn_id_ == tid) {
            queue.request_queue_.erase(req_it);
            removed = true;
            break;
        }
    }
    if (!removed) return false;

    RecomputeGroupMode(queue);
    if (queue.request_queue_.empty()) {
        lock_table_.erase(it);
    }

    // update txn lock set and phase
    txn->get_lock_set()->erase(lock_data_id);
    if (txn->get_state() == TransactionState::GROWING) {
        txn->set_state(TransactionState::SHRINKING);
    }
    return true;
}