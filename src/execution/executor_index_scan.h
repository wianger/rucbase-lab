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
#include "record/rm_defs.h"
#include "system/sm.h"

class IndexScanExecutor : public AbstractExecutor {
   private:
    std::string tab_name_;              // 表名称
    TabMeta tab_;                       // 表的元数据
    std::vector<Condition> conds_;      // 扫描条件
    RmFileHandle* fh_;                  // 表的数据文件句柄
    std::vector<ColMeta> cols_;         // 需要读取的字段
    size_t len_;                        // 选取出来的一条记录的长度
    std::vector<Condition> fed_conds_;  // 扫描条件，和conds_字段相同

    std::vector<std::string> index_col_names_;  // index scan涉及到的索引包含的字段
    IndexMeta index_meta_;                      // index scan涉及到的索引元数据

    Rid rid_;
    std::unique_ptr<IxScan> scan_;

    SmManager* sm_manager_;
    IxIndexHandle* ih_ = nullptr;
    Iid end_iid_{.page_no = IX_NO_PAGE, .slot_no = 0};

    /**
     * @brief 从当前位置开始检查，找到第一个满足谓词条件的元组
     */
    void checkCondition() {
        while (scan_ != nullptr && !scan_->is_end()) {
            // Next-key: lock gap before the current index key.
            if (context_ != nullptr && context_->txn_ != nullptr && context_->lock_mgr_ != nullptr && ih_ != nullptr) {
                std::string gap_key = ih_->get_gap_key(scan_->iid());
                context_->lock_mgr_->lock_shared_on_gap(context_->txn_, ih_->GetFd(), gap_key);
            }
            Rid curr_rid = scan_->rid();
            std::unique_ptr<RmRecord> record = fh_->get_record(curr_rid, context_);
            bool satisfy = true;
            for (const auto& cond : fed_conds_) {
                if (!cond.eval_conds(record->data, cols_)) {
                    satisfy = false;
                    break;
                }
            }
            if (satisfy) {
                rid_ = curr_rid;
                return;
            }
            scan_->next();
        }
        rid_ = Rid{RM_NO_PAGE, RM_NO_PAGE};
    }

   public:
    IndexScanExecutor(SmManager* sm_manager, std::string tab_name, std::vector<Condition> conds,
                      std::vector<std::string> index_col_names, Context* context) {
        sm_manager_ = sm_manager;
        context_ = context;
        tab_name_ = std::move(tab_name);
        tab_ = sm_manager_->db_.get_table(tab_name_);
        conds_ = std::move(conds);
        // index_no_ = index_no;
        index_col_names_ = index_col_names;
        index_meta_ = *(tab_.get_index_meta(index_col_names_));
        fh_ = sm_manager_->fhs_.at(tab_name_).get();
        cols_ = tab_.cols;
        len_ = cols_.back().offset + cols_.back().len;
        std::map<CompOp, CompOp> swap_op = {
            {OP_EQ, OP_EQ}, {OP_NE, OP_NE}, {OP_LT, OP_GT}, {OP_GT, OP_LT}, {OP_LE, OP_GE}, {OP_GE, OP_LE},
        };

        for (auto& cond : conds_) {
            if (cond.lhs_col.tab_name != tab_name_) {
                // lhs is on other table, now rhs must be on this table
                assert(!cond.is_rhs_val && cond.rhs_col.tab_name == tab_name_);
                // swap lhs and rhs
                std::swap(cond.lhs_col, cond.rhs_col);
                cond.op = swap_op.at(cond.op);
            }
        }
        fed_conds_ = conds_;
    }

    std::string getType() override { return "IndexScan"; }

    size_t tupleLen() const override { return len_; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    bool is_end() const override { return scan_ == nullptr || scan_->is_end(); }

    ColMeta get_col_offset(const TabCol& target) override {
        assert(target.tab_name == tab_name_);
        return *get_col(cols_, target);
    }

    void beginTuple() override {
        ih_ = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index_meta_.cols)).get();

        Iid begin_iid{.page_no = IX_NO_PAGE, .slot_no = 0};
        Iid end_iid{.page_no = IX_NO_PAGE, .slot_no = 0};

        if (conds_.empty()) {
            begin_iid = ih_->leaf_begin();
            end_iid = ih_->leaf_end();
        } else if (index_meta_.col_num == 1) {
            // Single-column index: support range bounds.
            const auto& col = index_meta_.cols[0];

            bool has_low = false, low_inclusive = true;
            Value low_val;
            bool has_high = false, high_inclusive = true;
            Value high_val;

            for (const auto& c : conds_) {
                if (!c.is_rhs_val) continue;
                if (c.lhs_col.col_name != col.name) continue;
                if (c.op == OP_EQ) {
                    has_low = has_high = true;
                    low_inclusive = high_inclusive = true;
                    low_val = c.rhs_val;
                    high_val = c.rhs_val;
                } else if (c.op == OP_GT || c.op == OP_GE) {
                    if (!has_low || low_val < c.rhs_val || (low_val == c.rhs_val && low_inclusive && c.op == OP_GT)) {
                        has_low = true;
                        low_val = c.rhs_val;
                        low_inclusive = (c.op == OP_GE);
                    }
                } else if (c.op == OP_LT || c.op == OP_LE) {
                    if (!has_high || c.rhs_val < high_val ||
                        (c.rhs_val == high_val && high_inclusive && c.op == OP_LT)) {
                        has_high = true;
                        high_val = c.rhs_val;
                        high_inclusive = (c.op == OP_LE);
                    }
                }
            }

            if (!has_low) {
                begin_iid = ih_->leaf_begin();
            } else {
                if (low_val.raw == nullptr) low_val.init_raw(col.len);
                begin_iid = low_inclusive ? ih_->lower_bound(low_val.raw->data) : ih_->upper_bound(low_val.raw->data);
            }

            if (!has_high) {
                end_iid = ih_->leaf_end();
            } else {
                if (high_val.raw == nullptr) high_val.init_raw(col.len);
                end_iid = high_inclusive ? ih_->upper_bound(high_val.raw->data) : ih_->lower_bound(high_val.raw->data);
            }
        } else {
            // Composite index: exact-match key (planner guarantees equality on all index cols).
            std::unique_ptr<char[]> key = std::make_unique<char[]>(index_meta_.col_tot_len);
            int offset = 0;
            bool ok = true;
            for (int i = 0; i < index_meta_.col_num; ++i) {
                const auto& col = index_meta_.cols[i];
                auto it = std::find_if(conds_.begin(), conds_.end(), [&](const Condition& c) {
                    return c.is_rhs_val && c.op == OP_EQ && c.lhs_col.col_name == col.name;
                });
                if (it == conds_.end()) {
                    ok = false;
                    break;
                }
                Value v = it->rhs_val;
                if (v.raw == nullptr) v.init_raw(col.len);
                memcpy(key.get() + offset, v.raw->data, col.len);
                offset += col.len;
            }
            if (!ok) {
                begin_iid = ih_->leaf_begin();
                end_iid = ih_->leaf_end();
            } else {
                begin_iid = ih_->lower_bound(key.get());
                end_iid = ih_->upper_bound(key.get());
            }
        }

        // Next-key: lock the "upper fence" gap before end_iid, even if scan range is empty.
        end_iid_ = end_iid;
        if (context_ != nullptr && context_->txn_ != nullptr && context_->lock_mgr_ != nullptr && ih_ != nullptr) {
            std::string fence_gap_key = ih_->get_gap_key(end_iid_);
            context_->lock_mgr_->lock_shared_on_gap(context_->txn_, ih_->GetFd(), fence_gap_key);
        }

        scan_ = std::make_unique<IxScan>(ih_, begin_iid, end_iid_, sm_manager_->get_bpm());
        checkCondition();
    }

    void nextTuple() override {
        if (scan_ == nullptr || scan_->is_end()) return;
        scan_->next();
        checkCondition();
    }

    std::unique_ptr<RmRecord> Next() override {
        if (scan_ == nullptr || scan_->is_end()) return nullptr;
        return fh_->get_record(rid_, context_);
    }

    Rid& rid() override { return rid_; }
};