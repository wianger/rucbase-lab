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

#include "concurrency/lock_manager.h"
#include "system/sm_manager.h"
#include "transaction.h"

class TransactionManager {
   public:
    TransactionManager(LockManager* lock_manager, SmManager* sm_manager)
        : lock_manager_(lock_manager), sm_manager_(sm_manager) {}

    std::unique_ptr<Transaction> begin() { return std::make_unique<Transaction>(next_txn_id_++); }

    void commit(Transaction* txn);

    void abort(Transaction* txn);

    void rollback_to(Transaction* txn, size_t savepoint);

   private:
    void undo_write(WriteRecord& write_record, Context* context);

    std::atomic<txn_id_t> next_txn_id_{0};
    LockManager* lock_manager_;
    SmManager* sm_manager_;
};
