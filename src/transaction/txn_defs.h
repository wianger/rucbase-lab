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

#include "common/config.h"
#include "defs.h"
#include "record/rm_defs.h"

/* 标识事务状态 */
enum class TransactionState { DEFAULT, GROWING, SHRINKING, COMMITTED, ABORTED };

/* 系统的隔离级别，当前赛题中为可串行化隔离级别 */
enum class IsolationLevel { READ_UNCOMMITTED, REPEATABLE_READ, READ_COMMITTED, SERIALIZABLE };

/* 事务写操作类型，包括插入、删除、更新三种操作 */
enum class WType { INSERT_TUPLE = 0, DELETE_TUPLE, UPDATE_TUPLE};

/**
 * @brief 事务的写操作记录，用于事务的回滚
 * INSERT
 * --------------------------------
 * | wtype | tab_name | tuple_rid |
 * --------------------------------
 * DELETE / UPDATE
 * ----------------------------------------------
 * | wtype | tab_name | tuple_rid | tuple_value |
 * ----------------------------------------------
 */
class WriteRecord {
   public:
    WriteRecord() = default;

    // constructor for insert operation
    WriteRecord(WType wtype, const std::string &tab_name, const Rid &rid)
        : wtype_(wtype), tab_name_(tab_name), rid_(rid) {}

    // constructor for delete & update operation
    WriteRecord(WType wtype, const std::string &tab_name, const Rid &rid, const RmRecord &record)
        : wtype_(wtype), tab_name_(tab_name), rid_(rid), record_(record) {}

    ~WriteRecord() = default;

    inline RmRecord &GetRecord() { return record_; }

    inline Rid &GetRid() { return rid_; }

    inline WType &GetWriteType() { return wtype_; }

    inline std::string &GetTableName() { return tab_name_; }

   private:
    WType wtype_;
    std::string tab_name_;
    Rid rid_;
    RmRecord record_;
};

/* 多粒度锁，加锁对象的类型，包括记录和表 */
enum class LockDataType { TABLE = 0, RECORD = 1, GAP = 2 };

/**
 * @description: 加锁对象的唯一标识
 */
class LockDataId {
   public:
    /* 表级锁 */
    LockDataId(int fd, LockDataType type) {
        assert(type == LockDataType::TABLE);
        fd_ = fd;
        type_ = type;
        rid_.page_no = -1;
        rid_.slot_no = -1;
    }

    /* 行级锁 */
    LockDataId(int fd, const Rid &rid, LockDataType type) {
        assert(type == LockDataType::RECORD);
        fd_ = fd;
        rid_ = rid;
        type_ = type;
        gap_left_inf_ = true;
        gap_right_inf_ = true;
    }

    /* 间隙锁（index key space gap） */
    LockDataId(int index_fd, std::string left_key, std::string right_key, bool left_inf, bool right_inf,
               LockDataType type) {
        assert(type == LockDataType::GAP);
        fd_ = index_fd;
        rid_.page_no = -1;
        rid_.slot_no = -1;
        type_ = type;
        gap_left_key_ = std::move(left_key);
        gap_right_key_ = std::move(right_key);
        gap_left_inf_ = left_inf;
        gap_right_inf_ = right_inf;
    }

    bool operator==(const LockDataId &other) const {
        if (type_ != other.type_) return false;
        if (fd_ != other.fd_) return false;
        if (type_ == LockDataType::TABLE) return true;
        if (type_ == LockDataType::RECORD) return rid_ == other.rid_;
        // GAP
        return gap_left_inf_ == other.gap_left_inf_ && gap_right_inf_ == other.gap_right_inf_ &&
               gap_left_key_ == other.gap_left_key_ && gap_right_key_ == other.gap_right_key_;
    }
    int fd_;
    Rid rid_;
    LockDataType type_;

    // For GAP locks (fixed-length key bytes)
    std::string gap_left_key_;
    std::string gap_right_key_;
    bool gap_left_inf_{true};
    bool gap_right_inf_{true};
};

template <>
struct std::hash<LockDataId> {
    size_t operator()(const LockDataId &obj) const {
        size_t seed = 0;
        auto hash_combine = [&](size_t v) {
            // boost-like hash combine
            seed ^= v + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
        };
        hash_combine(std::hash<int>()(static_cast<int>(obj.type_)));
        hash_combine(std::hash<int>()(obj.fd_));
        if (obj.type_ == LockDataType::RECORD) {
            hash_combine(std::hash<int>()(obj.rid_.page_no));
            hash_combine(std::hash<int>()(obj.rid_.slot_no));
        } else if (obj.type_ == LockDataType::GAP) {
            hash_combine(std::hash<bool>()(obj.gap_left_inf_));
            hash_combine(std::hash<bool>()(obj.gap_right_inf_));
            hash_combine(std::hash<std::string>()(obj.gap_left_key_));
            hash_combine(std::hash<std::string>()(obj.gap_right_key_));
        }
        return seed;
    }
};

/* 事务回滚原因 */
enum class AbortReason { LOCK_ON_SHIRINKING = 0, UPGRADE_CONFLICT, DEADLOCK_PREVENTION };

/* 事务回滚异常，在rmdb.cpp中进行处理 */
class TransactionAbortException : public std::exception {
    txn_id_t txn_id_;
    AbortReason abort_reason_;

   public:
    explicit TransactionAbortException(txn_id_t txn_id, AbortReason abort_reason)
        : txn_id_(txn_id), abort_reason_(abort_reason) {}

    txn_id_t get_transaction_id() { return txn_id_; }
    AbortReason GetAbortReason() { return abort_reason_; }
    std::string GetInfo() {
        switch (abort_reason_) {
            case AbortReason::LOCK_ON_SHIRINKING: {
                return "Transaction " + std::to_string(txn_id_) +
                       " aborted because it cannot request locks on SHRINKING phase\n";
            } break;

            case AbortReason::UPGRADE_CONFLICT: {
                return "Transaction " + std::to_string(txn_id_) +
                       " aborted because another transaction is waiting for upgrading\n";
            } break;

            case AbortReason::DEADLOCK_PREVENTION: {
                return "Transaction " + std::to_string(txn_id_) + " aborted for deadlock prevention\n";
            } break;

            default: {
                return "Transaction aborted\n";
            } break;
        }
    }
};