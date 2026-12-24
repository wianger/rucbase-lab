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
#include <functional>

#include "common/config.h"

/**
 * @description: 存储层每个Page的id的声明
 */
struct PageId {
    int fd = -1;  // Page所在的磁盘文件的句柄
    page_id_t page_no = INVALID_PAGE_ID;

    bool operator==(const PageId&) const = default;
};

template <>
struct std::hash<PageId> {
    size_t operator()(const PageId& id) const {
        return std::hash<uint64_t>()(static_cast<uint64_t>(static_cast<uint32_t>(id.fd)) << 32 |
                                     static_cast<uint32_t>(id.page_no));
    }
};

/**
 * @description: Page类声明, Page是RMDB数据块的单位、是负责数据操作Record模块的操作对象，
 * Page对象在磁盘上有文件存储, 若在Buffer中则有帧偏移, 并非特指Buffer或Disk上的数据
 */
class Page {
    friend class BufferPoolManager;

   public:
    PageId get_page_id() const { return id_; }

    char* get_data() { return data_; }

   private:
    PageId id_;
    char data_[PAGE_SIZE] = {};
    bool is_dirty_ = false;
    int pin_count_ = 0;
};
