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

class UpdateExecutor : public AbstractExecutor {
   private:
    SmManager* sm_;
    std::string tab_name_;
    std::vector<SetClause> set_clauses_;
    std::unique_ptr<AbstractExecutor> scan_;  // 需要更新的记录
    Context* context_;

   public:
    UpdateExecutor(SmManager* sm, std::string tab_name, std::vector<SetClause> set_clauses,
                   std::unique_ptr<AbstractExecutor> scan, Context* context)
        : sm_(sm),
          tab_name_(std::move(tab_name)),
          set_clauses_(std::move(set_clauses)),
          scan_(std::move(scan)),
          context_(context) {}

    std::unique_ptr<RmRecord> Next() override {
        RmFileHandle* fh = sm_->fhs_.at(tab_name_).get();
        for (const Rid& rid : collect_rids(*scan_)) {
            auto old_record = fh->get_record(rid, context_);
            RmRecord new_record(*old_record);
            for (auto& clause : set_clauses_) {
                const int offset = find_col(scan_->cols(), {tab_name_, clause.col_name}).offset;
                memcpy(new_record.data + offset, clause.rhs.raw.data(), clause.rhs.raw.size());
            }
            fh->update_record(rid, new_record.data, context_);
            context_->txn_->get_write_set().push_back(
                {WType::UPDATE_TUPLE, tab_name_, rid, std::string(old_record->data, old_record->size)});
            // 只维护索引键发生变化的索引；先删除旧索引项，再插入新索引项
            sm_->delete_index_entries(tab_name_, old_record->data, rid, context_, new_record.data);
            sm_->insert_index_entries(tab_name_, new_record.data, rid, context_, old_record->data);
        }
        return nullptr;
    }
};
