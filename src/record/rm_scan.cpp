/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "rm_scan.h"

RmScan::RmScan(const RmFileHandle* file_handle) : file_handle_(file_handle) {
    // 从第一个记录页的"第-1个槽位"开始，next()会移动到第一条记录
    rid_ = Rid{RM_FIRST_RECORD_PAGE, -1};
    next();
}

/**
 * @brief 找到文件中下一个存放了记录的位置
 */
void RmScan::next() {
    if (is_end()) {
        return;
    }
    const int max_n = file_handle_->file_hdr_.num_records_per_page;
    while (true) {
        if (!page_) {
            std::shared_lock latch{file_handle_->latch_};
            if (rid_.page_no >= file_handle_->file_hdr_.num_pages) {
                rid_ = Rid{RM_NO_PAGE, -1};
                return;
            }
            page_.emplace(file_handle_->fetch_page_handle(rid_.page_no));
        }
        rid_.slot_no = Bitmap::next_bit(true, page_->bitmap, max_n, rid_.slot_no);
        if (rid_.slot_no < max_n) {
            return;
        }
        page_.reset();
        rid_ = Rid{rid_.page_no + 1, -1};
    }
}
