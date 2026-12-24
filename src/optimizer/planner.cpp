/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "planner.h"

#include <algorithm>
#include <iterator>
#include <set>

#include "execution/execution_sort.h"
#include "execution/executor_delete.h"
#include "execution/executor_index_scan.h"
#include "execution/executor_insert.h"
#include "execution/executor_nestedloop_join.h"
#include "execution/executor_projection.h"
#include "execution/executor_seq_scan.h"
#include "execution/executor_update.h"

namespace {

/**
 * @brief 为单表扫描选择索引，没有可用的索引时返回nullptr
 *
 * 匹配规则为最左前缀匹配：从索引的第一个字段开始，连续的若干个字段上有等值条件，其后至多一个字段上有范围条件。
 * 与where条件的书写顺序无关。有多个可用的索引时，优先选择匹配等值条件最多的，其次选择带有范围条件的。
 */
const IndexMeta* choose_index(const TabMeta& tab, const std::vector<Condition>& conds) {
    auto has_cond = [&](const ColMeta& col, bool equal) {
        return std::any_of(conds.begin(), conds.end(), [&](const Condition& cond) {
            return cond.is_rhs_val && cond.lhs_col.col_name == col.name &&
                   (equal ? cond.op == OP_EQ : cond.op != OP_EQ && cond.op != OP_NE);
        });
    };
    const IndexMeta* best = nullptr;
    int best_score = 0;
    for (auto& index : tab.indexes) {
        int score = 0;
        auto col = index.cols.begin();
        for (; col != index.cols.end() && has_cond(*col, true); ++col) {
            score += 2;
        }
        // 所有字段都有等值条件时，是唯一索引上的点查询，至多返回一条记录
        if (col == index.cols.end() || has_cond(*col, false)) {
            score++;
        }
        if (score > best_score) {
            best = &index;
            best_score = score;
        }
    }
    return best;
}

std::unique_ptr<AbstractExecutor> plan_scan(SmManager* sm, const std::string& tab_name, std::vector<Condition> conds,
                                            Context* context) {
    if (const IndexMeta* index = choose_index(sm->db_.get_table(tab_name), conds)) {
        return std::make_unique<IndexScanExecutor>(sm, tab_name, std::move(conds), *index, context);
    }
    return std::make_unique<SeqScanExecutor>(sm, tab_name, conds, context);
}

/**
 * @brief 生成左深连接树。每次优先选择与已连接的表之间有条件的表，避免不必要的笛卡尔积；
 *        每个条件都在它涉及的表全部可用的最低一层执行
 */
std::unique_ptr<AbstractExecutor> plan_join(SmManager* sm, std::vector<std::string> tabs, std::vector<Condition> conds,
                                            Context* context) {
    std::set<std::string> joined;
    // 取出涉及的表全部位于available中的条件
    auto take_conds = [&](const std::set<std::string>& available) {
        auto taken = std::stable_partition(conds.begin(), conds.end(), [&](const Condition& cond) {
            return !available.count(cond.lhs_col.tab_name) ||
                   (!cond.is_rhs_val && !available.count(cond.rhs_col.tab_name));
        });
        std::vector<Condition> result(std::make_move_iterator(taken), std::make_move_iterator(conds.end()));
        conds.erase(taken, conds.end());
        return result;
    };
    auto is_linked = [&](const std::string& tab_name) {
        return std::any_of(conds.begin(), conds.end(), [&](const Condition& cond) {
            const std::string &lhs = cond.lhs_col.tab_name, &rhs = cond.rhs_col.tab_name;
            if (cond.is_rhs_val || lhs == rhs || (lhs != tab_name && rhs != tab_name)) return false;
            return joined.empty() || joined.count(lhs == tab_name ? rhs : lhs);
        });
    };

    std::unique_ptr<AbstractExecutor> plan;
    while (!tabs.empty()) {
        auto next = std::find_if(tabs.begin(), tabs.end(), is_linked);
        if (next == tabs.end()) next = tabs.begin();
        const std::string tab_name = *next;
        tabs.erase(next);
        auto scan = plan_scan(sm, tab_name, take_conds({tab_name}), context);
        joined.insert(tab_name);
        plan = plan == nullptr ? std::move(scan)
                               : std::make_unique<NestedLoopJoinExecutor>(std::move(plan), std::move(scan),
                                                                          take_conds(joined), context);
    }
    return plan;
}

}  // namespace

std::unique_ptr<AbstractExecutor> make_plan(SmManager* sm, InsertStmt& stmt, Context* context) {
    return std::make_unique<InsertExecutor>(sm, stmt.tab_name, std::move(stmt.values), context);
}

std::unique_ptr<AbstractExecutor> make_plan(SmManager* sm, DeleteStmt& stmt, Context* context) {
    return std::make_unique<DeleteExecutor>(sm, stmt.tab_name, plan_scan(sm, stmt.tab_name, stmt.conds, context),
                                            context);
}

std::unique_ptr<AbstractExecutor> make_plan(SmManager* sm, UpdateStmt& stmt, Context* context) {
    return std::make_unique<UpdateExecutor>(sm, stmt.tab_name, std::move(stmt.set_clauses),
                                            plan_scan(sm, stmt.tab_name, stmt.conds, context), context);
}

std::unique_ptr<AbstractExecutor> make_plan(SmManager* sm, SelectStmt& stmt, Context* context) {
    auto plan = plan_join(sm, stmt.tabs, stmt.conds, context);
    if (stmt.order) {
        plan = std::make_unique<SortExecutor>(std::move(plan), stmt.order->col, stmt.order->is_desc);
    }
    return std::make_unique<ProjectionExecutor>(std::move(plan), stmt.cols);
}
