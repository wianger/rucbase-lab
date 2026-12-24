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

#include "executor_abstract.h"

class SortExecutor : public AbstractExecutor {
   private:
    std::unique_ptr<AbstractExecutor> prev_;
    ColMeta sort_col_;  // 排序字段，目前只支持按一个字段排序
    bool is_desc_;
    std::vector<std::unique_ptr<RmRecord>> tuples_;  // 物化的子节点输出，已经排序
    size_t pos_ = 0;
    static constexpr size_t TUPLE_OVERHEAD = 64;  // 估计每个元组的指针、RmRecord和内存分配的额外开销

   public:
    SortExecutor(std::unique_ptr<AbstractExecutor> prev, const TabCol& sort_col, bool is_desc)
        : prev_(std::move(prev)), sort_col_(find_col(prev_->cols(), sort_col)), is_desc_(is_desc) {}

    void beginTuple() override {
        for (prev_->beginTuple(); !prev_->is_end(); prev_->nextTuple()) {
            tuples_.push_back(prev_->Next());
            Context::check_memory(tuples_.size() * (tupleLen() + TUPLE_OVERHEAD));
        }
        std::stable_sort(tuples_.begin(), tuples_.end(), [this](const auto& a, const auto& b) {
            int cmp = ix_compare(a->data + sort_col_.offset, b->data + sort_col_.offset, sort_col_.type, sort_col_.len);
            return is_desc_ ? cmp > 0 : cmp < 0;
        });
    }

    void nextTuple() override { pos_++; }

    bool is_end() const override { return pos_ >= tuples_.size(); }

    size_t tupleLen() const override { return prev_->tupleLen(); }

    const std::vector<ColMeta>& cols() const override { return prev_->cols(); }

    std::unique_ptr<RmRecord> Next() override { return std::move(tuples_[pos_]); }  // 每个元组只会被读取一次
};
