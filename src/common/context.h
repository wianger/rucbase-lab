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

#include <string>

#include "transaction/concurrency/lock_manager.h"
#include "transaction/transaction.h"

class TransactionManager;

/* 执行一条语句所需的上下文 */
struct Context {
    /* 后两个参数没有使用，官方单元测试会传入结果缓冲区 */
    Context(LockManager* lock_mgr, TransactionManager* txn_mgr, Transaction* txn, char* = nullptr, int* = nullptr)
        : lock_mgr_(lock_mgr), txn_mgr_(txn_mgr), txn_(txn) {}

    LockManager* lock_mgr_;
    TransactionManager* txn_mgr_;
    Transaction* txn_;
    std::string result_;  // 返回给客户端的结果
};
