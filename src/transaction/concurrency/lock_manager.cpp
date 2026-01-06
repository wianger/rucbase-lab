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
using LockRequestQueue = LockManager::LockRequestQueue;

inline bool is_compatible_table(LockMode granted, LockMode requested) {
    // Standard multigranularity compatibility matrix for {IS, IX, S, SIX, X}.
    auto to_group = [](LockMode m) -> GroupLockMode {
        switch (m) {
            case LockMode::INTENTION_SHARED:
                return GroupLockMode::IS;
            case LockMode::INTENTION_EXCLUSIVE:
                return GroupLockMode::IX;
            case LockMode::SHARED:
                return GroupLockMode::S;
            case LockMode::S_IX:
                return GroupLockMode::SIX;
            case LockMode::EXLUCSIVE:
                return GroupLockMode::X;
            default:
                return GroupLockMode::NON_LOCK;
        }
    };
    const auto g = to_group(granted);
    const auto r = to_group(requested);

    if (g == GroupLockMode::NON_LOCK || r == GroupLockMode::NON_LOCK) return true;

    switch (g) {
        case GroupLockMode::IS:
            return r != GroupLockMode::X;
        case GroupLockMode::IX:
            return (r == GroupLockMode::IS || r == GroupLockMode::IX);
        case GroupLockMode::S:
            return (r == GroupLockMode::IS || r == GroupLockMode::S);
        case GroupLockMode::SIX:
            return (r == GroupLockMode::IS);
        case GroupLockMode::X:
            return false;
        default:
            return false;
    }
}

inline bool is_compatible_record(LockMode granted, LockMode requested) {
    // Record locks only use S/X.
    if (granted == LockMode::SHARED && requested == LockMode::SHARED) return true;
    return false;
}

inline bool is_compatible_gap(LockMode granted, LockMode requested) {
    // InnoDB-style: GAP_S conflicts with GAP_IX; GAP_IX compatible with GAP_IX.
    if (granted == LockMode::GAP_SHARED && requested == LockMode::GAP_SHARED) return true;
    if (granted == LockMode::GAP_INSERT_INTENTION && requested == LockMode::GAP_INSERT_INTENTION) return true;
    return false;
}

inline bool is_compatible(LockMode granted, LockMode requested) {
    if ((granted == LockMode::GAP_SHARED || granted == LockMode::GAP_INSERT_INTENTION) &&
        (requested == LockMode::GAP_SHARED || requested == LockMode::GAP_INSERT_INTENTION)) {
        return is_compatible_gap(granted, requested);
    }
    // If either side is intention/SIX, treat as table-level compatibility.
    if (granted == LockMode::INTENTION_SHARED || granted == LockMode::INTENTION_EXCLUSIVE || granted == LockMode::S_IX ||
        requested == LockMode::INTENTION_SHARED || requested == LockMode::INTENTION_EXCLUSIVE ||
        requested == LockMode::S_IX) {
        return is_compatible_table(granted, requested);
    }
    // Otherwise it's S/X, compatible only for S+S.
    return is_compatible_record(granted, requested);
}

inline bool is_stronger_or_equal(LockMode held, LockMode requested) {
    if (held == requested) return true;
    // Gap locks: GAP_SHARED is stronger than insert intention (do NOT downgrade).
    if (held == LockMode::GAP_SHARED && requested == LockMode::GAP_INSERT_INTENTION) return true;
    if (held == LockMode::GAP_SHARED || held == LockMode::GAP_INSERT_INTENTION || requested == LockMode::GAP_SHARED ||
        requested == LockMode::GAP_INSERT_INTENTION) {
        return false;
    }
    // Treat X as strongest, SIX stronger than S/IX, S stronger than IS, IX stronger than IS.
    if (held == LockMode::EXLUCSIVE) return true;
    if (requested == LockMode::EXLUCSIVE) return false;

    if (held == LockMode::S_IX) {
        return requested == LockMode::SHARED || requested == LockMode::INTENTION_EXCLUSIVE ||
               requested == LockMode::INTENTION_SHARED;
    }
    if (requested == LockMode::S_IX) return false;

    if (held == LockMode::SHARED) {
        return requested == LockMode::INTENTION_SHARED;
    }
    if (held == LockMode::INTENTION_EXCLUSIVE) {
        return requested == LockMode::INTENTION_SHARED;
    }
    return false;
}

inline void recompute_group_lock_mode(LockRequestQueue &queue) {
    // Conservative: compute strongest group mode among granted requests.
    GroupLockMode mode = GroupLockMode::NON_LOCK;
    for (const auto &req : queue.request_queue_) {
        if (!req.granted_) continue;
        switch (req.lock_mode_) {
            case LockMode::INTENTION_SHARED:
                if (mode == GroupLockMode::NON_LOCK) mode = GroupLockMode::IS;
                break;
            case LockMode::INTENTION_EXCLUSIVE:
                if (mode == GroupLockMode::NON_LOCK || mode == GroupLockMode::IS) mode = GroupLockMode::IX;
                break;
            case LockMode::SHARED:
                if (mode == GroupLockMode::NON_LOCK || mode == GroupLockMode::IS) mode = GroupLockMode::S;
                break;
            case LockMode::S_IX:
                mode = GroupLockMode::SIX;
                break;
            case LockMode::EXLUCSIVE:
                mode = GroupLockMode::X;
                break;
            default:
                break;
        }
        if (mode == GroupLockMode::X) break;
    }
    queue.group_lock_mode_ = mode;
}

inline void ensure_growing(Transaction *txn) {
    if (txn == nullptr) return;
    if (txn->get_state() == TransactionState::SHRINKING) {
        throw TransactionAbortException(txn->get_transaction_id(), AbortReason::LOCK_ON_SHIRINKING);
    }
    if (txn->get_state() == TransactionState::DEFAULT) {
        txn->set_state(TransactionState::GROWING);
    }
}

bool lock_impl(std::unordered_map<LockDataId, LockRequestQueue> &lock_table, std::mutex &latch, Transaction *txn,
               const LockDataId &lock_id, LockMode requested) {
    if (txn == nullptr) return true;
    ensure_growing(txn);

    std::unique_lock<std::mutex> lk(latch);
    auto &queue = lock_table[lock_id];

    // Check if this txn already has a granted lock on the same resource.
    auto it_self = queue.request_queue_.end();
    for (auto it = queue.request_queue_.begin(); it != queue.request_queue_.end(); ++it) {
        if (it->txn_id_ == txn->get_transaction_id()) {
            it_self = it;
            break;
        }
    }

    if (it_self != queue.request_queue_.end() && it_self->granted_) {
        // Already holds some lock: idempotent or upgrade.
        if (is_stronger_or_equal(it_self->lock_mode_, requested)) {
            // Already sufficient.
            txn->get_lock_set()->insert(lock_id);
            return true;
        }
        // Upgrade path: only if compatible with all other granted locks.
        for (const auto &req : queue.request_queue_) {
            if (!req.granted_) continue;
            if (req.txn_id_ == txn->get_transaction_id()) continue;
            if (!is_compatible(req.lock_mode_, requested)) {
                throw TransactionAbortException(txn->get_transaction_id(), AbortReason::DEADLOCK_PREVENTION);
            }
        }
        it_self->lock_mode_ = requested;
        recompute_group_lock_mode(queue);
        txn->get_lock_set()->insert(lock_id);
        return true;
    }

    // No lock held: check compatibility with all granted locks (no-wait).
    for (const auto &req : queue.request_queue_) {
        if (!req.granted_) continue;
        if (req.txn_id_ == txn->get_transaction_id()) continue;
        if (!is_compatible(req.lock_mode_, requested)) {
            throw TransactionAbortException(txn->get_transaction_id(), AbortReason::DEADLOCK_PREVENTION);
        }
    }

    // Grant immediately.
    queue.request_queue_.emplace_back(txn->get_transaction_id(), requested);
    queue.request_queue_.back().granted_ = true;
    recompute_group_lock_mode(queue);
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
    return lock_impl(lock_table_, latch_, txn, lock_id, LockMode::SHARED);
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
    return lock_impl(lock_table_, latch_, txn, lock_id, LockMode::EXLUCSIVE);
}

/**
 * @description: 申请表级读锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_shared_on_table(Transaction* txn, int tab_fd) {
    LockDataId lock_id(tab_fd, LockDataType::TABLE);
    return lock_impl(lock_table_, latch_, txn, lock_id, LockMode::SHARED);
}

/**
 * @description: 申请表级写锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_exclusive_on_table(Transaction* txn, int tab_fd) {
    LockDataId lock_id(tab_fd, LockDataType::TABLE);
    return lock_impl(lock_table_, latch_, txn, lock_id, LockMode::EXLUCSIVE);
}

/**
 * @description: 申请表级意向读锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_IS_on_table(Transaction* txn, int tab_fd) {
    LockDataId lock_id(tab_fd, LockDataType::TABLE);
    return lock_impl(lock_table_, latch_, txn, lock_id, LockMode::INTENTION_SHARED);
}

/**
 * @description: 申请表级意向写锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_IX_on_table(Transaction* txn, int tab_fd) {
    LockDataId lock_id(tab_fd, LockDataType::TABLE);
    return lock_impl(lock_table_, latch_, txn, lock_id, LockMode::INTENTION_EXCLUSIVE);
}

bool LockManager::lock_shared_on_gap(Transaction* txn, int index_fd, const std::string& gap_key) {
    LockDataId lock_id(index_fd, gap_key);
    return lock_impl(lock_table_, latch_, txn, lock_id, LockMode::GAP_SHARED);
}

bool LockManager::lock_IX_on_gap(Transaction* txn, int index_fd, const std::string& gap_key) {
    LockDataId lock_id(index_fd, gap_key);
    return lock_impl(lock_table_, latch_, txn, lock_id, LockMode::GAP_INSERT_INTENTION);
}

/**
 * @description: 释放锁
 * @return {bool} 返回解锁是否成功
 * @param {Transaction*} txn 要释放锁的事务对象指针
 * @param {LockDataId} lock_data_id 要释放的锁ID
 */
bool LockManager::unlock(Transaction* txn, LockDataId lock_data_id) {
    if (txn == nullptr) return true;
    std::unique_lock<std::mutex> lk(latch_);
    auto it = lock_table_.find(lock_data_id);
    if (it == lock_table_.end()) return false;

    auto &queue = it->second;
    bool removed = false;
    for (auto req_it = queue.request_queue_.begin(); req_it != queue.request_queue_.end(); ++req_it) {
        if (req_it->txn_id_ == txn->get_transaction_id()) {
            queue.request_queue_.erase(req_it);
            removed = true;
            break;
        }
    }
    if (!removed) return false;

    recompute_group_lock_mode(queue);
    if (queue.request_queue_.empty()) {
        lock_table_.erase(it);
    }

    // Update txn lock set and phase.
    auto lock_set = txn->get_lock_set();
    if (lock_set != nullptr) {
        lock_set->erase(lock_data_id);
    }
    if (txn->get_state() == TransactionState::GROWING) {
        txn->set_state(TransactionState::SHRINKING);
    }
    return true;
}