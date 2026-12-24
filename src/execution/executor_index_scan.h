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

#include <algorithm>
#include <limits>
#include <optional>

#include "predicate.h"

class IndexScanExecutor : public AbstractExecutor {
   private:
    SmManager* sm_;
    std::string tab_name_;
    RmFileHandle* fh_;
    std::vector<ColMeta> cols_;
    std::vector<Condition> conds_;
    Predicate predicate_;
    IndexMeta index_;  // 使用的索引
    Context* context_;
    std::vector<Rid> rids_;             // 索引扫描得到的所有记录，已经加锁
    size_t pos_ = 0;                    // 当前记录在rids_中的位置
    std::optional<RmPageHandle> page_;  // 当前记录所在的页面，相邻的记录通常位于同一个页面

   public:
    IndexScanExecutor(SmManager* sm, std::string tab_name, std::vector<Condition> conds, IndexMeta index,
                      Context* context)
        : sm_(sm),
          tab_name_(std::move(tab_name)),
          fh_(sm->fhs_.at(tab_name_).get()),
          cols_(sm->db_.get_table(tab_name_).cols),
          conds_(std::move(conds)),
          predicate_(cols_, conds_),
          index_(std::move(index)),
          context_(context) {}

    size_t tupleLen() const override { return cols_.back().offset + cols_.back().len; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    bool is_end() const override { return pos_ >= rids_.size(); }

    void beginTuple() override {
        context_->lock_mgr_->lock_IS_on_table(context_->txn_, fh_->GetFd());
        // 在一次索引访问中取出所有结果并加锁，之后即使其他事务修改了B+树的结构，扫描也不受影响
        rids_ = sm_->get_index_handle(tab_name_, index_)->scan_range(make_range(), fh_->GetFd(), context_);
        pos_ = 0;
        find_match();
    }

    void nextTuple() override {
        pos_++;
        find_match();
    }

    std::unique_ptr<RmRecord> Next() override {
        return std::make_unique<RmRecord>(static_cast<int>(tupleLen()), page_->get_slot(rid().slot_no));
    }

    Rid rid() const override { return rids_[pos_]; }

   private:
    /* 从pos_开始，移动到第一条满足条件的记录 */
    void find_match() {
        for (; !is_end(); pos_++) {
            context_->check_cancelled();
            if (!page_ || page_->get_page_no() != rid().page_no) {
                page_.emplace(fh_->pin_page(rid().page_no));
            }
            if (predicate_.eval(page_->get_slot(rid().slot_no))) return;
        }
    }

    /**
     * @brief 根据扫描条件计算索引上的扫描范围
     * 依次处理索引的每个字段：等值条件同时确定上下界，并继续处理下一个字段；遇到第一个没有等值条件的字段时，
     * 使用该字段上的范围条件确定上下界，其余字段用该类型的最小值或最大值填充，由predicate_完成剩余的过滤
     */
    IxScanRange make_range() const {
        IxScanRange range;
        range.lower.resize(index_.col_tot_len);
        range.upper.resize(index_.col_tot_len);
        range.is_point = true;

        int offset = 0;
        for (auto& col : index_.cols) {
            char* lower = range.lower.data() + offset;
            char* upper = range.upper.data() + offset;
            offset += col.len;
            const Condition* eq = nullptr;
            if (range.is_point) {
                for (auto& cond : conds_) {
                    if (is_bound_on(cond, col) && cond.op == OP_EQ) eq = &cond;
                }
            }
            if (eq != nullptr) {
                memcpy(lower, eq->rhs_val.raw.data(), col.len);
                memcpy(upper, eq->rhs_val.raw.data(), col.len);
                continue;
            }
            fill_extreme(col, lower, false);
            fill_extreme(col, upper, true);
            if (range.is_point) {
                range.is_point = false;
                apply_bounds(range, col, lower, upper);
            }
        }
        // 边界不包含时，剩余字段需要取反方向的极值，才能跳过边界值对应的所有索引项
        if (!range.lower_inclusive) fill_suffix(range.lower, true);
        if (!range.upper_inclusive) fill_suffix(range.upper, false);
        return range;
    }

    bool is_bound_on(const Condition& cond, const ColMeta& col) const {
        return cond.is_rhs_val && cond.lhs_col.col_name == col.name;
    }

    /* 用字段上的范围条件收紧上下界，存在多个条件时取最严格的一个 */
    void apply_bounds(IxScanRange& range, const ColMeta& col, char* lower, char* upper) const {
        for (auto& cond : conds_) {
            if (!is_bound_on(cond, col)) continue;
            const char* value = cond.rhs_val.raw.data();
            if (cond.op == OP_GT || cond.op == OP_GE) {
                int cmp = ix_compare(value, lower, col.type, col.len);
                if (cmp > 0 || (cmp == 0 && cond.op == OP_GT)) {
                    memcpy(lower, value, col.len);
                    range.lower_inclusive = cond.op == OP_GE;
                }
            } else if (cond.op == OP_LT || cond.op == OP_LE) {
                int cmp = ix_compare(value, upper, col.type, col.len);
                if (cmp < 0 || (cmp == 0 && cond.op == OP_LT)) {
                    memcpy(upper, value, col.len);
                    range.upper_inclusive = cond.op == OP_LE;
                }
            }
        }
    }

    /* 将范围条件所在字段之后的所有字段填充为极值 */
    void fill_suffix(std::vector<char>& key, bool max) const {
        int offset = 0;
        bool in_prefix = true;
        for (auto& col : index_.cols) {
            if (!in_prefix) {
                fill_extreme(col, key.data() + offset, max);
            }
            in_prefix = in_prefix && std::any_of(conds_.begin(), conds_.end(), [&](const Condition& cond) {
                            return is_bound_on(cond, col) && cond.op == OP_EQ;
                        });
            offset += col.len;
        }
    }

    static void fill_extreme(const ColMeta& col, char* dest, bool max) {
        if (col.type == TYPE_INT) {
            int v = max ? std::numeric_limits<int>::max() : std::numeric_limits<int>::min();
            memcpy(dest, &v, sizeof(v));
        } else if (col.type == TYPE_FLOAT) {
            float v = max ? std::numeric_limits<float>::infinity() : -std::numeric_limits<float>::infinity();
            memcpy(dest, &v, sizeof(v));
        } else {
            memset(dest, max ? 0xff : 0x00, col.len);
        }
    }
};
