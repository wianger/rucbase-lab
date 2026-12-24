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

#include <memory>

#include "execution/executor_abstract.h"
#include "parser/ast.h"

/* 为已经通过analyze()检查的语句生成算子树 */
std::unique_ptr<AbstractExecutor> make_plan(SmManager* sm, InsertStmt& stmt, Context* context);
std::unique_ptr<AbstractExecutor> make_plan(SmManager* sm, DeleteStmt& stmt, Context* context);
std::unique_ptr<AbstractExecutor> make_plan(SmManager* sm, UpdateStmt& stmt, Context* context);
std::unique_ptr<AbstractExecutor> make_plan(SmManager* sm, SelectStmt& stmt, Context* context);
