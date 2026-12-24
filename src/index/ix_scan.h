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

#include "ix_index_handle.h"

/**
 * 按顺序遍历叶子结点，每一步都会获取树级读闩，但两步之间不持有闩，
 * 因此只能用于没有并发修改的场景；执行器使用IxIndexHandle::scan_range()
 */
class IxScan {
    const IxIndexHandle* ih_;
    Iid iid_;  // 初始为lower（用于遍历的指针）
    Iid end_;  // 初始为upper

   public:
    IxScan(const IxIndexHandle* ih, const Iid& lower, const Iid& upper, BufferPoolManager*)
        : ih_(ih), iid_(lower), end_(upper) {}

    void next();

    bool is_end() const { return iid_ == end_; }

    Rid rid() const { return ih_->get_rid(iid_); }

    const Iid& iid() const { return iid_; }
};
