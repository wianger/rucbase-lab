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

#include <optional>

#include "predicate.h"

class SeqScanExecutor : public AbstractExecutor {
   private:
    RmFileHandle* fh_;
    std::vector<ColMeta> cols_;
    Predicate predicate_;
    Context* context_;
    std::optional<RmScan> scan_;
    std::unique_ptr<RmRecord> record_;  // 当前满足条件的记录

   public:
    SeqScanExecutor(SmManager* sm, const std::string& tab_name, const std::vector<Condition>& conds, Context* context)
        : fh_(sm->fhs_.at(tab_name).get()),
          cols_(sm->db_.get_table(tab_name).cols),
          predicate_(cols_, conds),
          context_(context) {}

    size_t tupleLen() const override { return cols_.back().offset + cols_.back().len; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    bool is_end() const override { return scan_->is_end(); }

    void beginTuple() override {
        // 全表扫描会读取表中的所有记录，直接申请表级共享锁：既避免了幻读，又不需要逐行加锁
        context_->lock_mgr_->lock_shared_on_table(context_->txn_, fh_->GetFd());
        scan_.emplace(fh_);
        find_match();
    }

    void nextTuple() override {
        scan_->next();
        find_match();
    }

    std::unique_ptr<RmRecord> Next() override { return std::make_unique<RmRecord>(*record_); }

    Rid rid() const override { return scan_->rid(); }

   private:
    /* 从scan_的当前位置开始，移动到第一条满足条件的记录 */
    void find_match() {
        for (; !scan_->is_end(); scan_->next()) {
            record_ = fh_->get_record(scan_->rid(), nullptr);  // 已经持有表级共享锁
            if (predicate_.eval(record_->data)) return;
        }
    }
};
