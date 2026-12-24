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

#include <memory>
#include <string>

#include "ix_index_handle.h"
#include "system/sm_meta.h"

/* 索引管理器，用于管理索引文件，进行文件的创建、打开、删除、关闭 */
class IxManager {
   private:
    DiskManager* disk_manager_;
    BufferPoolManager* buffer_pool_manager_;

   public:
    IxManager(DiskManager* disk_manager, BufferPoolManager* buffer_pool_manager)
        : disk_manager_(disk_manager), buffer_pool_manager_(buffer_pool_manager) {}

    /* 标识符中不会出现'.'，因此不同的索引不会重名 */
    static std::string get_index_name(const std::string& tab_name, const std::vector<std::string>& col_names) {
        std::string index_name = tab_name;
        for (auto& col_name : col_names) {
            index_name += "." + col_name;
        }
        return index_name + ".idx";
    }

    bool exists(const std::string& tab_name, const std::vector<std::string>& col_names) {
        return disk_manager_->is_file(get_index_name(tab_name, col_names));
    }

    void create_index(const std::string& tab_name, const IndexMeta& index) {
        IxFileHdr fhdr{};
        for (auto& col : index.cols) {
            fhdr.col_types_.push_back(col.type);
            fhdr.col_lens_.push_back(col.len);
        }
        fhdr.first_free_page_no_ = IX_NO_PAGE;
        fhdr.num_pages_ = IX_INIT_NUM_PAGES;
        fhdr.root_page_ = fhdr.first_leaf_ = fhdr.last_leaf_ = IX_INIT_ROOT_PAGE;
        fhdr.col_num_ = static_cast<int>(index.cols.size());
        fhdr.col_tot_len_ = index.col_tot_len;  // 不超过记录的最大长度，因此每个结点至少能容纳若干个键
        // 每个结点实际多留了一个空位，使得插入之后再分裂：|page_hdr| + (|key| + |rid|) * (order + 1) <= PAGE_SIZE
        // 键数组的长度向上取整到Rid的对齐边界，因此需要预留alignof(Rid) - 1个字节
        fhdr.btree_order_ =
            static_cast<int>((PAGE_SIZE - sizeof(IxPageHdr) - (alignof(Rid) - 1)) / (fhdr.col_tot_len_ + sizeof(Rid))) -
            1;
        fhdr.keys_size_ = (fhdr.btree_order_ + 1) * fhdr.col_tot_len_;
        fhdr.keys_size_ = (fhdr.keys_size_ + alignof(Rid) - 1) / alignof(Rid) * alignof(Rid);

        const std::vector<char> hdr_data = fhdr.serialize();  // 文件名长度的限制保证了字段个数不会使其超过一个页面
        const std::string ix_name = get_index_name(tab_name, index.col_names());
        disk_manager_->create_file(ix_name);
        int fd = disk_manager_->open_file(ix_name);
        disk_manager_->write_page(fd, IX_FILE_HDR_PAGE, hdr_data.data(), static_cast<int>(hdr_data.size()));
        // 叶子链表的哨兵和空的根结点，两者互相指向对方
        for (auto [page_no, neighbor] :
             {std::pair{IX_LEAF_HEADER_PAGE, IX_INIT_ROOT_PAGE}, std::pair{IX_INIT_ROOT_PAGE, IX_LEAF_HEADER_PAGE}}) {
            char page_buf[PAGE_SIZE] = {};
            const IxPageHdr page_hdr{IX_NO_PAGE, IX_NO_PAGE, 0, true, neighbor, neighbor};
            memcpy(page_buf, &page_hdr, sizeof(page_hdr));
            disk_manager_->write_page(fd, page_no, page_buf, PAGE_SIZE);
        }
        disk_manager_->close_file(fd);
    }

    void destroy_index(const std::string& tab_name, const std::vector<std::string>& col_names) {
        disk_manager_->destroy_file(get_index_name(tab_name, col_names));
    }

    std::unique_ptr<IxIndexHandle> open_index(const std::string& tab_name, const std::vector<std::string>& col_names) {
        int fd = disk_manager_->open_file(get_index_name(tab_name, col_names));
        return std::make_unique<IxIndexHandle>(disk_manager_, buffer_pool_manager_, fd);
    }

    /* 检查索引文件是否完整，被截断时抛出异常 */
    void check_index(const IxIndexHandle* ih) { disk_manager_->check_file_size(ih->fd_, ih->file_hdr_->num_pages_); }

    void close_index(const IxIndexHandle* ih) {
        const std::vector<char> data = ih->file_hdr_->serialize();
        // 缓冲区的所有页刷到磁盘，注意这句话必须写在close_file前面。最后写文件头，它记录的页面因此一定已经写入
        buffer_pool_manager_->flush_all_pages(ih->fd_);
        disk_manager_->write_page(ih->fd_, IX_FILE_HDR_PAGE, data.data(), static_cast<int>(data.size()));
        buffer_pool_manager_->drop_all_pages(ih->fd_);
        disk_manager_->close_file(ih->fd_);
    }
};
