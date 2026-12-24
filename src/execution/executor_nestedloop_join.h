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

#include "predicate.h"

/**
 * 块嵌套循环连接（Block Nested Loop Join）
 * 每次从左表读取一批元组放入连接缓冲区，然后扫描一遍右表，将每条右表元组与缓冲区中的所有元组匹配。
 * 与逐条元组的嵌套循环相比，右表的扫描次数从"左表元组数"减少为"左表块数"，内存占用不超过JOIN_BUFFER_SIZE
 */
class NestedLoopJoinExecutor : public AbstractExecutor {
   private:
    std::unique_ptr<AbstractExecutor> left_;   // 左儿子节点（需要join的表）
    std::unique_ptr<AbstractExecutor> right_;  // 右儿子节点（需要join的表）
    size_t len_;                               // join后获得的每条记录的长度
    std::vector<ColMeta> cols_;                // join后获得的记录的字段

    Predicate predicate_;  // 由join条件编译得到的谓词

    static constexpr size_t JOIN_BUFFER_SIZE = 1 << 20;
    std::vector<char> buffer_;  // 连接缓冲区，每个槽位长度为len_：前半部分为左表元组，后半部分用于存放右表元组
    size_t block_size_ = 0;     // 缓冲区中的元组个数，为0表示连接已经结束
    size_t block_pos_ = 0;      // 当前连接结果在缓冲区中的位置

   public:
    NestedLoopJoinExecutor(std::unique_ptr<AbstractExecutor> left, std::unique_ptr<AbstractExecutor> right,
                           const std::vector<Condition>& conds)
        : left_(std::move(left)),
          right_(std::move(right)),
          len_(left_->tupleLen() + right_->tupleLen()),
          cols_(join_cols(*left_, *right_)),
          predicate_(cols_, conds),
          buffer_(std::max<size_t>(JOIN_BUFFER_SIZE / len_, 1) * len_) {}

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
        return std::make_unique<RmRecord>(static_cast<int>(len_), slot(block_pos_));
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

    /* 读取左表的下一批元组，并重新开始扫描右表。左表已经结束时返回false */
    bool load_block() {
        const size_t capacity = buffer_.size() / len_;
        block_pos_ = 0;
        for (block_size_ = 0; block_size_ < capacity && !left_->is_end(); left_->nextTuple()) {
            memcpy(slot(block_size_++), left_->Next()->data, left_->tupleLen());
        }
        if (block_size_ == 0) {
            return false;
        }
        right_->beginTuple();
        load_right();
        return true;
    }

    /* 将右表的当前元组写入缓冲区的所有槽位 */
    void load_right() {
        if (right_->is_end()) {
            return;
        }
        auto tuple = right_->Next();
        for (size_t i = 0; i < block_size_; i++) {
            memcpy(slot(i) + left_->tupleLen(), tuple->data, right_->tupleLen());
        }
    }

    /* 从当前位置开始（包括当前位置），移动到第一对满足连接条件的元组 */
    void find_match() {
        do {
            while (!right_->is_end()) {
                for (; block_pos_ < block_size_; block_pos_++) {
                    if (predicate_.eval(slot(block_pos_))) {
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
