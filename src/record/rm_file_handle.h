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
#include <shared_mutex>

#include "bitmap.h"
#include "common/context.h"
#include "rm_defs.h"
#include "storage/page_guard.h"

class RmManager;

/* 对表数据文件中的页面进行封装，析构时自动unpin页面 */
struct RmPageHandle {
    PageGuard guard;            // 持有页面的pin
    const RmFileHdr* file_hdr;  // 当前页面所在文件的文件头指针
    Page* page;                 // 页面的实际数据，包括页面存储的数据、元信息等
    RmPageHdr* page_hdr;        // page->data的第一部分，存储页面元信息，指针指向首地址，长度为sizeof(RmPageHdr)
    char* bitmap;               // page->data的第二部分，存储页面的bitmap，指针指向首地址，长度为file_hdr->bitmap_size
    char* slots;  // page->data的第三部分，存储表的记录，指针指向首地址，每个slot的长度为file_hdr->record_size

    RmPageHandle(const RmFileHdr* fhdr_, PageGuard guard_)
        : guard(std::move(guard_)), file_hdr(fhdr_), page(guard.get()) {
        page_hdr = reinterpret_cast<RmPageHdr*>(page->get_data());
        bitmap = page->get_data() + sizeof(RmPageHdr);
        slots = bitmap + file_hdr->bitmap_size;
    }

    int get_page_no() const { return page->get_page_id().page_no; }

    // 返回指定slot_no的slot存储收地址
    char* get_slot(int slot_no) const {
        return slots + slot_no * file_hdr->record_size;  // slots的首地址 + slot个数 * 每个slot的大小(每个record的大小)
    }
};

/* 每个RmFileHandle对应一个表的数据文件，里面有多个page，每个page的数据封装在RmPageHandle中 */
class RmFileHandle {
    friend class RmScan;
    friend class RmManager;

   private:
    DiskManager* disk_manager_;
    BufferPoolManager* buffer_pool_manager_;
    int fd_;              // 打开文件后产生的文件句柄
    RmFileHdr file_hdr_;  // 文件头，维护当前表文件的元数据
    // 物理闩：保护file_hdr_以及页面内容，仅在单次操作期间持有。
    // 逻辑上的隔离性由LockManager的行锁/表锁保证，两者的加锁顺序为：先锁后闩
    mutable std::shared_mutex latch_;

   public:
    RmFileHandle(DiskManager* disk_manager, BufferPoolManager* buffer_pool_manager, int fd)
        : disk_manager_(disk_manager), buffer_pool_manager_(buffer_pool_manager), fd_(fd) {
        // 注意：这里从磁盘中读出文件描述符为fd的文件的file_hdr，读到内存中
        // 这里实际就是初始化file_hdr，只不过是从磁盘中读出进行初始化
        // init file_hdr_
        disk_manager_->read_page(fd, RM_FILE_HDR_PAGE, (char*)&file_hdr_, sizeof(file_hdr_));
        // disk_manager管理的fd对应的文件中，设置从file_hdr_.num_pages开始分配page_no
        disk_manager_->set_fd2pageno(fd, file_hdr_.num_pages);
    }

    int GetFd() const { return fd_; }

    /* 判断指定位置上是否已经存在一条记录，通过Bitmap来判断 */
    bool is_record(const Rid& rid) const {
        std::shared_lock latch{latch_};
        RmPageHandle page_handle = fetch_page_handle(rid.page_no);
        return Bitmap::is_set(page_handle.bitmap, rid.slot_no);  // page的slot_no位置上是否有record
    }

    /* 固定一个页面，用于连续读取其中的多条记录。读取时不持有闩，调用者需要持有这些记录的锁 */
    RmPageHandle pin_page(int page_no) const {
        std::shared_lock latch{latch_};
        return fetch_page_handle(page_no);
    }

    std::unique_ptr<RmRecord> get_record(const Rid& rid, Context* context) const;

    Rid insert_record(char* buf, Context* context);

    void insert_record(const Rid& rid, char* buf);

    void delete_record(const Rid& rid, Context* context);

    void update_record(const Rid& rid, char* buf, Context* context);

    RmPageHandle create_new_page_handle();

    RmPageHandle fetch_page_handle(int page_no) const;

   private:
    void release_page_handle(RmPageHandle& page_handle);

    RmPageHandle fetch_record_page(const Rid& rid) const;

    void fill_slot(RmPageHandle& page_handle, int slot_no, const char* buf);

    void remove_from_free_list(RmPageHandle& page_handle);
};
