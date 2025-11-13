/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "ix_scan.h"

// Helper: ensure current leaf page is pinned and read-latched
void IxScan::ensure_current_leaf_latched() const {
    if (iid_.page_no == IX_NO_PAGE) return;
    if (cur_page_ != nullptr) {
        if (cur_page_->get_page_id().page_no == iid_.page_no) {
            return;  // already latched on correct page
        }
        // different page: release previous
        release_current_leaf();
    }
    // Pin and latch the current leaf page
    Page* p = bpm_->fetch_page(PageId{ih_->fd_, iid_.page_no});
    p->r_latch();
    cur_page_ = p;
}

void IxScan::release_current_leaf() const {
    if (cur_page_ == nullptr) return;
    cur_page_->r_unlatch();
    bpm_->unpin_page(cur_page_->get_page_id(), false);
    cur_page_ = nullptr;
}

IxScan::~IxScan() { release_current_leaf(); }

void IxScan::next() {
    assert(!is_end());
    ensure_current_leaf_latched();
    // Wrap current page in a node handle for key/rid ops
    IxNodeHandle node(ih_->file_hdr_, cur_page_);
    assert(node.is_leaf_page());
    assert(iid_.slot_no < node.get_size());
    // advance slot
    iid_.slot_no++;
    if (iid_.page_no != ih_->file_hdr_->last_leaf_ && iid_.slot_no == node.get_size()) {
        // move to next leaf: latch-couple next before releasing current
        page_id_t next_leaf = node.get_next_leaf();
        Page* next_p = bpm_->fetch_page(PageId{ih_->fd_, next_leaf});
        next_p->r_latch();
        // release current
        cur_page_->r_unlatch();
        bpm_->unpin_page(cur_page_->get_page_id(), false);
        // switch to next
        cur_page_ = next_p;
        iid_.slot_no = 0;
        iid_.page_no = next_leaf;
    }
}

Rid IxScan::rid() const {
    assert(!is_end());
    ensure_current_leaf_latched();
    IxNodeHandle node(ih_->file_hdr_, cur_page_);
    assert(node.is_leaf_page());
    assert(iid_.slot_no < node.get_size());
    return *node.get_rid(iid_.slot_no);
}