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

#include "rm_file_handle.h"

/* 按顺序遍历表中的所有记录 */
class RmScan {
    const RmFileHandle* file_handle_;
    Rid rid_;

   public:
    explicit RmScan(const RmFileHandle* file_handle);

    void next();

    bool is_end() const { return rid_.page_no == RM_NO_PAGE; }

    Rid rid() const { return rid_; }
};
