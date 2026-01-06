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
#include "transaction/txn_defs.h"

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
    std::unique_ptr<RecScan> scan_;

    SmManager* sm_manager_;
    IxIndexHandle* ih_{nullptr};

    // next-key locking state (InnoDB-style gap locks)
    Iid range_end_{.page_no = IX_NO_PAGE, .slot_no = 0};
    bool next_key_enabled_{false};
    bool final_gap_locked_{false};
    std::string prev_key_;
    bool prev_left_inf_{true};

    void lock_final_gap() {
        if (!next_key_enabled_ || final_gap_locked_ || context_ == nullptr || context_->txn_ == nullptr ||
            context_->lock_mgr_ == nullptr || ih_ == nullptr) {
            return;
        }
        std::string end_key;
        bool right_inf = !ih_->get_key(range_end_, &end_key);
        std::string right_key = right_inf ? std::string() : end_key;
        LockDataId gap_id(ih_->get_fd(), prev_key_, right_key, prev_left_inf_, right_inf, LockDataType::GAP);
        context_->lock_mgr_->lock_shared_on_gap(context_->txn_, gap_id);
        final_gap_locked_ = true;
    }

    void checkCondition() {
        while (scan_ != nullptr && !scan_->is_end()) {
            // Lock the gap preceding the current index record (next-key locking)
            if (next_key_enabled_ && context_ != nullptr && context_->txn_ != nullptr && context_->lock_mgr_ != nullptr &&
                ih_ != nullptr) {
                auto* ix_scan = dynamic_cast<IxScan*>(scan_.get());
                if (ix_scan != nullptr) {
                    const Iid& iid = ix_scan->iid();
                    std::string cur_key;
                    if (ih_->get_key(iid, &cur_key)) {
                        LockDataId gap_id(ih_->get_fd(), prev_key_, cur_key, prev_left_inf_, /*right_inf=*/false,
                                          LockDataType::GAP);
                        context_->lock_mgr_->lock_shared_on_gap(context_->txn_, gap_id);
                        prev_key_ = std::move(cur_key);
                        prev_left_inf_ = false;
                    }
                }
            }

            Rid curr_rid = scan_->rid();
            auto record = fh_->get_record(curr_rid, context_);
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
        // Scan range finished, lock the final gap to cover inserts into the tail boundary.
        lock_final_gap();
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

    bool is_end() const override { return rid_ == Rid{RM_NO_PAGE, RM_NO_PAGE}; }

    ColMeta get_col_offset(const TabCol& target) override {
        assert(target.tab_name == tab_name_);
        return *get_col(cols_, target);
    }

    void beginTuple() override {
        // Ensure index handle exists
        auto ix_mgr = sm_manager_->get_ix_manager();
        auto index_name = ix_mgr->get_index_name(tab_name_, index_meta_.cols);
        ih_ = sm_manager_->ihs_.at(index_name).get();

        // Build equality key if all index columns are matched by OP_EQ value predicates
        bool full_eq = true;
        std::string key;
        key.resize(index_meta_.col_tot_len);
        int key_off = 0;
        for (int i = 0; i < index_meta_.col_num; ++i) {
            const auto& col = index_meta_.cols[i];
            bool found = false;
            for (auto& cond : conds_) {
                if (!cond.is_rhs_val) continue;
                if (cond.op != OP_EQ) continue;
                if (cond.lhs_col.tab_name != tab_name_) continue;
                if (cond.lhs_col.col_name != col.name) continue;
                if (cond.rhs_val.raw == nullptr) {
                    cond.rhs_val.init_raw(col.len);
                }
                memcpy(key.data() + key_off, cond.rhs_val.raw->data, col.len);
                key_off += col.len;
                found = true;
                break;
            }
            if (!found) {
                full_eq = false;
                break;
            }
        }

        BufferPoolManager* bpm = sm_manager_->get_bpm();
        Iid lower, upper;

        if (full_eq) {
            lower = ih_->lower_bound(key.data());
            upper = ih_->upper_bound(key.data());
        } else if (index_meta_.col_num == 1) {
            // Single-column range scan support
            const auto& col = index_meta_.cols[0];
            bool has_eq = false;
            Value eq_val;

            bool has_lower = false;
            Value lower_val;
            bool lower_inclusive = false;

            bool has_upper = false;
            Value upper_val;
            bool upper_inclusive = false;

            for (auto& cond : conds_) {
                if (!cond.is_rhs_val) continue;
                if (cond.lhs_col.tab_name != tab_name_) continue;
                if (cond.lhs_col.col_name != col.name) continue;

                if (cond.rhs_val.raw == nullptr) {
                    cond.rhs_val.init_raw(col.len);
                }

                if (cond.op == OP_EQ) {
                    has_eq = true;
                    eq_val = cond.rhs_val;
                    break;
                }
                if (cond.op == OP_GT || cond.op == OP_GE) {
                    bool inclusive = (cond.op == OP_GE);
                    if (!has_lower || cond.rhs_val > lower_val ||
                        (cond.rhs_val == lower_val && (!inclusive && lower_inclusive))) {
                        lower_val = cond.rhs_val;
                        lower_inclusive = inclusive;
                        has_lower = true;
                    }
                }
                if (cond.op == OP_LT || cond.op == OP_LE) {
                    bool inclusive = (cond.op == OP_LE);
                    if (!has_upper || cond.rhs_val < upper_val ||
                        (cond.rhs_val == upper_val && (!inclusive && upper_inclusive))) {
                        upper_val = cond.rhs_val;
                        upper_inclusive = inclusive;
                        has_upper = true;
                    }
                }
            }

            if (has_eq) {
                std::string eq_key(eq_val.raw->data, eq_val.raw->data + col.len);
                lower = ih_->lower_bound(eq_key.data());
                upper = ih_->upper_bound(eq_key.data());
            } else {
                if (has_lower) {
                    std::string lb_key(lower_val.raw->data, lower_val.raw->data + col.len);
                    lower = lower_inclusive ? ih_->lower_bound(lb_key.data()) : ih_->upper_bound(lb_key.data());
                } else {
                    lower = ih_->leaf_begin();
                }

                if (has_upper) {
                    std::string ub_key(upper_val.raw->data, upper_val.raw->data + col.len);
                    upper = upper_inclusive ? ih_->upper_bound(ub_key.data()) : ih_->lower_bound(ub_key.data());
                } else {
                    upper = ih_->leaf_end();
                }
            }
        } else {
            // Fallback: full index scan (stable order by index)
            lower = ih_->leaf_begin();
            upper = ih_->leaf_end();
        }

        scan_ = std::make_unique<IxScan>(ih_, lower, upper, bpm);

        // Initialize next-key locking state
        next_key_enabled_ = (context_ != nullptr && context_->txn_ != nullptr && context_->lock_mgr_ != nullptr);
        final_gap_locked_ = false;
        prev_key_.clear();
        prev_left_inf_ = true;
        range_end_ = upper;
        if (next_key_enabled_ && ih_ != nullptr) {
            std::string prev;
            if (ih_->get_prev_key(lower, &prev)) {
                prev_key_ = std::move(prev);
                prev_left_inf_ = false;
            } else {
                prev_key_.clear();
                prev_left_inf_ = true;
            }
            // Empty scan range: lock the single gap immediately.
            if (lower == upper) {
                lock_final_gap();
            }
        }

        checkCondition();
    }

    void nextTuple() override {
        if (scan_ == nullptr || scan_->is_end()) {
            rid_ = Rid{RM_NO_PAGE, RM_NO_PAGE};
            return;
        }
        scan_->next();
        checkCondition();
    }

    std::unique_ptr<RmRecord> Next() override {
        if (is_end()) return nullptr;
        return fh_->get_record(rid_, context_);
    }

    Rid& rid() override { return rid_; }
};