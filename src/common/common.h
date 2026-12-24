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

#include <cstring>
#include <string>

#include "defs.h"
#include "errors.h"

struct TabCol {
    std::string tab_name;  // 语法分析得到的字段可能没有表名，由analyze()补全
    std::string col_name;
};

/* 常量，raw为其在记录中的存储格式 */
struct Value {
    ColType type;
    std::string raw;

    template <typename T>
    static Value of(ColType type, T v) {
        return {type, std::string(reinterpret_cast<const char*>(&v), sizeof(v))};
    }

    /* 转换为指定字段的类型和长度。整数可以隐式转换为浮点数，字符串用'\0'补齐 */
    void convert_to(ColType col_type, int len) {
        if (type == TYPE_INT && col_type == TYPE_FLOAT) {
            int v;
            memcpy(&v, raw.data(), sizeof(v));
            *this = of(TYPE_FLOAT, static_cast<float>(v));
        }
        if (type != col_type) {
            throw IncompatibleTypeError(coltype2str(col_type), coltype2str(type));
        }
        if (raw.size() > static_cast<size_t>(len)) {
            throw StringOverflowError();
        }
        raw.resize(len, '\0');
    }
};

enum CompOp { OP_EQ, OP_NE, OP_LT, OP_GT, OP_LE, OP_GE };

struct Condition {
    TabCol lhs_col;
    CompOp op;
    bool is_rhs_val;  // 右侧是常量（rhs_val）还是字段（rhs_col）
    TabCol rhs_col;
    Value rhs_val;
};

struct SetClause {
    std::string col_name;
    Value rhs;
};
