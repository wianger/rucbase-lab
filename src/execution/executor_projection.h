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

#include "executor_abstract.h"

class ProjectionExecutor : public AbstractExecutor {
   private:
    std::unique_ptr<AbstractExecutor> prev_;
    std::vector<ColMeta> cols_;     // 需要投影的字段
    std::vector<int> src_offsets_;  // 各字段在子节点输出的元组中的偏移量
    size_t len_ = 0;

   public:
    ProjectionExecutor(std::unique_ptr<AbstractExecutor> prev, const std::vector<TabCol>& sel_cols)
        : prev_(std::move(prev)) {
        for (auto& sel_col : sel_cols) {
            ColMeta col = find_col(prev_->cols(), sel_col);
            src_offsets_.push_back(col.offset);
            col.offset = static_cast<int>(len_);
            len_ += col.len;
            cols_.push_back(col);
        }
    }

    void beginTuple() override { prev_->beginTuple(); }

    void nextTuple() override { prev_->nextTuple(); }

    bool is_end() const override { return prev_->is_end(); }

    size_t tupleLen() const override { return len_; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    std::unique_ptr<RmRecord> Next() override {
        auto src = prev_->Next();
        auto record = std::make_unique<RmRecord>(static_cast<int>(len_));
        for (size_t i = 0; i < cols_.size(); i++) {
            memcpy(record->data + cols_[i].offset, src->data + src_offsets_[i], cols_[i].len);
        }
        return record;
    }
};
