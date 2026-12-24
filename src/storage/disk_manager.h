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

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>

#include "common/config.h"
#include "errors.h"

/**
 * @description: DiskManager的作用主要是根据上层的需要对磁盘文件进行操作
 */
class DiskManager {
   public:
    void write_page(int fd, page_id_t page_no, const char* offset, int num_bytes);

    void read_page(int fd, page_id_t page_no, char* offset, int num_bytes);

    page_id_t allocate_page(int fd);

    /*目录操作*/
    bool is_dir(const std::string& path);

    void create_dir(const std::string& path);

    void destroy_dir(const std::string& path);

    /*文件操作*/
    bool is_file(const std::string& path);

    void create_file(const std::string& path);

    void destroy_file(const std::string& path);

    int open_file(const std::string& path);

    void close_file(int fd);

    std::string get_file_name(int fd);

    /**
     * @description: 设置文件已经分配的页面个数
     * @param {int} fd 文件对应的文件句柄
     * @param {int} start_page_no 已经分配的页面个数，即文件接下来从start_page_no开始分配页面编号
     */
    void set_fd2pageno(int fd, int start_page_no) { fd2pageno_[fd] = start_page_no; }

    static constexpr int MAX_FD = 8192;

   private:
    std::mutex latch_;  // 保护文件打开列表，DDL与普通语句可能由不同线程执行
    // 文件打开列表，用于记录文件是否被打开
    std::unordered_map<std::string, int> path2fd_;  //<Page文件磁盘路径,Page fd>哈希表
    std::unordered_map<int, std::string> fd2path_;  //<Page fd,Page文件磁盘路径>哈希表

    std::atomic<page_id_t> fd2pageno_[MAX_FD]{};  // 文件中已经分配的页面个数，初始值为0
};
