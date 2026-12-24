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

#include <cstdint>
#include <string>


static constexpr int INVALID_PAGE_ID = -1;
static constexpr int PAGE_SIZE = 4096;          // 页面大小 4KB
#ifndef RMDB_BUFFER_POOL_SIZE  // 可以在编译时指定，用于测试频繁换页的情况
#define RMDB_BUFFER_POOL_SIZE 65536
#endif
static constexpr int BUFFER_POOL_SIZE = RMDB_BUFFER_POOL_SIZE;  // 缓冲池的帧数，默认256MB

using frame_id_t = int32_t;  // 帧号，页在缓冲池中的存储单元称为帧，一帧对应一页
using page_id_t = int32_t;   // 页号
using txn_id_t = int32_t;    // 事务ID

static const std::string DB_META_NAME = "db.meta";
