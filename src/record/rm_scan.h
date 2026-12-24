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

#include <optional>

#include "rm_file_handle.h"

/* 按顺序遍历表中的所有记录。读取页面内容时不持有闩，调用者需要保证扫描期间没有并发修改，例如持有表级共享锁 */
class RmScan {
    const RmFileHandle* file_handle_;
    Rid rid_;
    std::optional<RmPageHandle> page_;  // rid_所在的页面，保持pin以避免逐行访问缓冲池

   public:
    explicit RmScan(const RmFileHandle* file_handle);

    void next();

    bool is_end() const { return rid_.page_no == RM_NO_PAGE; }

    Rid rid() const { return rid_; }

    /* 当前记录的内容，在调用next()之前有效 */
    const char* data() const { return page_->get_slot(rid_.slot_no); }
};
