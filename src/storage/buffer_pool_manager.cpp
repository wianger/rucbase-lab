/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "buffer_pool_manager.h"

/**
 * @description: 从free_list或replacer中得到可淘汰帧页的 *frame_id，脏页会先写回磁盘
 * @return {bool} true: 可替换帧查找成功 , false: 可替换帧查找失败
 * @param {frame_id_t*} frame_id 帧页id指针,返回成功找到的可替换帧id
 */
bool BufferPoolManager::find_victim_page(frame_id_t* frame_id) {
    if (!free_list_.empty()) {
        *frame_id = free_list_.front();
        free_list_.pop_front();
        return true;
    }
    if (!replacer_->victim(frame_id)) {
        return false;
    }
    if (Page* page = &pages_[*frame_id]; page->is_dirty_) {
        try {
            write_back(page);
        } catch (...) {
            replacer_->unpin(*frame_id);  // 写回失败时页面保留在缓冲池中，仍然可以被淘汰
            throw;
        }
    }
    return true;
}

/**
 * @description: 更新为新页面，不写回原来的内容，更新page元数据(data, is_dirty, page_id)和page
 * table
 * @param {Page*} page 写回页指针
 * @param {PageId} new_page_id 新的page_id
 * @param {frame_id_t} new_frame_id 新的帧frame_id
 */
void BufferPoolManager::update_page(Page* page, PageId new_page_id, frame_id_t new_frame_id) {
    page->is_dirty_ = false;
    page_table_.erase(page->id_);  // 空闲帧的id_为无效值，erase不会产生影响
    memset(page->data_, 0, PAGE_SIZE);
    page->id_ = new_page_id;
    page->pin_count_ = 0;
    if (new_page_id.page_no != INVALID_PAGE_ID) {
        page_table_[new_page_id] = new_frame_id;
    }
}

/**
 * @description: 将页面写回磁盘并清除脏标记，调用者需持有latch_
 * @param {Page*} page 需要写回的页面
 */
void BufferPoolManager::write_back(Page* page) {
    disk_manager_->mark_unclean();
    disk_manager_->write_page(page->id_.fd, page->id_.page_no, page->data_, PAGE_SIZE);
    page->is_dirty_ = false;
}

/**
 * @description: 从buffer pool获取需要的页。
 *              如果页表中存在page_id（说明该page在缓冲池中），并且pin_count++。
 *              如果页表不存在page_id（说明该page在磁盘中），则找缓冲池victim
 * page，将其替换为磁盘中读取的page，pin_count置1。
 * @return {Page*} 若获得了需要的页则将其返回，否则返回nullptr
 * @param {PageId} page_id 需要获取的页的PageId
 */
Page* BufferPoolManager::fetch_page(PageId page_id) {
    std::scoped_lock lock{latch_};
    auto it = page_table_.find(page_id);
    if (it != page_table_.end()) {
        Page* page = &pages_[it->second];
        if (page->pin_count_++ == 0) {
            replacer_->pin(it->second);
        }
        return page;
    }

    frame_id_t frame_id;
    if (!find_victim_page(&frame_id)) {
        return nullptr;
    }
    Page* page = &pages_[frame_id];
    update_page(page, page_id, frame_id);
    try {
        disk_manager_->read_page(page_id.fd, page_id.page_no, page->data_, PAGE_SIZE);
    } catch (...) {
        // 读取失败时归还该帧，否则页表中会留下一个内容无效的页面
        update_page(page, PageId{}, frame_id);
        free_list_.push_back(frame_id);
        throw;
    }
    page->pin_count_ = 1;
    return page;
}

/**
 * @description: 取消固定pin_count>0的在缓冲池中的page
 * @return {bool} 如果目标页的pin_count<=0则返回false，否则返回true
 * @param {PageId} page_id 目标page的page_id
 * @param {bool} is_dirty 若目标page应该被标记为dirty则为true，否则为false
 */
bool BufferPoolManager::unpin_page(PageId page_id, bool is_dirty) {
    std::scoped_lock lock{latch_};
    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return false;
    }
    Page* page = &pages_[it->second];
    if (page->pin_count_ <= 0) {
        return false;
    }
    // 只能置脏，不能清除：其他线程可能已经修改过该页面
    page->is_dirty_ |= is_dirty;
    if (--page->pin_count_ == 0) {
        replacer_->unpin(it->second);
    }
    return true;
}

/**
 * @description: 将目标页写回磁盘，不考虑当前页面是否正在被使用
 * @return {bool} 成功则返回true，否则返回false(只有page_table_中没有目标页时)
 * @param {PageId} page_id 目标页的page_id，不能为INVALID_PAGE_ID
 */
bool BufferPoolManager::flush_page(PageId page_id) {
    std::scoped_lock lock{latch_};
    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return false;
    }
    write_back(&pages_[it->second]);
    return true;
}

/**
 * @description: 创建一个新的page，即从磁盘中移动一个新建的空page到缓冲池某个位置。
 * @return {Page*} 返回新创建的page，若创建失败则返回nullptr
 * @param {PageId*} page_id 当成功创建一个新的page时存储其page_id
 */
Page* BufferPoolManager::new_page(PageId* page_id) {
    std::scoped_lock lock{latch_};
    frame_id_t frame_id;
    // 先确认有可用的帧再分配页号，避免失败时浪费页号
    if (!find_victim_page(&frame_id)) {
        return nullptr;
    }
    page_id->page_no = disk_manager_->allocate_page(page_id->fd);
    Page* page = &pages_[frame_id];
    update_page(page, *page_id, frame_id);
    // 新页面在磁盘上还不存在，必须视为脏页，否则被淘汰后再次读取会越过文件末尾
    page->is_dirty_ = true;
    page->pin_count_ = 1;
    return page;
}

/**
 * @description: 从buffer_pool删除目标页
 * @return {bool} 如果目标页不存在于buffer_pool或者成功被删除则返回true，若其存在于buffer_pool但无法删除则返回false
 * @param {PageId} page_id 目标页
 */
bool BufferPoolManager::delete_page(PageId page_id) {
    std::scoped_lock lock{latch_};
    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return true;
    }
    frame_id_t frame_id = it->second;
    Page* page = &pages_[frame_id];
    if (page->pin_count_ > 0) {
        return false;
    }
    replacer_->pin(frame_id);  // 该帧转由free_list_管理，不能再被replacer_选中
    update_page(page, PageId{}, frame_id);
    free_list_.push_back(frame_id);
    return true;
}

/**
 * @description: 将指定文件在buffer_pool中的所有页写回到磁盘，页面仍保留在buffer_pool中
 * @param {int} fd 文件句柄
 */
void BufferPoolManager::flush_all_pages(int fd) {
    std::scoped_lock lock{latch_};
    for (auto& [page_id, frame_id] : page_table_) {
        if (page_id.fd == fd) {
            write_back(&pages_[frame_id]);
        }
    }
}

/**
 * @description: 丢弃指定文件在buffer_pool中的所有页，不写回磁盘。关闭文件前必须调用：
 *              操作系统会复用fd，残留的(fd, page_no)会被误认为是新文件的页面
 * @param {int} fd 文件句柄，调用者需保证该文件的页面都已经unpin
 */
void BufferPoolManager::drop_all_pages(int fd) {
    std::scoped_lock lock{latch_};
    for (auto it = page_table_.begin(); it != page_table_.end();) {
        if (it->first.fd != fd) {
            ++it;
            continue;
        }
        frame_id_t frame_id = it->second;
        Page* page = &pages_[frame_id];
        if (page->pin_count_ > 0) {
            throw InternalError("BufferPoolManager::drop_all_pages Error: page " + std::to_string(page->id_.page_no) +
                                " is pinned");
        }
        it = page_table_.erase(it);
        replacer_->pin(frame_id);
        page->is_dirty_ = false;
        page->id_ = PageId{};
        free_list_.push_back(frame_id);
    }
}
