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

#include <poll.h>

#include <string>

#include "errors.h"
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
    int client_fd_ = -1;  // 客户端的socket，不是由客户端发起时为-1

    /* 一条语句的查询结果或排序数据超过该大小时报错，避免一条查询耗尽内存，使服务端被操作系统终止 */
    static constexpr size_t MAX_QUERY_MEMORY = 64 << 20;

    static void check_memory(size_t bytes) {
        if (bytes > MAX_QUERY_MEMORY) {
            throw InternalError("Query result is too large, please add more conditions");
        }
    }

    /**
     * @brief 客户端已经断开连接，或服务端正在关闭（此时会关闭socket的读取端）时，中止正在执行的语句
     * 扫描和连接每处理一行都会调用，每隔CANCEL_CHECK_INTERVAL次才真正检查一次
     */
    void check_cancelled() {
        static constexpr unsigned CANCEL_CHECK_INTERVAL = 1 << 14;
        if (++rows_processed_ % CANCEL_CHECK_INTERVAL != 0 || client_fd_ < 0) {
            return;
        }
        struct pollfd client{client_fd_, POLLRDHUP, 0};
        if (poll(&client, 1, 0) > 0) {
            throw InternalError("Query cancelled");
        }
    }

   private:
    unsigned rows_processed_ = 0;
};
