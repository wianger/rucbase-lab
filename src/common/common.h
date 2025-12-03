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
#include <cassert>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "defs.h"
#include "errors.h"
#include "record/rm_defs.h"
#include "system/sm_meta.h"

struct TabCol {
    std::string tab_name;
    std::string col_name;

    friend bool operator<(const TabCol& x, const TabCol& y) {
        return std::make_pair(x.tab_name, x.col_name) < std::make_pair(y.tab_name, y.col_name);
    }
};

struct Value {
    ColType type;  // type of value
    union {
        int int_val;      // int value
        float float_val;  // float value
    };
    std::string str_val;  // string value

    std::shared_ptr<RmRecord> raw;  // raw record buffer

    void set_int(int int_val_) {
        type = TYPE_INT;
        int_val = int_val_;
    }

    void set_float(float float_val_) {
        type = TYPE_FLOAT;
        float_val = float_val_;
    }

    void set_str(std::string str_val_) {
        type = TYPE_STRING;
        str_val = std::move(str_val_);
    }

    void init_raw(int len) {
        assert(raw == nullptr);
        raw = std::make_shared<RmRecord>(len);
        if (type == TYPE_INT) {
            assert(len == sizeof(int));
            *(int*)(raw->data) = int_val;
        } else if (type == TYPE_FLOAT) {
            assert(len == sizeof(float));
            *(float*)(raw->data) = float_val;
        } else if (type == TYPE_STRING) {
            if (len < (int)str_val.size()) throw StringOverflowError();
            memset(raw->data, 0, len);
            memcpy(raw->data, str_val.c_str(), str_val.size());
        }
    }

    bool operator==(const Value& other) const {
        if (type != other.type) throw UnixError();
        if (type == TYPE_INT)
            return int_val == other.int_val;
        else if (type == TYPE_FLOAT)
            return float_val == other.float_val;
        else if (type == TYPE_STRING)
            return str_val == other.str_val;
        return false;
    }

    bool operator!=(const Value& other) const { return !(*this == other); }

    bool operator<(const Value& other) const {
        if (type != other.type) throw UnixError();
        if (type == TYPE_INT)
            return int_val < other.int_val;
        else if (type == TYPE_FLOAT)
            return float_val < other.float_val;
        else if (type == TYPE_STRING)
            return str_val < other.str_val;
        throw UnixError();
    }

    bool operator<=(const Value& other) const { return *this < other || *this == other; }

    bool operator>(const Value& other) const { return !(*this <= other); }

    bool operator>=(const Value& other) const { return !(*this < other); };
};

enum CompOp { OP_EQ, OP_NE, OP_LT, OP_GT, OP_LE, OP_GE };

struct Condition {
    TabCol lhs_col;   // left-hand side column
    CompOp op;        // comparison operator
    bool is_rhs_val;  // true if right-hand side is a value (not a column)
    TabCol rhs_col;   // right-hand side column
    Value rhs_val;    // right-hand side value

    bool eval_conds(const char* key, const std::vector<ColMeta>& cols) const {
        Value _lhs_val, _rhs_val;
        auto lhs_it =
            std::find_if(cols.begin(), cols.end(), [&](const ColMeta& col) { return col.name == lhs_col.col_name; });
        if (lhs_it == cols.end()) throw ColumnNotFoundError(lhs_col.col_name);
        auto lhs_offset = lhs_it->offset;
        auto lhs_type = lhs_it->type;
        const char* lhs_data = key + lhs_offset;
        if (lhs_type == TYPE_INT)
            _lhs_val.set_int(*(int*)(lhs_data));
        else if (lhs_type == TYPE_FLOAT)
            _lhs_val.set_float(*(float*)(lhs_data));
        else if (lhs_type == TYPE_STRING)
            _lhs_val.set_str(std::string(lhs_data, lhs_it->len));
        if (is_rhs_val) {
            _rhs_val = rhs_val;
        } else {
            auto rhs_it = std::find_if(cols.begin(), cols.end(),
                                       [&](const ColMeta& col) { return col.name == rhs_col.col_name; });
            if (rhs_it == cols.end()) throw ColumnNotFoundError(rhs_col.col_name);
            auto rhs_offset = rhs_it->offset;
            auto rhs_type = rhs_it->type;
            const char* rhs_data = key + rhs_offset;
            if (rhs_type == TYPE_INT)
                _rhs_val.set_int(*(int*)(rhs_data));
            else if (rhs_type == TYPE_FLOAT)
                _rhs_val.set_float(*(float*)(rhs_data));
            else if (rhs_type == TYPE_STRING)
                _rhs_val.set_str(std::string(rhs_data, rhs_it->len));
        }
        switch (op) {
            case OP_EQ:
                return _lhs_val == _rhs_val;
            case OP_NE:
                return _lhs_val != _rhs_val;
            case OP_LT:
                return _lhs_val < _rhs_val;
            case OP_GT:
                return _lhs_val > _rhs_val;
            case OP_LE:
                return _lhs_val <= _rhs_val;
            case OP_GE:
                return _lhs_val >= _rhs_val;
            default:
                throw UnixError();
        }
    };
};

struct SetClause {
    TabCol lhs;
    Value rhs;
};