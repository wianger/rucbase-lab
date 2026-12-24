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

#include "executor_abstract.h"

/**
 * @description: 一组以AND连接的条件。构造时把字段名解析为记录中的偏移量，避免对每条记录重复查找字段
 */
class Predicate {
   public:
    /**
     * @param {vector<ColMeta>&} cols 输入记录包含的字段
     * @param {vector<Condition>&} conds 条件，已经通过analyze()检查
     */
    Predicate(const std::vector<ColMeta>& cols, const std::vector<Condition>& conds) {
        for (auto& cond : conds) {
            const ColMeta& lhs = find_col(cols, cond.lhs_col);
            Term term{lhs.type, cond.op, lhs.offset, lhs.len, 0, 0, cond.rhs_val.raw};
            if (cond.is_rhs_val) {
                term.rhs_len = static_cast<int>(term.rhs_val.size());
            } else {
                const ColMeta& rhs = find_col(cols, cond.rhs_col);
                term.rhs_offset = rhs.offset;
                term.rhs_len = rhs.len;
            }
            terms_.push_back(std::move(term));
        }
    }

    /** @brief 判断记录是否满足所有条件 */
    bool eval(const char* record) const {
        return std::all_of(terms_.begin(), terms_.end(), [&](const Term& term) { return term.eval(record); });
    }

   private:
    struct Term {
        ColType type;
        CompOp op;
        int lhs_offset, lhs_len;
        int rhs_offset, rhs_len;
        std::string rhs_val;  // 右侧为常量时非空

        bool eval(const char* record) const {
            const int cmp = compare(record + lhs_offset, rhs_val.empty() ? record + rhs_offset : rhs_val.data());
            switch (op) {
                case OP_EQ:
                    return cmp == 0;
                case OP_NE:
                    return cmp != 0;
                case OP_LT:
                    return cmp < 0;
                case OP_GT:
                    return cmp > 0;
                case OP_LE:
                    return cmp <= 0;
                case OP_GE:
                    return cmp >= 0;
            }
            throw InternalError("Unexpected comparison operator");
        }

        int compare(const char* lhs, const char* rhs) const {
            const int len = std::min(lhs_len, rhs_len);
            const int cmp = ix_compare(lhs, rhs, type, len);
            if (cmp != 0 || lhs_len == rhs_len) return cmp;
            // 两个CHAR字段的长度不同：公共前缀相等时，较长的一侧只要还有内容就更大
            const bool lhs_longer = lhs_len > rhs_len;
            if ((lhs_longer ? lhs : rhs)[len] == '\0') return 0;
            return lhs_longer ? 1 : -1;
        }
    };

    std::vector<Term> terms_;
};
