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
#include "execution_defs.h"
#include "execution_manager.h"
#include "executor_abstract.h"
#include "index/ix.h"
#include "system/sm.h"

class NestedLoopJoinExecutor : public AbstractExecutor {
   private:
    std::unique_ptr<AbstractExecutor> left_;   // 左儿子节点（需要join的表）
    std::unique_ptr<AbstractExecutor> right_;  // 右儿子节点（需要join的表）
    size_t len_;                               // join后获得的每条记录的长度
    std::vector<ColMeta> cols_;                // join后获得的记录的字段
    std::vector<Condition> fed_conds_;         // join条件
    bool isend;

    void checkCondition() {
        while (!left_->is_end()) {
            while (!right_->is_end()) {
                bool satisfy = true;
                auto left_rec = left_->Next();
                auto right_rec = right_->Next();
                std::vector<char> temp_rec(len_);
                memcpy(temp_rec.data(), left_rec->data, left_->tupleLen());
                memcpy(temp_rec.data() + left_->tupleLen(), right_rec->data, right_->tupleLen());

                for (const auto& cond : fed_conds_) {
                    if (!cond.eval_conds(temp_rec.data(), cols_)) {
                        satisfy = false;
                        break;
                    }
                }
                if (satisfy) return;
                right_->nextTuple();
            }
            left_->nextTuple();
            right_->beginTuple();
        }
        isend = true;
    }

   public:
    NestedLoopJoinExecutor(std::unique_ptr<AbstractExecutor> left, std::unique_ptr<AbstractExecutor> right,
                           std::vector<Condition> conds) {
        left_ = std::move(left);
        right_ = std::move(right);
        len_ = left_->tupleLen() + right_->tupleLen();
        cols_ = left_->cols();
        auto right_cols = right_->cols();
        for (auto& col : right_cols) col.offset += left_->tupleLen();
        cols_.insert(cols_.end(), right_cols.begin(), right_cols.end());
        isend = false;
        fed_conds_ = std::move(conds);
    }

    size_t tupleLen() const override { return len_; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    std::string getType() override { return "NestedLoopJoin"; }

    ColMeta get_col_offset(const TabCol& target) override {
        auto pos = get_col(cols_, target);
        return *pos;
    }

    bool is_end() const override { return isend; }

    void beginTuple() override {
        left_->beginTuple();
        right_->beginTuple();
        checkCondition();
    }

    void nextTuple() override {
        assert(!is_end());
        right_->nextTuple();
        checkCondition();
    }

    std::unique_ptr<RmRecord> Next() override {
        assert(!is_end());
        auto left_rec = left_->Next();
        auto right_rec = right_->Next();
        auto join_rec = std::make_unique<RmRecord>(len_);
        memcpy(join_rec->data, left_rec->data, left_->tupleLen());
        memcpy(join_rec->data + left_->tupleLen(), right_rec->data, right_->tupleLen());
        return join_rec;
    }

    Rid& rid() override { return _abstract_rid; }
};