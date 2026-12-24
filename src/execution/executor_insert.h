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

class InsertExecutor : public AbstractExecutor {
   private:
    SmManager* sm_;
    std::string tab_name_;
    std::vector<Value> values_;
    Context* context_;

   public:
    InsertExecutor(SmManager* sm, std::string tab_name, std::vector<Value> values, Context* context)
        : sm_(sm), tab_name_(std::move(tab_name)), values_(std::move(values)), context_(context) {}

    std::unique_ptr<RmRecord> Next() override {
        std::string record;
        for (auto& value : values_) {
            record += value.raw;
        }
        Rid rid = sm_->fhs_.at(tab_name_)->insert_record(record.data(), context_);
        // 先登记写操作再更新索引：索引更新失败（唯一性冲突、锁冲突）时才能撤销已经插入的记录
        context_->txn_->get_write_set().push_back({WType::INSERT_TUPLE, tab_name_, rid, {}});
        sm_->insert_index_entries(tab_name_, record.data(), rid, context_);
        return nullptr;
    }
};
