/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "rm_file_handle.h"

#include <memory>

#include "common/config.h"
#include "errors.h"
#include "storage/disk_manager.h"
#include "storage/page.h"

/**
 * @description: 获取当前表中记录号为rid的记录
 * @param {Rid&} rid 记录号，指定记录的位置
 * @param {Context*} context
 * @return {unique_ptr<RmRecord>} rid对应的记录对象指针
 */
std::unique_ptr<RmRecord> RmFileHandle::get_record(const Rid& rid, Context* context) const {
    // TODO:
    // 1. 获取指定记录所在的page handle
    // 2. 初始化一个指向RmRecord的指针（赋值其内部的data和size）
    if (context != nullptr && context->txn_ != nullptr && context->lock_mgr_ != nullptr) {
        // 2PL: table IS + record S
        context->lock_mgr_->lock_IS_on_table(context->txn_, fd_);
        context->lock_mgr_->lock_shared_on_record(context->txn_, rid, fd_);
    }
    auto page_handle = fetch_page_handle(rid.page_no);
    auto slot_ptr = page_handle.get_slot(rid.slot_no);
    return std::make_unique<RmRecord>(file_hdr_.record_size, slot_ptr);
}

/**
 * @description: 在当前表中插入一条记录，不指定插入位置
 * @param {char*} buf 要插入的记录的数据
 * @param {Context*} context
 * @return {Rid} 插入的记录的记录号（位置）
 */
Rid RmFileHandle::insert_record(char* buf, Context* context) {
    // TODO:
    // 1. 获取当前未满的page handle
    // 2. 在page handle中找到空闲slot位置
    // 3. 将buf复制到空闲slot位置
    // 4. 更新page_handle.page_hdr中的数据结构
    // 注意考虑插入一条记录后页面已满的情况，需要更新file_hdr_.first_free_page_no
    if (context != nullptr && context->txn_ != nullptr && context->lock_mgr_ != nullptr) {
        // 2PL: insert needs table IX
        context->lock_mgr_->lock_IX_on_table(context->txn_, fd_);
    }
    auto page_handle = create_page_handle();
    auto slot_no = Bitmap::first_bit(false, page_handle.bitmap, file_hdr_.num_records_per_page);
    if (slot_no == file_hdr_.num_records_per_page) return Rid{-1, -1};
    Rid rid{page_handle.page->get_page_id().page_no, slot_no};

    if (context != nullptr && context->txn_ != nullptr && context->lock_mgr_ != nullptr) {
        // Lock the target rid before making the record visible to avoid dirty reads.
        context->lock_mgr_->lock_exclusive_on_record(context->txn_, rid, fd_);
    }
    insert_record(rid, buf);

    // Maintain transaction write set for rollback.
    if (context != nullptr && context->txn_ != nullptr && rid.page_no != -1) {
        std::string tab_name = disk_manager_->get_file_name(fd_);
        context->txn_->append_write_record(new WriteRecord(WType::INSERT_TUPLE, tab_name, rid));
    }

    return rid;
}

/**
 * @description: 在当前表中的指定位置插入一条记录
 * @param {Rid&} rid 要插入记录的位置
 * @param {char*} buf 要插入记录的数据
 */
void RmFileHandle::insert_record(const Rid& rid, char* buf) {
    auto page_handle = fetch_page_handle(rid.page_no);
    auto slot_ptr = page_handle.get_slot(rid.slot_no);
    memcpy(slot_ptr, buf, file_hdr_.record_size);
    Bitmap::set(page_handle.bitmap, rid.slot_no);
    page_handle.page_hdr->num_records++;
    if (page_handle.page_hdr->num_records == file_hdr_.num_records_per_page) {
        file_hdr_.first_free_page_no = page_handle.page_hdr->next_free_page_no;
        page_handle.page_hdr->next_free_page_no = RM_NO_PAGE;
    }
    BufferPoolManager::mark_dirty(page_handle.page);
}

/**
 * @description: 删除记录文件中记录号为rid的记录
 * @param {Rid&} rid 要删除的记录的记录号（位置）
 * @param {Context*} context
 */
void RmFileHandle::delete_record(const Rid& rid, Context* context) {
    // TODO:
    // 1. 获取指定记录所在的page handle
    // 2. 更新page_handle.page_hdr中的数据结构
    // 注意考虑删除一条记录后页面未满的情况，需要调用release_page_handle()
    if (context != nullptr && context->txn_ != nullptr && context->lock_mgr_ != nullptr) {
        // 2PL: table IX + record X
        context->lock_mgr_->lock_IX_on_table(context->txn_, fd_);
        context->lock_mgr_->lock_exclusive_on_record(context->txn_, rid, fd_);
    }
    auto page_handle = fetch_page_handle(rid.page_no);
    // Copy old record for rollback before physical deletion.
    std::unique_ptr<RmRecord> old_record = nullptr;
    if (context != nullptr && context->txn_ != nullptr) {
        auto slot_ptr = page_handle.get_slot(rid.slot_no);
        old_record = std::make_unique<RmRecord>(file_hdr_.record_size, slot_ptr);
    }
    Bitmap::reset(page_handle.bitmap, rid.slot_no);
    page_handle.page_hdr->num_records--;
    if (page_handle.page_hdr->num_records == file_hdr_.num_records_per_page - 1) release_page_handle(page_handle);
    BufferPoolManager::mark_dirty(page_handle.page);

    if (old_record != nullptr) {
        std::string tab_name = disk_manager_->get_file_name(fd_);
        context->txn_->append_write_record(new WriteRecord(WType::DELETE_TUPLE, tab_name, rid, *old_record));
    }
}

/**
 * @description: 更新记录文件中记录号为rid的记录
 * @param {Rid&} rid 要更新的记录的记录号（位置）
 * @param {char*} buf 新记录的数据
 * @param {Context*} context
 */
void RmFileHandle::update_record(const Rid& rid, char* buf, Context* context) {
    // TODO:
    // 1. 获取指定记录所在的page handle
    // 2. 更新记录
    if (context != nullptr && context->txn_ != nullptr && context->lock_mgr_ != nullptr) {
        // 2PL: table IX + record X
        context->lock_mgr_->lock_IX_on_table(context->txn_, fd_);
        context->lock_mgr_->lock_exclusive_on_record(context->txn_, rid, fd_);
    }
    auto page_handle = fetch_page_handle(rid.page_no);
    auto slot_ptr = page_handle.get_slot(rid.slot_no);
    std::unique_ptr<RmRecord> old_record = nullptr;
    if (context != nullptr && context->txn_ != nullptr) {
        old_record = std::make_unique<RmRecord>(file_hdr_.record_size, slot_ptr);
    }
    memcpy(slot_ptr, buf, file_hdr_.record_size);
    BufferPoolManager::mark_dirty(page_handle.page);

    if (old_record != nullptr) {
        std::string tab_name = disk_manager_->get_file_name(fd_);
        context->txn_->append_write_record(new WriteRecord(WType::UPDATE_TUPLE, tab_name, rid, *old_record));
    }
}

/**
 * 以下函数为辅助函数，仅提供参考，可以选择完成如下函数，也可以删除如下函数，在单元测试中不涉及如下函数接口的直接调用
 */
/**
 * @description: 获取指定页面的页面句柄
 * @param {int} page_no 页面号
 * @return {RmPageHandle} 指定页面的句柄
 */
RmPageHandle RmFileHandle::fetch_page_handle(int page_no) const {
    // TODO:
    // 使用缓冲池获取指定页面，并生成page_handle返回给上层
    // if page_no is invalid, throw PageNotExistError exception
    if (page_no < 0 || page_no >= file_hdr_.num_pages) {
        // get table/file name for better error message
        std::string name = disk_manager_->get_file_name(fd_);
        throw PageNotExistError(name, page_no);
    }
    PageId pid{fd_, static_cast<page_id_t>(page_no)};
    Page* page = buffer_pool_manager_->fetch_page(pid);
    if (page == nullptr) throw InternalError("Failed to fetch page from buffer pool");
    return RmPageHandle(&file_hdr_, page);
}

/**
 * @description: 创建一个新的page handle
 * @return {RmPageHandle} 新的PageHandle
 */
RmPageHandle RmFileHandle::create_new_page_handle() {
    // TODO:
    // 1.使用缓冲池来创建一个新page
    // 2.更新page handle中的相关信息
    // 3.更新file_hdr_
    PageId new_page_id{fd_, INVALID_PAGE_ID};
    auto page = buffer_pool_manager_->new_page(&new_page_id);
    file_hdr_.num_pages++;
    return RmPageHandle(&file_hdr_, page);
}

/**
 * @brief 创建或获取一个空闲的page handle
 *
 * @return RmPageHandle 返回生成的空闲page handle
 * @note pin the page, remember to unpin it outside!
 */
RmPageHandle RmFileHandle::create_page_handle() {
    // TODO:
    // 1. 判断file_hdr_中是否还有空闲页
    //     1.1 没有空闲页：使用缓冲池来创建一个新page；可直接调用create_new_page_handle()
    //     1.2 有空闲页：直接获取第一个空闲页
    // 2. 生成page handle并返回给上层
    if (file_hdr_.first_free_page_no != RM_NO_PAGE) return fetch_page_handle(file_hdr_.first_free_page_no);
    return create_new_page_handle();
}

/**
 * @description: 当一个页面从没有空闲空间的状态变为有空闲空间状态时，更新文件头和页头中空闲页面相关的元数据
 */
void RmFileHandle::release_page_handle(RmPageHandle& page_handle) {
    // TODO:
    // 当page从已满变成未满，考虑如何更新：
    // 1. page_handle.page_hdr->next_free_page_no
    // 2. file_hdr_.first_free_page_no
    if (page_handle.page == nullptr) return;
    PageId pid = page_handle.page->get_page_id();
    int page_no = pid.page_no;
    page_handle.page_hdr->next_free_page_no = file_hdr_.first_free_page_no;
    file_hdr_.first_free_page_no = page_no;
    BufferPoolManager::mark_dirty(page_handle.page);
}