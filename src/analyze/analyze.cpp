/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "analyze.h"

#include <algorithm>

namespace {

/* 在给定的表中查找字段，并补全表名 */
const ColMeta& resolve(DbMeta& db, const std::vector<std::string>& tabs, TabCol& target) {
    const ColMeta* found = nullptr;
    for (auto& tab_name : tabs) {
        if (!target.tab_name.empty() && target.tab_name != tab_name) {
            continue;
        }
        for (auto& col : db.get_table(tab_name).cols) {
            if (col.name != target.col_name) continue;
            if (found != nullptr) throw AmbiguousColumnError(target.col_name);
            found = &col;
        }
    }
    if (found == nullptr) {
        throw ColumnNotFoundError(target.tab_name.empty() ? target.col_name : target.tab_name + '.' + target.col_name);
    }
    target.tab_name = found->tab_name;
    return *found;
}

void check_conds(DbMeta& db, const std::vector<std::string>& tabs, std::vector<Condition>& conds) {
    for (auto& cond : conds) {
        const ColMeta& lhs = resolve(db, tabs, cond.lhs_col);
        if (cond.is_rhs_val) {
            cond.rhs_val.convert_to(lhs.type, lhs.len);
        } else if (const ColMeta& rhs = resolve(db, tabs, cond.rhs_col); lhs.type != rhs.type) {
            throw IncompatibleTypeError(coltype2str(lhs.type), coltype2str(rhs.type));
        }
    }
}

}  // namespace

void analyze(DbMeta& db, InsertStmt& stmt) {
    const auto& cols = db.get_table(stmt.tab_name).cols;
    if (stmt.values.size() != cols.size()) {
        throw InvalidValueCountError();
    }
    for (size_t i = 0; i < cols.size(); i++) {
        stmt.values[i].convert_to(cols[i].type, cols[i].len);
    }
}

void analyze(DbMeta& db, DeleteStmt& stmt) {
    db.get_table(stmt.tab_name);  // 没有条件时也要检查表是否存在
    check_conds(db, {stmt.tab_name}, stmt.conds);
}

void analyze(DbMeta& db, UpdateStmt& stmt) {
    for (auto& clause : stmt.set_clauses) {
        TabCol target{stmt.tab_name, clause.col_name};
        const ColMeta& col = resolve(db, {stmt.tab_name}, target);
        clause.rhs.convert_to(col.type, col.len);
    }
    check_conds(db, {stmt.tab_name}, stmt.conds);
}

void analyze(DbMeta& db, SelectStmt& stmt) {
    const bool select_all = stmt.cols.empty();
    for (auto& tab_name : stmt.tabs) {
        if (std::count(stmt.tabs.begin(), stmt.tabs.end(), tab_name) > 1) {
            throw InternalError("Duplicate table in FROM clause: " + tab_name);  // 不支持别名，无法区分两张相同的表
        }
        for (auto& col : db.get_table(tab_name).cols) {
            if (select_all) stmt.cols.push_back({col.tab_name, col.name});
        }
    }
    for (auto& col : stmt.cols) {
        resolve(db, stmt.tabs, col);
    }
    check_conds(db, stmt.tabs, stmt.conds);
    if (stmt.order) {
        resolve(db, stmt.tabs, stmt.order->col);
    }
}
