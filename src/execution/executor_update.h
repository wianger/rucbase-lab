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

class UpdateExecutor : public AbstractExecutor {
   private:
    TabMeta tab_;
    std::vector<Condition> conds_;
    RmFileHandle* fh_;
    std::vector<Rid> rids_;
    std::string tab_name_;
    std::vector<SetClause> set_clauses_;
    SmManager* sm_manager_;

    bool is_index_affected(const IndexMeta& index) {
        for (const auto& col : index.cols)
            for (const auto& set_clause : set_clauses_)
                if (col.name == set_clause.lhs.col_name) return true;
        return false;
    }

   public:
    UpdateExecutor(SmManager* sm_manager, const std::string& tab_name, std::vector<SetClause> set_clauses,
                   std::vector<Condition> conds, std::vector<Rid> rids, Context* context) {
        sm_manager_ = sm_manager;
        tab_name_ = tab_name;
        set_clauses_ = set_clauses;
        tab_ = sm_manager_->db_.get_table(tab_name);
        fh_ = sm_manager_->fhs_.at(tab_name).get();
        conds_ = conds;
        rids_ = rids;
        context_ = context;
        for (auto& set_clause : set_clauses_)
            if (set_clause.lhs.tab_name.empty()) set_clause.lhs.tab_name = tab_name_;
    }
    std::unique_ptr<RmRecord> Next() override {
        for (const auto& rid : rids_) {
            auto rec = fh_->get_record(rid, context_);
            for (auto& index : tab_.indexes) {
                if (is_index_affected(index)) {
                    auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols))
                                  .get();
                    char* key = new char[index.col_tot_len];
                    int offset = 0;
                    for (size_t i = 0; i < index.col_num; ++i) {
                        memcpy(key + offset, rec->data + index.cols[i].offset, index.cols[i].len);
                        offset += index.cols[i].len;
                    }
                    ih->delete_entry(key, context_->txn_);
                }
            }
            for (auto& set_clause : set_clauses_) {
                auto col_it = get_col(tab_.cols, set_clause.lhs);
                if (col_it->type != set_clause.rhs.type)
                    throw IncompatibleTypeError(coltype2str(col_it->type), coltype2str(set_clause.rhs.type));
                auto& val = set_clause.rhs;
                if (set_clause.rhs.raw == nullptr) set_clause.rhs.init_raw(col_it->len);
                memcpy(rec->data + col_it->offset, val.raw->data, col_it->len);
            }
            fh_->update_record(rid, rec->data, context_);
            for (auto& index : tab_.indexes) {
                if (is_index_affected(index)) {
                    auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols))
                                  .get();
                    char* key = new char[index.col_tot_len];
                    int offset = 0;
                    for (size_t i = 0; i < index.col_num; ++i) {
                        memcpy(key + offset, rec->data + index.cols[i].offset, index.cols[i].len);
                        offset += index.cols[i].len;
                    }
                    ih->insert_entry(key, rid, context_->txn_);
                }
            }
        }
        return nullptr;
    }

    Rid& rid() override { return _abstract_rid; }
};