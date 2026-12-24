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

#include <algorithm>
#include <unordered_map>

#include "predicate.h"

/**
 * 块嵌套循环连接（Block Nested Loop Join）
 * 每次从左表读取一批元组放入连接缓冲区，然后扫描一遍右表，将每条右表元组与缓冲区中的元组匹配。
 * 与逐条元组的嵌套循环相比，右表的扫描次数从"左表元组数"减少为"左表块数"。
 * 缓冲区中的元组按等值连接条件的字段建立哈希表，右表元组只与键相同的元组匹配。没有等值条件时所有元组的键都为空，
 * 即退化为逐对匹配
 */
class NestedLoopJoinExecutor : public AbstractExecutor {
   private:
    std::unique_ptr<AbstractExecutor> left_;   // 左儿子节点（需要join的表）
    std::unique_ptr<AbstractExecutor> right_;  // 右儿子节点（需要join的表）
    size_t len_;                               // join后获得的每条记录的长度
    std::vector<ColMeta> cols_;                // join后获得的记录的字段

    Predicate predicate_;  // 由join条件编译得到的谓词
    Context* context_;

    std::vector<ColMeta> left_keys_, right_keys_;                      // 等值条件两侧的字段，偏移量相对于各自的元组
    std::unordered_map<std::string, std::vector<size_t>> hash_table_;  // 键 -> 元组在缓冲区中的位置
    std::string key_;                                                  // 用于计算键，避免重复分配内存
    const std::vector<size_t>* matches_ = nullptr;                     // 与右表当前元组的键相同的元组，没有时为空

    static constexpr size_t JOIN_BUFFER_SIZE = 1 << 20;
    std::vector<char> buffer_;  // 连接缓冲区，每个槽位长度为len_：前半部分为左表元组，后半部分用于存放右表元组
    size_t block_size_ = 0;     // 缓冲区中的元组个数，为0表示连接已经结束
    size_t block_pos_ = 0;      // 当前连接结果在matches_中的位置

   public:
    NestedLoopJoinExecutor(std::unique_ptr<AbstractExecutor> left, std::unique_ptr<AbstractExecutor> right,
                           const std::vector<Condition>& conds, Context* context)
        : left_(std::move(left)),
          right_(std::move(right)),
          len_(left_->tupleLen() + right_->tupleLen()),
          cols_(join_cols(*left_, *right_)),
          predicate_(cols_, conds),
          context_(context),
          buffer_(std::max<size_t>(JOIN_BUFFER_SIZE / len_, 1) * len_) {
        const int left_len = static_cast<int>(left_->tupleLen());
        for (auto& cond : conds) {
            if (cond.is_rhs_val || cond.op != OP_EQ) continue;
            ColMeta left_key = find_col(cols_, cond.lhs_col), right_key = find_col(cols_, cond.rhs_col);
            if (left_key.offset >= left_len) std::swap(left_key, right_key);
            // 两侧都来自左表的条件不能用于哈希，由predicate_检查
            if (left_key.offset >= left_len || right_key.offset < left_len) continue;
            right_key.offset -= left_len;
            left_keys_.push_back(left_key);
            right_keys_.push_back(right_key);
        }
    }

    void beginTuple() override {
        left_->beginTuple();
        if (load_block()) {
            find_match();
        }
    }

    void nextTuple() override {
        block_pos_++;
        find_match();
    }

    bool is_end() const override { return block_size_ == 0; }

    size_t tupleLen() const override { return len_; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    std::unique_ptr<RmRecord> Next() override {
        return std::make_unique<RmRecord>(static_cast<int>(len_), slot((*matches_)[block_pos_]));
    }

   private:
    static std::vector<ColMeta> join_cols(const AbstractExecutor& left, const AbstractExecutor& right) {
        auto cols = left.cols();
        for (ColMeta col : right.cols()) {
            col.offset += static_cast<int>(left.tupleLen());
            cols.push_back(col);
        }
        return cols;
    }

    char* slot(size_t i) { return buffer_.data() + i * len_; }

    /* 计算元组的键并存入key_。predicate_认为相等的字段，得到的键必须相同 */
    void make_key(const char* tuple, const std::vector<ColMeta>& cols) {
        key_.clear();
        for (auto& col : cols) {
            const char* value = tuple + col.offset;
            if (col.type == TYPE_STRING) {  // 两侧字段的长度可能不同，去掉末尾的填充
                key_.append(value, strnlen(value, col.len));
                key_.push_back('\0');
            } else if (col.type == TYPE_FLOAT && ix_load<float>(value) == 0) {  // 0.0与-0.0相等
                key_.append(sizeof(float), '\0');
            } else {
                key_.append(value, col.len);
            }
        }
    }

    /* 读取左表的下一批元组，并重新开始扫描右表。左表已经结束时返回false */
    bool load_block() {
        const size_t capacity = buffer_.size() / len_;
        block_pos_ = 0;
        hash_table_.clear();
        for (block_size_ = 0; block_size_ < capacity && !left_->is_end(); left_->nextTuple()) {
            memcpy(slot(block_size_), left_->Next()->data, left_->tupleLen());
            make_key(slot(block_size_), left_keys_);
            hash_table_[key_].push_back(block_size_++);
        }
        if (block_size_ == 0) {
            return false;
        }
        right_->beginTuple();
        load_right();
        return true;
    }

    /* 找到与右表当前元组的键相同的元组，将右表元组写入它们的槽位 */
    void load_right() {
        if (right_->is_end()) {
            return;
        }
        auto tuple = right_->Next();
        make_key(tuple->data, right_keys_);
        auto it = hash_table_.find(key_);
        matches_ = it == hash_table_.end() ? nullptr : &it->second;
        if (matches_ == nullptr) {
            return;
        }
        for (size_t i : *matches_) {
            memcpy(slot(i) + left_->tupleLen(), tuple->data, right_->tupleLen());
        }
    }

    /* 从当前位置开始（包括当前位置），移动到第一对满足连接条件的元组 */
    void find_match() {
        do {
            while (!right_->is_end()) {
                for (; matches_ != nullptr && block_pos_ < matches_->size(); block_pos_++) {
                    context_->check_cancelled();
                    if (predicate_.eval(slot((*matches_)[block_pos_]))) {
                        return;
                    }
                }
                right_->nextTuple();
                block_pos_ = 0;
                load_right();
            }
        } while (load_block());
    }
};
