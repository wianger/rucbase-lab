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
            // Acquire X on target record early to avoid partial index updates on no-wait abort.
            if (context_ != nullptr && context_->txn_ != nullptr && context_->lock_mgr_ != nullptr) {
                context_->lock_mgr_->lock_IX_on_table(context_->txn_, fh_->GetFd());
                context_->lock_mgr_->lock_exclusive_on_record(context_->txn_, rid, fh_->GetFd());
            }
            auto rec = fh_->get_record(rid, context_);

            for (auto& set_clause : set_clauses_) {
                auto col_it = get_col(tab_.cols, set_clause.lhs);
                if (col_it->type != set_clause.rhs.type)
                    throw IncompatibleTypeError(coltype2str(col_it->type), coltype2str(set_clause.rhs.type));
                auto& val = set_clause.rhs;
                if (set_clause.rhs.raw == nullptr) set_clause.rhs.init_raw(col_it->len);
                memcpy(rec->data + col_it->offset, val.raw->data, col_it->len);
            }

            // Acquire insert intention on target gap for new index keys BEFORE making any changes.
            for (auto& index : tab_.indexes) {
                if (is_index_affected(index)) {
                    auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols))
                                  .get();
                    std::unique_ptr<char[]> new_key = std::make_unique<char[]>(index.col_tot_len);
                    int offset = 0;
                    for (int j = 0; j < index.col_num; ++j) {
                        memcpy(new_key.get() + offset, rec->data + index.cols[j].offset, index.cols[j].len);
                        offset += index.cols[j].len;
                    }
                    if (context_ != nullptr && context_->txn_ != nullptr && context_->lock_mgr_ != nullptr) {
                        Iid right = ih->lower_bound(new_key.get());
                        std::string gap_key = ih->get_gap_key(right);
                        context_->lock_mgr_->lock_IX_on_gap(context_->txn_, ih->GetFd(), gap_key);
                    }
                }
            }

            // Now delete old index entries (need old record bytes; re-read via file handle to get original).
            auto old_rec = fh_->get_record(rid, nullptr);
            for (auto& index : tab_.indexes) {
                if (is_index_affected(index)) {
                    auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols))
                                  .get();
                    std::unique_ptr<char[]> old_key = std::make_unique<char[]>(index.col_tot_len);
                    int offset = 0;
                    for (int j = 0; j < index.col_num; ++j) {
                        memcpy(old_key.get() + offset, old_rec->data + index.cols[j].offset, index.cols[j].len);
                        offset += index.cols[j].len;
                    }
                    ih->delete_entry(old_key.get(), context_->txn_);
                }
            }

            fh_->update_record(rid, rec->data, context_);
            for (auto& index : tab_.indexes) {
                if (is_index_affected(index)) {
                    auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols))
                                  .get();
                    std::unique_ptr<char[]> key = std::make_unique<char[]>(index.col_tot_len);
                    int offset = 0;
                    for (int j = 0; j < index.col_num; ++j) {
                        memcpy(key.get() + offset, rec->data + index.cols[j].offset, index.cols[j].len);
                        offset += index.cols[j].len;
                    }
                    ih->insert_entry(key.get(), rid, context_->txn_);
                }
            }
        }
        return nullptr;
    }

    Rid& rid() override { return _abstract_rid; }
};