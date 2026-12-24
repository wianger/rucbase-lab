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

#include <functional>
#include <string>

#include "common/config.h"
#include "defs.h"

enum class WType { INSERT_TUPLE, DELETE_TUPLE, UPDATE_TUPLE };

/* 事务的写操作记录，用于回滚 */
struct WriteRecord {
    WType type;
    std::string tab_name;
    Rid rid;
    std::string old_record;  // 删除、更新之前的记录，插入时为空
};

/**
 * 多粒度锁的加锁对象的类型
 * GAP锁的fd为索引文件的句柄，rid为间隙右端索引项指向的记录；最后一个索引项之后的间隙用SUPREMUM_RID表示
 */
enum class LockDataType { TABLE, RECORD, GAP };

static constexpr Rid SUPREMUM_RID{-1, -1};

/* 加锁对象的唯一标识 */
struct LockDataId {
    LockDataType type;
    int fd;
    Rid rid{-1, -1};  // 表锁不使用

    bool operator==(const LockDataId&) const = default;
};

template <>
struct std::hash<LockDataId> {
    size_t operator()(const LockDataId& id) const {
        uint64_t h = (static_cast<uint64_t>(id.fd) << 2) | static_cast<uint64_t>(id.type);
        h = h * 0x9E3779B97F4A7C15ULL + static_cast<uint32_t>(id.rid.page_no);
        h = h * 0x9E3779B97F4A7C15ULL + static_cast<uint32_t>(id.rid.slot_no);
        return h ^ (h >> 32);
    }
};

/* 加锁冲突，需要回滚整个事务 */
struct TransactionAbortException : std::exception {
    const char* what() const noexcept override { return "Transaction aborted: lock conflict"; }
};
