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

#include <algorithm>

namespace {

LockDataId table_id(int tab_fd) { return {LockDataType::TABLE, tab_fd}; }

LockDataId gap_id(int ix_fd, const Rid& next_rid) { return {LockDataType::GAP, ix_fd, next_rid}; }

using LockMode = LockManager::LockMode;

/* 锁相容矩阵，下标顺序与LockMode的定义一致 */
constexpr bool COMPATIBLE[5][5] = {
    //            IS     IX     S      SIX    X
    /* IS  */ {true, true, true, true, false},
    /* IX  */ {true, true, false, false, false},
    /* S   */ {true, false, true, false, false},
    /* SIX */ {true, false, false, false, false},
    /* X   */ {false, false, false, false, false},
};

bool compatible(LockMode a, LockMode b) { return COMPATIBLE[static_cast<int>(a)][static_cast<int>(b)]; }

/* 锁升级：返回同时具有a和b两种权限的最弱的锁 */
LockMode combine(LockMode a, LockMode b) {
    if (a > b) std::swap(a, b);
    // 枚举值按强度递增排列，唯一不可比较的一对是IX和S
    if (a == LockMode::INTENTION_EXCLUSIVE && b == LockMode::SHARED) return LockMode::S_IX;
    return b;
}

template <typename Queue>
auto find_own(Queue& queue, const Transaction* txn) {
    return std::find_if(queue.begin(), queue.end(), [&](const auto& request) { return request.txn_ == txn; });
}

}  // namespace

/**
 * @description: 申请锁，如果事务已经持有该数据项上的锁则尝试升级。调用者需持有latch_
 * @return {bool} 加锁是否成功，与其他事务冲突时返回false且不改变任何状态
 */
bool LockManager::acquire(Transaction* txn, const LockDataId& id, LockMode mode) {
    LockRequestQueue& queue = lock_table_[id];  // 新建的空队列不会产生冲突，必然加锁成功
    auto own = find_own(queue, txn);
    if (own != queue.end()) {
        mode = combine(own->lock_mode_, mode);
        if (mode == own->lock_mode_) {
            return true;
        }
    }
    for (auto& request : queue) {
        if (request.txn_ != txn && !compatible(request.lock_mode_, mode)) {
            return false;
        }
    }
    if (own != queue.end()) {
        own->lock_mode_ = mode;
    } else {
        queue.push_back({txn, mode});
        txn->get_lock_set().insert(id);
    }
    return true;
}

/**
 * @description: 申请锁，失败时按照no-wait策略要求事务回滚。调用者需持有latch_
 */
void LockManager::acquire_or_abort(Transaction* txn, const LockDataId& id, LockMode mode) {
    if (!acquire(txn, id, mode)) {
        throw TransactionAbortException();
    }
}

/**
 * @description: 判断事务持有的表锁是否已经包含了对表中所有记录的指定权限，如果是则不需要再申请行锁
 */
bool LockManager::table_lock_covers(Transaction* txn, int tab_fd, LockMode mode) {
    auto it = lock_table_.find(table_id(tab_fd));
    if (it == lock_table_.end()) {
        return false;
    }
    auto own = find_own(it->second, txn);
    return own != it->second.end() && (own->lock_mode_ == LockMode::EXCLUSIVE ||
                                       (mode == LockMode::SHARED && own->lock_mode_ >= LockMode::SHARED));
}

bool LockManager::lock_table(Transaction* txn, int tab_fd, LockMode mode) {
    std::scoped_lock lock{latch_};
    acquire_or_abort(txn, table_id(tab_fd), mode);
    return true;
}

bool LockManager::lock_shared_on_record(Transaction* txn, const Rid& rid, int tab_fd) {
    std::scoped_lock lock{latch_};
    if (!table_lock_covers(txn, tab_fd, LockMode::SHARED)) {
        acquire_or_abort(txn, table_id(tab_fd), LockMode::INTENTION_SHARED);
        acquire_or_abort(txn, LockDataId{LockDataType::RECORD, tab_fd, rid}, LockMode::SHARED);
    }
    return true;
}

bool LockManager::lock_exclusive_on_record(Transaction* txn, const Rid& rid, int tab_fd) {
    if (!try_lock_exclusive_on_record(txn, rid, tab_fd)) {
        throw TransactionAbortException();
    }
    return true;
}

bool LockManager::try_lock_exclusive_on_record(Transaction* txn, const Rid& rid, int tab_fd) {
    std::scoped_lock lock{latch_};
    if (table_lock_covers(txn, tab_fd, LockMode::EXCLUSIVE)) {
        return true;
    }
    acquire_or_abort(txn, table_id(tab_fd), LockMode::INTENTION_EXCLUSIVE);
    return acquire(txn, LockDataId{LockDataType::RECORD, tab_fd, rid}, LockMode::EXCLUSIVE);
}

bool LockManager::lock_shared_on_range(Transaction* txn, const std::vector<LockDataId>& ids, int tab_fd) {
    std::scoped_lock lock{latch_};
    // 其他事务插入和修改之前都要申请表级IX锁，因此表级共享锁已经包含了所有的行和间隙
    if (table_lock_covers(txn, tab_fd, LockMode::SHARED) ||
        (txn->get_lock_set().size() > LOCK_ESCALATION_THRESHOLD && acquire(txn, table_id(tab_fd), LockMode::SHARED))) {
        return true;
    }
    acquire_or_abort(txn, table_id(tab_fd), LockMode::INTENTION_SHARED);
    for (auto& id : ids) {
        acquire_or_abort(txn, id, LockMode::SHARED);
    }
    return true;
}

bool LockManager::lock_exclusive_on_gap(Transaction* txn, const Rid& next_rid, int ix_fd) {
    std::scoped_lock lock{latch_};
    acquire_or_abort(txn, gap_id(ix_fd, next_rid), LockMode::EXCLUSIVE);
    return true;
}

/**
 * @description: 插入索引项之前的检查，等价于一个瞬时的插入意向锁：只要有其他事务持有该间隙上的锁就回滚当前事务。
 *              不需要持续持有，因为插入完成后新索引项由其记录上的排他锁保护
 */
void LockManager::check_insert_into_gap(Transaction* txn, const Rid& next_rid, int ix_fd) {
    std::scoped_lock lock{latch_};
    auto it = lock_table_.find(gap_id(ix_fd, next_rid));
    if (it == lock_table_.end()) {
        return;
    }
    for (auto& request : it->second) {
        if (request.txn_ != txn) {
            throw TransactionAbortException();
        }
    }
}

/**
 * @description: 让to间隙继承from间隙上的所有锁，不进行冲突检查。
 *              插入索引项使间隙分裂、回滚插入使间隙合并时，用于保证已有的锁仍然覆盖原来的范围
 */
void LockManager::inherit_gap(const Rid& from_rid, const Rid& to_rid, int ix_fd) {
    std::scoped_lock lock{latch_};
    auto from = lock_table_.find(gap_id(ix_fd, from_rid));
    if (from == lock_table_.end() || from_rid == to_rid) {
        return;
    }
    const LockDataId to_id = gap_id(ix_fd, to_rid);
    const LockRequestQueue inherited = from->second;  // 拷贝一份：下面的插入可能使迭代器失效
    LockRequestQueue& queue = lock_table_[to_id];
    for (auto& request : inherited) {
        auto own = find_own(queue, request.txn_);
        if (own != queue.end()) {
            own->lock_mode_ = combine(own->lock_mode_, request.lock_mode_);
        } else {
            queue.push_back(request);
            request.txn_->get_lock_set().insert(to_id);
        }
    }
}

/**
 * @description: 严格两阶段封锁：锁只在事务结束时统一释放。
 *              其他事务回滚时可能通过inherit_gap向当前事务的lock_set_中添加锁，因此必须在latch_的保护下遍历
 */
void LockManager::unlock_all(Transaction* txn) {
    std::scoped_lock lock{latch_};
    for (auto& id : txn->get_lock_set()) {
        auto it = lock_table_.find(id);
        it->second.erase(find_own(it->second, txn));
        if (it->second.empty()) {
            lock_table_.erase(it);  // 及时回收，避免锁表无限增长
        }
    }
    txn->get_lock_set().clear();
}
