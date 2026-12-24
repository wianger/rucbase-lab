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
#include <mutex>
#include <unordered_map>

#include "replacer/replacer.h"

/* LRU替换策略，管理没有被pin的帧 */
class LRUReplacer : public Replacer {
   public:
    /* num_pages为最多需要管理的帧数，与缓冲池的容量相同 */
    explicit LRUReplacer(size_t num_pages) : max_size_(num_pages) { LRUhash_.reserve(num_pages); }

    bool victim(frame_id_t* frame_id) override;

    void pin(frame_id_t frame_id) override;

    void unpin(frame_id_t frame_id) override;

    size_t Size() override;

   private:
    std::mutex latch_;
    std::list<frame_id_t> LRUlist_;                                            // 首部是最近被unpin的，尾部最先被淘汰
    std::unordered_map<frame_id_t, std::list<frame_id_t>::iterator> LRUhash_;  // 帧在LRUlist_中的位置
    size_t max_size_;
};
