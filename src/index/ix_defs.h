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

#include <cassert>
#include <cstring>
#include <vector>

#include "defs.h"
#include "storage/buffer_pool_manager.h"

constexpr int IX_NO_PAGE = -1;
constexpr int IX_FILE_HDR_PAGE = 0;
constexpr int IX_LEAF_HEADER_PAGE = 1;
constexpr int IX_INIT_ROOT_PAGE = 2;
constexpr int IX_INIT_NUM_PAGES = 3;

/* 索引文件头中长度固定的部分 */
struct IxFileHdrFixed {
    page_id_t first_free_page_no_;  // 文件中第一个空闲的磁盘页面的页面号，被删除的结点通过next_free_page_no组成链表
    int num_pages_;                 // 磁盘文件中页面的数量（包括空闲页面），即下一个新页面的页号
    page_id_t root_page_;           // B+树根节点对应的页面号
    int col_num_;                   // 索引包含的字段数量
    int col_tot_len_;               // 索引包含的字段的总长度
    int btree_order_;               // 每个结点最多可插入的键值对数量
    int keys_size_;                 // 结点中键数组占用的空间，大于等于(btree_order + 1) * col_tot_len
    page_id_t first_leaf_;          // 首叶节点对应的页号，空树时为IX_LEAF_HEADER_PAGE
    page_id_t last_leaf_;           // 尾叶节点对应的页号，空树时为IX_LEAF_HEADER_PAGE
};

/* 索引文件头，在磁盘上依次存放固定部分、所有字段的类型、所有字段的长度 */
struct IxFileHdr : IxFileHdrFixed {
    std::vector<ColType> col_types_;
    std::vector<int> col_lens_;

    std::vector<char> serialize() const {
        const size_t types_size = col_num_ * sizeof(ColType), lens_size = col_num_ * sizeof(int);
        std::vector<char> data(sizeof(IxFileHdrFixed) + types_size + lens_size);
        memcpy(data.data(), static_cast<const IxFileHdrFixed*>(this), sizeof(IxFileHdrFixed));
        memcpy(data.data() + sizeof(IxFileHdrFixed), col_types_.data(), types_size);
        memcpy(data.data() + sizeof(IxFileHdrFixed) + types_size, col_lens_.data(), lens_size);
        return data;
    }

    void deserialize(const char* src) {
        memcpy(static_cast<IxFileHdrFixed*>(this), src, sizeof(IxFileHdrFixed));
        src += sizeof(IxFileHdrFixed);
        const auto* types = reinterpret_cast<const ColType*>(src);
        const auto* lens = reinterpret_cast<const int*>(src + col_num_ * sizeof(ColType));
        col_types_.assign(types, types + col_num_);
        col_lens_.assign(lens, lens + col_num_);
    }
};

class IxPageHdr {
   public:
    page_id_t next_free_page_no;  // 空闲页面链表中的下一个页面，仅对已删除的结点有效
    page_id_t parent;             // 父亲节点所在页面的叶号
    int num_key;                  // # current keys (always equals to #child - 1) 已插入的keys数量，key_idx∈[0,num_key)
    bool is_leaf;                 // 是否为叶节点
    page_id_t prev_leaf;          // previous leaf node's page_no, effective only when is_leaf is true
    page_id_t next_leaf;          // next leaf node's page_no, effective only when is_leaf is true
};

using Iid = Rid;  // 索引项在索引文件中的位置
