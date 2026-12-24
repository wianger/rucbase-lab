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

#include "parser/ast.h"
#include "system/sm_meta.h"

/* 语义检查：补全字段的表名，展开select *，检查字段和类型，把常量转换为字段的类型。直接修改stmt */
void analyze(DbMeta& db, InsertStmt& stmt);
void analyze(DbMeta& db, DeleteStmt& stmt);
void analyze(DbMeta& db, UpdateStmt& stmt);
void analyze(DbMeta& db, SelectStmt& stmt);
