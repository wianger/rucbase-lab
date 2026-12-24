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

#include <list>
#include <memory>
#include <mutex>
#include <numeric>
#include <unordered_map>
#include <vector>

#include "disk_manager.h"
#include "errors.h"
#include "page.h"
#include "replacer/lru_replacer.h"

class BufferPoolManager {
   private:
    std::vector<Page> pages_;                            // 所有的帧
    std::unordered_map<PageId, frame_id_t> page_table_;  // 页面所在的帧
    std::list<frame_id_t> free_list_;                    // 空闲帧编号的链表
    DiskManager* disk_manager_;
    std::unique_ptr<Replacer> replacer_;  // 置换策略，管理没有被pin的帧
    std::mutex latch_;                    // 用于共享数据结构的并发控制

   public:
    BufferPoolManager(size_t pool_size, DiskManager* disk_manager)
        : pages_(pool_size),
          free_list_(pool_size),
          disk_manager_(disk_manager),
          replacer_(std::make_unique<LRUReplacer>(pool_size)) {
        page_table_.reserve(pool_size);
        std::iota(free_list_.begin(), free_list_.end(), 0);
    }

    BufferPoolManager(const BufferPoolManager&) = delete;
    BufferPoolManager& operator=(const BufferPoolManager&) = delete;

    Page* fetch_page(PageId page_id);

    bool unpin_page(PageId page_id, bool is_dirty);

    bool flush_page(PageId page_id);

    Page* new_page(PageId* page_id);

    bool delete_page(PageId page_id);

    void flush_all_pages(int fd);

    void drop_all_pages(int fd);

   private:
    bool find_victim_page(frame_id_t* frame_id);

    void update_page(Page* page, PageId new_page_id, frame_id_t new_frame_id);

    void write_back(Page* page);
};
