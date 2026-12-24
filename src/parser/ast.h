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

#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "common/common.h"

struct ColDef {
    std::string name;
    ColType type;
    int len;
};

struct Help {};
struct ShowTables {};
struct TxnBegin {};
struct TxnCommit {};
struct TxnAbort {};

struct DescTable {
    std::string tab_name;
};

struct CreateTable {
    std::string tab_name;
    std::vector<ColDef> cols;
};

struct DropTable {
    std::string tab_name;
};

struct CreateIndex {
    std::string tab_name;
    std::vector<std::string> col_names;
};

struct DropIndex {
    std::string tab_name;
    std::vector<std::string> col_names;
};

struct InsertStmt {
    std::string tab_name;
    std::vector<Value> values;
};

struct DeleteStmt {
    std::string tab_name;
    std::vector<Condition> conds;
};

struct UpdateStmt {
    std::string tab_name;
    std::vector<SetClause> set_clauses;
    std::vector<Condition> conds;
};

struct OrderBy {
    TabCol col;
    bool is_desc;
};

struct SelectStmt {
    std::vector<TabCol> cols;  // 为空表示select *
    std::vector<std::string> tabs;
    std::vector<Condition> conds;
    std::optional<OrderBy> order;
};

/* 一条语句，monostate表示输入中没有语句（例如只有注释） */
using Statement = std::variant<std::monostate, Help, ShowTables, DescTable, TxnBegin, TxnCommit, TxnAbort, CreateTable,
                               DropTable, CreateIndex, DropIndex, InsertStmt, DeleteStmt, UpdateStmt, SelectStmt>;

/* 语法分析，输入有误时抛出SyntaxError。没有全局状态，可以并发调用 */
Statement parse_sql(const std::string& sql);
