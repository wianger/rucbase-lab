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
    std::unique_ptr<RecScan> scan_;

    SmManager* sm_manager_;

    bool is_end_iid(const Iid& iid, const Iid& end) const { return iid == end; }

    // 对 index scan 的结果进一步做谓词过滤，找到当前位置开始第一个满足条件的 tuple
    void checkCondition() {
        while (scan_ != nullptr && !scan_->is_end()) {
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

    // 通过“锁住上界的后继记录”来实现 next-key/gap lock，避免范围插入导致幻读
    void lock_upper_gap(const Iid& upper, IxIndexHandle* ih) {
        if (context_ == nullptr || context_->txn_ == nullptr || context_->lock_mgr_ == nullptr) return;
        Rid succ{RM_NO_PAGE, RM_NO_PAGE};
        Iid end = ih->leaf_end();
        if (upper != end) {
            IxScan succ_scan(ih, upper, end, sm_manager_->get_bpm());
            succ = succ_scan.rid();
        }
        context_->lock_mgr_->lock_shared_on_record(context_->txn_, succ, fh_->GetFd());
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
        // 表级意向读锁
        if (context_ != nullptr && context_->txn_ != nullptr && context_->lock_mgr_ != nullptr) {
            context_->lock_mgr_->lock_IS_on_table(context_->txn_, fh_->GetFd());
        }

        auto ih =
            sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index_meta_.cols)).get();

        Iid lower = ih->leaf_begin();
        Iid upper = ih->leaf_end();

        // 目前实验/测试主要覆盖：单列索引范围查询 & 多列索引全等值查询
        if (index_meta_.col_num == 1) {
            const std::string& col_name = index_meta_.cols[0].name;
            bool has_eq = false;
            Value eq_val;

            bool has_lower = false, lower_inclusive = false;
            Value lower_val;
            bool has_upper = false, upper_inclusive = false;
            Value upper_val;

            for (auto& cond : fed_conds_) {
                if (!cond.is_rhs_val) continue;
                if (cond.lhs_col.tab_name != tab_name_ || cond.lhs_col.col_name != col_name) continue;
                if (cond.op == OP_EQ) {
                    has_eq = true;
                    eq_val = cond.rhs_val;
                    break;
                } else if (cond.op == OP_GT || cond.op == OP_GE) {
                    if (!has_lower) {
                        has_lower = true;
                        lower_val = cond.rhs_val;
                        lower_inclusive = (cond.op == OP_GE);
                    } else {
                        // choose tighter lower bound (max)
                        if (cond.rhs_val > lower_val || (cond.rhs_val == lower_val && cond.op == OP_GE)) {
                            lower_val = cond.rhs_val;
                            lower_inclusive = (cond.op == OP_GE);
                        }
                    }
                } else if (cond.op == OP_LT || cond.op == OP_LE) {
                    if (!has_upper) {
                        has_upper = true;
                        upper_val = cond.rhs_val;
                        upper_inclusive = (cond.op == OP_LE);
                    } else {
                        // choose tighter upper bound (min)
                        if (cond.rhs_val < upper_val || (cond.rhs_val == upper_val && cond.op == OP_LT)) {
                            upper_val = cond.rhs_val;
                            upper_inclusive = (cond.op == OP_LE);
                        }
                    }
                }
            }

            auto make_key = [&](Value& v) {
                if (v.raw == nullptr) v.init_raw(index_meta_.cols[0].len);
                std::vector<char> key(index_meta_.col_tot_len);
                memcpy(key.data(), v.raw->data, index_meta_.col_tot_len);
                return key;
            };

            if (has_eq) {
                auto key = make_key(eq_val);
                lower = ih->lower_bound(key.data());
                upper = ih->upper_bound(key.data());
            } else {
                if (has_lower) {
                    auto key = make_key(lower_val);
                    lower = lower_inclusive ? ih->lower_bound(key.data()) : ih->upper_bound(key.data());
                }
                if (has_upper) {
                    auto key = make_key(upper_val);
                    upper = upper_inclusive ? ih->upper_bound(key.data()) : ih->lower_bound(key.data());
                }
            }
        } else {
            // 多列索引：仅支持全等值匹配（按索引列顺序拼 key）
            bool all_eq = true;
            std::vector<Value> vals(index_meta_.col_num);
            for (size_t i = 0; i < index_meta_.col_num; ++i) {
                bool found = false;
                for (auto& cond : fed_conds_) {
                    if (!cond.is_rhs_val) continue;
                    if (cond.op != OP_EQ) continue;
                    if (cond.lhs_col.tab_name != tab_name_ || cond.lhs_col.col_name != index_meta_.cols[i].name)
                        continue;
                    vals[i] = cond.rhs_val;
                    found = true;
                    break;
                }
                if (!found) {
                    all_eq = false;
                    break;
                }
            }
            if (all_eq) {
                std::vector<char> key(index_meta_.col_tot_len);
                int off = 0;
                for (size_t i = 0; i < index_meta_.col_num; ++i) {
                    if (vals[i].raw == nullptr) vals[i].init_raw(index_meta_.cols[i].len);
                    memcpy(key.data() + off, vals[i].raw->data, index_meta_.cols[i].len);
                    off += index_meta_.cols[i].len;
                }
                lower = ih->lower_bound(key.data());
                upper = ih->upper_bound(key.data());
            }
        }

        // 间隙锁：锁住扫描上界的后继记录（或 supremum）
        lock_upper_gap(upper, ih);

        scan_ = std::make_unique<IxScan>(ih, lower, upper, sm_manager_->get_bpm());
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