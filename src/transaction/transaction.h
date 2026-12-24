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

#include <unordered_set>
#include <vector>

#include "txn_defs.h"

class Transaction {
   public:
    explicit Transaction(txn_id_t txn_id) : txn_id_(txn_id) {}

    txn_id_t get_transaction_id() const { return txn_id_; }

    /* 显式事务为true，单条SQL语句的隐式事务为false */
    void set_txn_mode(bool txn_mode) { txn_mode_ = txn_mode; }
    bool get_txn_mode() const { return txn_mode_; }

    /* 事务是否已经提交或回滚 */
    void set_finished() { finished_ = true; }
    bool is_finished() const { return finished_; }

    std::vector<WriteRecord>& get_write_set() { return write_set_; }

    std::unordered_set<LockDataId>& get_lock_set() { return lock_set_; }

   private:
    txn_id_t txn_id_;
    bool txn_mode_ = false;
    bool finished_ = false;
    std::vector<WriteRecord> write_set_;
    std::unordered_set<LockDataId> lock_set_;  // 由LockManager维护
};
