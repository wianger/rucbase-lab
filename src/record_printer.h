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
#include <string>
#include <vector>

#include "common/context.h"

/* output.txt中的一行 */
inline std::string output_line(const std::vector<std::string>& row) {
    std::string line = "|";
    for (auto& cell : row) {
        line += " " + cell + " |";
    }
    return line + "\n";
}

/* 将结果以表格形式写入返回给客户端的结果。列宽固定，过长的内容会超出边框，但不会被截断 */
class RecordPrinter {
    static constexpr size_t COL_WIDTH = 16;
    size_t num_cols_;
    std::string& result_;

   public:
    RecordPrinter(size_t num_cols, Context* context) : num_cols_(num_cols), result_(context->result_) {}

    void print_separator() {
        for (size_t i = 0; i < num_cols_; i++) {
            result_ += "+" + std::string(COL_WIDTH + 2, '-');
        }
        result_ += "+\n";
    }

    void print_record(const std::vector<std::string>& row) {
        for (auto& cell : row) {
            result_ += "| " + std::string(COL_WIDTH - std::min(cell.size(), COL_WIDTH), ' ') + cell + " ";
        }
        result_ += "|\n";
    }

    void print_header(const std::vector<std::string>& captions) {
        print_separator();
        print_record(captions);
        print_separator();
    }

    void print_record_count(size_t num_rec) { result_ += "Total record(s): " + std::to_string(num_rec) + '\n'; }
};
