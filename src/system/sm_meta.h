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
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "defs.h"
#include "errors.h"

/* 以下各元数据结构通过重载的<<和>>，以文本形式保存在DB_META_NAME文件中 */

/* 字段元数据 */
struct ColMeta {
    std::string tab_name;  // 字段所属表名称
    std::string name;      // 字段名称
    ColType type;          // 字段类型
    int len;               // 字段长度
    int offset;            // 字段位于记录中的偏移量

    friend std::ostream& operator<<(std::ostream& os, const ColMeta& col) {
        return os << col.tab_name << ' ' << col.name << ' ' << col.type << ' ' << col.len << ' ' << col.offset << '\n';
    }

    friend std::istream& operator>>(std::istream& is, ColMeta& col) {
        int type;
        is >> col.tab_name >> col.name >> type >> col.len >> col.offset;
        col.type = static_cast<ColType>(type);
        return is;
    }
};

template <typename T>
std::ostream& operator<<(std::ostream& os, const std::vector<T>& items) {
    os << items.size() << '\n';
    for (auto& item : items) os << item;
    return os;
}

template <typename T>
std::istream& operator>>(std::istream& is, std::vector<T>& items) {
    size_t n = 0;
    is >> n;
    items.resize(n);
    for (auto& item : items) is >> item;
    return is;
}

/* 索引元数据 */
struct IndexMeta {
    int col_tot_len = 0;        // 索引字段长度总和
    std::vector<ColMeta> cols;  // 索引包含的字段

    std::vector<std::string> col_names() const {
        std::vector<std::string> names;
        for (auto& col : cols) names.push_back(col.name);
        return names;
    }

    friend std::ostream& operator<<(std::ostream& os, const IndexMeta& index) {
        return os << index.col_tot_len << ' ' << index.cols;
    }

    friend std::istream& operator>>(std::istream& is, IndexMeta& index) {
        return is >> index.col_tot_len >> index.cols;
    }
};

/* 表元数据 */
struct TabMeta {
    std::string name;                // 表名称
    std::vector<ColMeta> cols;       // 表包含的字段
    std::vector<IndexMeta> indexes;  // 表上建立的索引

    /* 查找由指定字段组成的索引，不存在时返回indexes.end() */
    std::vector<IndexMeta>::iterator find_index(const std::vector<std::string>& col_names) {
        return std::find_if(indexes.begin(), indexes.end(),
                            [&](const IndexMeta& index) { return index.col_names() == col_names; });
    }

    friend std::ostream& operator<<(std::ostream& os, const TabMeta& tab) {
        return os << tab.name << '\n' << tab.cols << tab.indexes;
    }

    friend std::istream& operator>>(std::istream& is, TabMeta& tab) {
        return is >> tab.name >> tab.cols >> tab.indexes;
    }
};

/* 数据库元数据 */
struct DbMeta {
    std::map<std::string, TabMeta> tabs;

    TabMeta& get_table(const std::string& tab_name) {
        auto pos = tabs.find(tab_name);
        if (pos == tabs.end()) {
            throw TableNotFoundError(tab_name);
        }
        return pos->second;
    }

    friend std::ostream& operator<<(std::ostream& os, const DbMeta& db) {
        os << db.tabs.size() << '\n';
        for (auto& [_, tab] : db.tabs) os << tab;
        return os;
    }

    friend std::istream& operator>>(std::istream& is, DbMeta& db) {
        size_t n = 0;
        is >> n;
        for (TabMeta tab; n > 0 && is >> tab; n--) db.tabs[tab.name] = tab;
        return is;
    }
};
