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

#include <list>
#include <mutex>
#include <unordered_map>

#include "transaction/transaction.h"

/**
 * 多粒度锁管理器，采用严格两阶段封锁 + no-wait死锁预防：
 * 申请的锁与其他事务冲突时不等待，立即抛出TransactionAbortException，因此不会出现死锁。
 * 由于从不阻塞，允许在持有页面/索引闩的情况下申请锁
 */
class LockManager {
   public:
    /* 事务持有的锁超过该数量后，范围扫描会尝试升级为表级共享锁，避免锁表过大 */
    static constexpr size_t LOCK_ESCALATION_THRESHOLD = 1000;

    /* 加锁类型，包括共享锁、排他锁、意向共享锁、意向排他锁、SIX（意向排他锁+共享锁） */
    enum class LockMode { INTENTION_SHARED = 0, INTENTION_EXCLUSIVE, SHARED, S_IX, EXCLUSIVE };

   private:
    /* 事务的加锁申请，在no-wait策略下队列中只存在已经被授予的锁 */
    struct LockRequest {
        Transaction* txn_;    // 持有锁的事务
        LockMode lock_mode_;  // 持有锁的类型
    };

    /* 数据项上的加锁队列，每个事务最多出现一次 */
    using LockRequestQueue = std::list<LockRequest>;

   public:
    /* 以下函数在加锁成功时返回true，与其他事务冲突时抛出TransactionAbortException */

    /* 行锁会自动申请对应的表级意向锁 */
    bool lock_shared_on_record(Transaction* txn, const Rid& rid, int tab_fd);

    bool lock_exclusive_on_record(Transaction* txn, const Rid& rid, int tab_fd);

    /* 用于插入记录时寻找可用的空闲槽位：行锁冲突时返回false，不要求事务回滚 */
    bool try_lock_exclusive_on_record(Transaction* txn, const Rid& rid, int tab_fd);

    bool lock_shared_on_table(Transaction* txn, int tab_fd) { return lock_table(txn, tab_fd, LockMode::SHARED); }

    bool lock_exclusive_on_table(Transaction* txn, int tab_fd) { return lock_table(txn, tab_fd, LockMode::EXCLUSIVE); }

    bool lock_IS_on_table(Transaction* txn, int tab_fd) { return lock_table(txn, tab_fd, LockMode::INTENTION_SHARED); }

    bool lock_IX_on_table(Transaction* txn, int tab_fd) {
        return lock_table(txn, tab_fd, LockMode::INTENTION_EXCLUSIVE);
    }

    /* 间隙锁，next_rid为间隙右端索引项指向的记录，或SUPREMUM_RID */

    /* 用于范围扫描：对ids中的行和间隙申请共享锁，阻止其他事务修改记录，或在间隙中插入、删除索引项 */
    bool lock_shared_on_range(Transaction* txn, const std::vector<LockDataId>& ids, int tab_fd);

    /* 用于删除索引项：在事务结束之前，被删除的索引项所在的间隙不能被其他事务扫描或插入 */
    bool lock_exclusive_on_gap(Transaction* txn, const Rid& next_rid, int ix_fd);

    void check_insert_into_gap(Transaction* txn, const Rid& next_rid, int ix_fd);

    void inherit_gap(const Rid& from_rid, const Rid& to_rid, int ix_fd);

    void unlock_all(Transaction* txn);

   private:
    bool lock_table(Transaction* txn, int tab_fd, LockMode mode);

    bool acquire(Transaction* txn, const LockDataId& id, LockMode mode);

    void acquire_or_abort(Transaction* txn, const LockDataId& id, LockMode mode);

    bool table_lock_covers(Transaction* txn, int tab_fd, LockMode mode);

    std::mutex latch_;                                             // 用于锁表以及所有事务的lock_set_的并发
    std::unordered_map<LockDataId, LockRequestQueue> lock_table_;  // 全局锁表
};
