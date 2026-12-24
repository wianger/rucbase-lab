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

/**
 * @description: 获取当前表中记录号为rid的记录
 * @param {Rid&} rid 记录号，指定记录的位置
 * @param {Context*} context
 * @return {unique_ptr<RmRecord>} rid对应的记录对象指针
 */
std::unique_ptr<RmRecord> RmFileHandle::get_record(const Rid& rid, Context* context) const {
    if (context != nullptr && context->txn_ != nullptr) {
        context->lock_mgr_->lock_shared_on_record(context->txn_, rid, fd_);
    }
    std::shared_lock latch{latch_};
    RmPageHandle page_handle = fetch_record_page(rid);
    return std::make_unique<RmRecord>(file_hdr_.record_size, page_handle.get_slot(rid.slot_no));
}

/**
 * @description: 在当前表中插入一条记录，不指定插入位置
 * @param {char*} buf 要插入的记录的数据
 * @param {Context*} context
 * @return {Rid} 插入的记录的记录号（位置）
 */
Rid RmFileHandle::insert_record(char* buf, Context* context) {
    Transaction* txn = context != nullptr ? context->txn_ : nullptr;
    if (txn != nullptr) {
        context->lock_mgr_->lock_IX_on_table(txn, fd_);
    }
    std::unique_lock latch{latch_};
    // 空闲槽位可能来自其他事务尚未提交的删除，该事务回滚时需要把记录恢复到原位置，
    // 因此只有成功获得行级排他锁的槽位才能使用，否则继续寻找下一个
    for (int page_no = file_hdr_.first_free_page_no; page_no != RM_NO_PAGE;) {
        RmPageHandle page_handle = fetch_page_handle(page_no);
        const int max_n = file_hdr_.num_records_per_page;
        for (int slot_no = Bitmap::first_bit(false, page_handle.bitmap, max_n); slot_no < max_n;
             slot_no = Bitmap::next_bit(false, page_handle.bitmap, max_n, slot_no)) {
            Rid rid{page_no, slot_no};
            if (txn == nullptr || context->lock_mgr_->try_lock_exclusive_on_record(txn, rid, fd_)) {
                fill_slot(page_handle, slot_no, buf);
                return rid;
            }
        }
        page_no = page_handle.page_hdr->next_free_page_no;
    }
    // 没有可用的空闲槽位，新页面对其他事务不可见，加锁必然成功
    RmPageHandle page_handle = create_new_page_handle();
    Rid rid{page_handle.get_page_no(), 0};
    if (txn != nullptr) {
        context->lock_mgr_->lock_exclusive_on_record(txn, rid, fd_);
    }
    fill_slot(page_handle, rid.slot_no, buf);
    return rid;
}

/**
 * @description: 在当前表中的指定位置插入一条记录
 * @param {Rid&} rid 要插入记录的位置
 * @param {char*} buf 要插入记录的数据
 * @note 用于事务回滚时恢复被删除的记录，调用者已经持有该位置的排他锁
 */
void RmFileHandle::insert_record(const Rid& rid, char* buf) {
    std::unique_lock latch{latch_};
    RmPageHandle page_handle = fetch_page_handle(rid.page_no);
    if (Bitmap::is_set(page_handle.bitmap, rid.slot_no)) {
        throw InternalError("RmFileHandle::insert_record Error: slot is occupied");
    }
    fill_slot(page_handle, rid.slot_no, buf);
}

/**
 * @description: 删除记录文件中记录号为rid的记录
 * @param {Rid&} rid 要删除的记录的记录号（位置）
 * @param {Context*} context
 */
void RmFileHandle::delete_record(const Rid& rid, Context* context) {
    if (context != nullptr && context->txn_ != nullptr) {
        context->lock_mgr_->lock_exclusive_on_record(context->txn_, rid, fd_);
    }
    std::unique_lock latch{latch_};
    RmPageHandle page_handle = fetch_record_page(rid);
    Bitmap::reset(page_handle.bitmap, rid.slot_no);
    if (page_handle.page_hdr->num_records-- == file_hdr_.num_records_per_page) {
        release_page_handle(page_handle);  // 页面从已满变为未满
    }
    page_handle.guard.mark_dirty();
}

/**
 * @description: 更新记录文件中记录号为rid的记录
 * @param {Rid&} rid 要更新的记录的记录号（位置）
 * @param {char*} buf 新记录的数据
 * @param {Context*} context
 */
void RmFileHandle::update_record(const Rid& rid, char* buf, Context* context) {
    if (context != nullptr && context->txn_ != nullptr) {
        context->lock_mgr_->lock_exclusive_on_record(context->txn_, rid, fd_);
    }
    std::unique_lock latch{latch_};
    RmPageHandle page_handle = fetch_record_page(rid);
    memcpy(page_handle.get_slot(rid.slot_no), buf, file_hdr_.record_size);
    page_handle.guard.mark_dirty();
}

/**
 * 以下函数为辅助函数，均要求调用者已经持有latch_
 */
/**
 * @description: 获取指定页面的页面句柄
 * @param {int} page_no 页面号
 * @return {RmPageHandle} 指定页面的句柄
 */
RmPageHandle RmFileHandle::fetch_page_handle(int page_no) const {
    if (page_no < RM_FIRST_RECORD_PAGE || page_no >= file_hdr_.num_pages) {
        throw PageNotExistError(disk_manager_->get_file_name(fd_), page_no);
    }
    return RmPageHandle(&file_hdr_, PageGuard::fetch(buffer_pool_manager_, PageId{fd_, page_no}));
}

/**
 * @description: 获取记录所在的页面，并检查记录确实存在
 * @param {Rid&} rid 记录号
 * @return {RmPageHandle} 记录所在页面的句柄
 */
RmPageHandle RmFileHandle::fetch_record_page(const Rid& rid) const {
    RmPageHandle page_handle = fetch_page_handle(rid.page_no);
    if (rid.slot_no < 0 || rid.slot_no >= file_hdr_.num_records_per_page ||
        !Bitmap::is_set(page_handle.bitmap, rid.slot_no)) {
        throw RecordNotFoundError(rid.page_no, rid.slot_no);
    }
    return page_handle;
}

/**
 * @description: 创建一个新的page handle
 * @return {RmPageHandle} 新的PageHandle
 */
RmPageHandle RmFileHandle::create_new_page_handle() {
    RmPageHandle page_handle(&file_hdr_, PageGuard::create(buffer_pool_manager_, fd_));
    page_handle.page_hdr->num_records = 0;
    Bitmap::init(page_handle.bitmap, file_hdr_.bitmap_size);
    file_hdr_.num_pages++;
    release_page_handle(page_handle);  // 新页面有空闲空间，加入空闲页链表
    return page_handle;
}

/**
 * @description: 当一个页面从没有空闲空间的状态变为有空闲空间状态时，更新文件头和页头中空闲页面相关的元数据
 */
void RmFileHandle::release_page_handle(RmPageHandle& page_handle) {
    page_handle.page_hdr->next_free_page_no = file_hdr_.first_free_page_no;
    file_hdr_.first_free_page_no = page_handle.get_page_no();
    page_handle.guard.mark_dirty();
}

/**
 * @description: 在空闲槽位中写入记录，如果写入后页面已满则将其移出空闲页链表
 * @param {RmPageHandle&} page_handle 目标页面
 * @param {int} slot_no 空闲槽位编号
 * @param {char*} buf 记录数据
 */
void RmFileHandle::fill_slot(RmPageHandle& page_handle, int slot_no, const char* buf) {
    memcpy(page_handle.get_slot(slot_no), buf, file_hdr_.record_size);
    Bitmap::set(page_handle.bitmap, slot_no);
    page_handle.guard.mark_dirty();
    if (++page_handle.page_hdr->num_records == file_hdr_.num_records_per_page) {
        remove_from_free_list(page_handle);
    }
}

/**
 * @description: 将已满的页面移出空闲页链表。通常它就是链表头；
 *              只有跳过了被其他事务锁住的槽位，或者回滚时插入到指定位置，才需要在链表中查找前驱
 */
void RmFileHandle::remove_from_free_list(RmPageHandle& page_handle) {
    const int page_no = page_handle.get_page_no();
    const int next = page_handle.page_hdr->next_free_page_no;
    page_handle.page_hdr->next_free_page_no = RM_NO_PAGE;
    if (file_hdr_.first_free_page_no == page_no) {
        file_hdr_.first_free_page_no = next;
        return;
    }
    for (int prev_no = file_hdr_.first_free_page_no; prev_no != RM_NO_PAGE;) {
        RmPageHandle prev = fetch_page_handle(prev_no);
        prev_no = prev.page_hdr->next_free_page_no;
        if (prev_no == page_no) {
            prev.page_hdr->next_free_page_no = next;
            prev.guard.mark_dirty();
            return;
        }
    }
}
