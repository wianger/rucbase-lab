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

class DeleteExecutor : public AbstractExecutor {
   private:
    SmManager* sm_;
    std::string tab_name_;
    std::unique_ptr<AbstractExecutor> scan_;  // 需要删除的记录
    Context* context_;

   public:
    DeleteExecutor(SmManager* sm, std::string tab_name, std::unique_ptr<AbstractExecutor> scan, Context* context)
        : sm_(sm), tab_name_(std::move(tab_name)), scan_(std::move(scan)), context_(context) {}

    std::unique_ptr<RmRecord> Next() override {
        RmFileHandle* fh = sm_->fhs_.at(tab_name_).get();
        for (const Rid& rid : collect_rids(*scan_)) {
            auto old_record = fh->get_record(rid, context_);
            fh->delete_record(rid, context_);
            context_->txn_->get_write_set().push_back(
                {WType::DELETE_TUPLE, tab_name_, rid, std::string(old_record->data, old_record->size)});
            sm_->delete_index_entries(tab_name_, old_record->data, rid, context_);
        }
        return nullptr;
    }
};
