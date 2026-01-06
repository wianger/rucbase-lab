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

#include "record/bitmap.h"
#include "record/rm_defs.h"
#include "rm_file_handle.h"

/**
 * @brief 初始化file_handle和rid
 * @param file_handle
 */
RmScan::RmScan(const RmFileHandle* file_handle) : file_handle_(file_handle), rid_{RM_FIRST_RECORD_PAGE, RM_NO_PAGE} {
    // TODO:
    // 初始化file_handle和rid（指向第一个存放了记录的位置）
    next();
}

/**
 * @brief 找到文件中下一个存放了记录的位置
 */
void RmScan::next() {
    // TODO:
    // 找到文件中下一个存放了记录的非空闲位置，用rid_来指向这个位置
    if (is_end()) return;

    const auto& file_hdr = file_handle_->file_hdr_;
    int start_page;
    int start_slot;
    start_page = rid_.page_no;
    start_slot = rid_.slot_no;

    for (int page_no = start_page; page_no < file_hdr.num_pages; ++page_no) {
        auto page_handle = file_handle_->fetch_page_handle(page_no);
        int search_start = (page_no == start_page) ? start_slot : -1;
        int slot_no = Bitmap::next_bit(true, page_handle.bitmap, file_hdr.num_records_per_page, search_start);
        if (slot_no < file_hdr.num_records_per_page) {
            rid_ = Rid{page_no, slot_no};
            file_handle_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
            return;
        }
        file_handle_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
    }

    rid_ = Rid{RM_NO_PAGE, RM_NO_PAGE};
}

/**
 * @brief ​ 判断是否到达文件末尾
 */
bool RmScan::is_end() const {
    // TODO: 修改返回值
    return rid_ == Rid{-1, -1};
}

/**
 * @brief RmScan内部存放的rid
 */
Rid RmScan::rid() const { return rid_; }