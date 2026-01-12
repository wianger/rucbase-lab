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

#include <mutex>

/**
 * @description: 从free_list或replacer中得到可淘汰帧页的 *frame_id
 * @return {bool} true: 可替换帧查找成功 , false: 可替换帧查找失败
 * @param {frame_id_t*} frame_id 帧页id指针,返回成功找到的可替换帧id
 */
bool BufferPoolManager::find_victim_page(frame_id_t* frame_id) {
    // TODO:
    // 1 使用BufferPoolManager::free_list_判断缓冲池是否已满需要淘汰页面
    // 1.1 未满获得frame
    // 1.2 已满使用lru_replacer中的方法选择淘汰页面
    if (!free_list_.empty()) {
        *frame_id = free_list_.front();
        free_list_.pop_front();
        return true;
    }
    if (replacer_->victim(frame_id)) return true;
    return false;
}

/**
 * @description: 更新页面数据, 如果为脏页则需写入磁盘，再更新为新页面，更新page元数据(data, is_dirty, page_id)和page
 * table
 * @param {Page*} page 写回页指针
 * @param {PageId} new_page_id 新的page_id
 * @param {frame_id_t} new_frame_id 新的帧frame_id
 */
void BufferPoolManager::update_page(Page* page, PageId new_page_id, frame_id_t new_frame_id) {
    // TODO:
    // 1 如果是脏页，写回磁盘，并且把dirty置为false
    // 2 更新page table
    // 3 重置page的data，更新page id
    auto old_page_id = page->get_page_id();
    if (page->is_dirty_) {
        disk_manager_->write_page(old_page_id.fd, old_page_id.page_no, page->data_, PAGE_SIZE);
        page->is_dirty_ = false;
    }
    page->pin_count_ = 0;
    // Caller is responsible for protecting page_table_ updates with shard locks
    page->id_ = new_page_id;
    disk_manager_->read_page(new_page_id.fd, new_page_id.page_no, page->data_, PAGE_SIZE);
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
    // Fast hit: only needs shard lock when pin_count_ > 0.
    const size_t shard = shard_index(page_id);
    {
        std::scoped_lock<std::mutex> lk(shard_latches_[shard]);
        auto &m = page_table_shards_[shard];
        auto it = m.find(page_id);
        if (it != m.end()) {
            frame_id_t frame_id = it->second;
            Page *page = &pages_[frame_id];
            // When pin_count_==0, we must coordinate with victim selection via free_latch_.
            if (page->pin_count_ > 0) {
                page->pin_count_++;
                return page;
            }
        }
    }

    // Slow path: (1) pin_count_==0 hit, or (2) miss.
    std::unique_lock<std::mutex> free_lock{free_latch_};

    // Re-check (double check) under shard lock.
    {
        std::scoped_lock<std::mutex> lk(shard_latches_[shard]);
        auto &m = page_table_shards_[shard];
        auto it = m.find(page_id);
        if (it != m.end()) {
            frame_id_t frame_id = it->second;
            Page *page = &pages_[frame_id];
            page->pin_count_++;
            // Ensure it is not victimable.
            replacer_->pin(frame_id);
            return page;
        }
    }

    // Select victim under free_latch_ to serialize with pin_count_==0 -> 1 transitions.
    frame_id_t frame_id;
    if (!find_victim_page(&frame_id)) return nullptr;

    Page *frame = &pages_[frame_id];
    PageId old_page_id = frame->get_page_id();
    const size_t shard_new = shard;
    const size_t shard_old = (old_page_id.page_no != INVALID_PAGE_ID) ? shard_index(old_page_id) : shard_new;

    // Lock shards in ascending order; keep free_latch_ until old mapping is removed.
    std::unique_lock<std::mutex> lk1;
    std::unique_lock<std::mutex> lk2;
    if (shard_old == shard_new) {
        lk1 = std::unique_lock<std::mutex>(shard_latches_[shard_old]);
    } else if (shard_old < shard_new) {
        lk1 = std::unique_lock<std::mutex>(shard_latches_[shard_old]);
        lk2 = std::unique_lock<std::mutex>(shard_latches_[shard_new]);
    } else {
        lk1 = std::unique_lock<std::mutex>(shard_latches_[shard_new]);
        lk2 = std::unique_lock<std::mutex>(shard_latches_[shard_old]);
    }

    // Erase old mapping first, so nobody can pin the victim page after free_latch_ is released.
    if (old_page_id.page_no != INVALID_PAGE_ID) {
        auto &m_old = page_table_shards_[shard_old];
        auto it_old = m_old.find(old_page_id);
        if (it_old != m_old.end() && it_old->second == frame_id) {
            m_old.erase(it_old);
        }
    }

    // Release free_latch_ before disk I/O.
    free_lock.unlock();

    // Flush victim if dirty.
    if (frame->is_dirty_ && old_page_id.page_no != INVALID_PAGE_ID) {
        disk_manager_->write_page(old_page_id.fd, old_page_id.page_no, frame->data_, PAGE_SIZE);
        frame->is_dirty_ = false;
    }

    // Read target page into the victim frame.
    frame->id_ = page_id;
    disk_manager_->read_page(page_id.fd, page_id.page_no, frame->data_, PAGE_SIZE);
    frame->pin_count_ = 1;
    frame->is_dirty_ = false;

    // Publish mapping for new page (still under shard_new lock).
    auto &m_new = page_table_shards_[shard_new];
    m_new[page_id] = frame_id;

    // Frame is pinned (pin_count_==1) and not in replacer (victim selection already removed it).
    return frame;
}

/**
 * @description: 取消固定pin_count>0的在缓冲池中的page
 * @return {bool} 如果目标页的pin_count<=0则返回false，否则返回true
 * @param {PageId} page_id 目标page的page_id
 * @param {bool} is_dirty 若目标page应该被标记为dirty则为true，否则为false
 */
bool BufferPoolManager::unpin_page(PageId page_id, bool is_dirty) {
    // TODO:
    // 0. lock latch
    // 1. 尝试在page_table_中搜寻page_id对应的页P
    // 1.1 P在页表中不存在 return false
    // 1.2 P在页表中存在，获取其pin_count_
    // 2.1 若pin_count_已经等于0，则返回false
    // 2.2 若pin_count_大于0，则pin_count_自减一
    // 2.2.1 若自减后等于0，则调用replacer_的Unpin
    // 3 根据参数is_dirty，更改P的is_dirty_
    const size_t shard = shard_index(page_id);
    frame_id_t frame_id = INVALID_FRAME_ID;
    bool need_unpin = false;
    {
        std::scoped_lock<std::mutex> lk(shard_latches_[shard]);
        auto &m = page_table_shards_[shard];
        auto it = m.find(page_id);
        if (it == m.end()) return false;
        frame_id = it->second;
        Page *page = &pages_[frame_id];
        if (page->pin_count_ <= 0) return false;
        page->pin_count_--;
        page->is_dirty_ |= is_dirty;
        need_unpin = (page->pin_count_ == 0);
    }
    if (need_unpin) {
        std::scoped_lock<std::mutex> f_lock{free_latch_};
        replacer_->unpin(frame_id);
    }
    return true;
}

/**
 * @description: 将目标页写回磁盘，不考虑当前页面是否正在被使用
 * @return {bool} 成功则返回true，否则返回false(只有page_table_中没有目标页时)
 * @param {PageId} page_id 目标页的page_id，不能为INVALID_PAGE_ID
 */
bool BufferPoolManager::flush_page(PageId page_id) {
    // TODO:
    // 0. lock latch
    // 1. 查找页表,尝试获取目标页P
    // 1.1 目标页P没有被page_table_记录 ，返回false
    // 2. 无论P是否为脏都将其写回磁盘。
    // 3. 更新P的is_dirty_
    const size_t shard = shard_index(page_id);
    std::scoped_lock<std::mutex> lk(shard_latches_[shard]);
    auto &m = page_table_shards_[shard];
    auto it = m.find(page_id);
    if (it == m.end()) return false;
    frame_id_t frame_id = it->second;
    Page *page = &pages_[frame_id];
    disk_manager_->write_page(page_id.fd, page_id.page_no, page->data_, PAGE_SIZE);
    page->is_dirty_ = false;
    return true;
}

/**
 * @description: 创建一个新的page，即从磁盘中移动一个新建的空page到缓冲池某个位置。
 * @return {Page*} 返回新创建的page，若创建失败则返回nullptr
 * @param {PageId*} page_id 当成功创建一个新的page时存储其page_id
 */
Page* BufferPoolManager::new_page(PageId* page_id) {
    // 1.   获得一个可用的frame，若无法获得则返回nullptr
    // 2.   在fd对应的文件分配一个新的page_id
    // 3.   将frame的数据写回磁盘
    // 4.   固定frame，更新pin_count_
    // 5.   返回获得的page
    // Allocate a new page_no on disk
    page_id_t new_page_no = disk_manager_->allocate_page(page_id->fd);
    PageId new_page_id{page_id->fd, new_page_no};

    // Select victim under free_latch_ (serialize with 0->1 pin transitions).
    frame_id_t frame_id;
    {
        std::scoped_lock<std::mutex> f_lock{free_latch_};
        if (!find_victim_page(&frame_id)) return nullptr;
    }

    Page *frame = &pages_[frame_id];
    PageId old_page_id = frame->get_page_id();
    const size_t shard_new = shard_index(new_page_id);
    const size_t shard_old = (old_page_id.page_no != INVALID_PAGE_ID) ? shard_index(old_page_id) : shard_new;

    // Lock shards to update mappings.
    std::unique_lock<std::mutex> lk1;
    std::unique_lock<std::mutex> lk2;
    if (shard_old == shard_new) {
        lk1 = std::unique_lock<std::mutex>(shard_latches_[shard_old]);
    } else if (shard_old < shard_new) {
        lk1 = std::unique_lock<std::mutex>(shard_latches_[shard_old]);
        lk2 = std::unique_lock<std::mutex>(shard_latches_[shard_new]);
    } else {
        lk1 = std::unique_lock<std::mutex>(shard_latches_[shard_new]);
        lk2 = std::unique_lock<std::mutex>(shard_latches_[shard_old]);
    }

    // Remove old mapping.
    if (old_page_id.page_no != INVALID_PAGE_ID) {
        auto &m_old = page_table_shards_[shard_old];
        auto it_old = m_old.find(old_page_id);
        if (it_old != m_old.end() && it_old->second == frame_id) {
            m_old.erase(it_old);
        }
    }

    // Flush victim if dirty.
    if (frame->is_dirty_ && old_page_id.page_no != INVALID_PAGE_ID) {
        disk_manager_->write_page(old_page_id.fd, old_page_id.page_no, frame->data_, PAGE_SIZE);
        frame->is_dirty_ = false;
    }

    // Initialize new page in frame.
    frame->pin_count_ = 1;
    frame->id_ = new_page_id;
    frame->reset_memory();
    frame->is_dirty_ = false;

    // Publish mapping.
    auto &m_new = page_table_shards_[shard_new];
    m_new[new_page_id] = frame_id;

    *page_id = new_page_id;
    return frame;
}

/**
 * @description: 从buffer_pool删除目标页
 * @return {bool} 如果目标页不存在于buffer_pool或者成功被删除则返回true，若其存在于buffer_pool但无法删除则返回false
 * @param {PageId} page_id 目标页
 */
bool BufferPoolManager::delete_page(PageId page_id) {
    // 1.   在page_table_中查找目标页，若不存在返回true
    // 2.   若目标页的pin_count不为0，则返回false
    // 3.   将目标页数据写回磁盘，从页表中删除目标页，重置其元数据，将其加入free_list_，返回true
    // To avoid races with victim selection, serialize delete with free_latch_.
    std::scoped_lock<std::mutex> f_lock{free_latch_};

    const size_t shard = shard_index(page_id);
    std::scoped_lock<std::mutex> lk(shard_latches_[shard]);
    auto &m = page_table_shards_[shard];
    auto it = m.find(page_id);
    if (it == m.end()) return true;

    frame_id_t frame_id = it->second;
    Page *page = &pages_[frame_id];
    if (page->pin_count_ > 0) return false;

    // Remove from replacer (it should be unpinned / victimable).
    replacer_->pin(frame_id);

    if (page->is_dirty_) {
        disk_manager_->write_page(page_id.fd, page_id.page_no, page->data_, PAGE_SIZE);
        page->is_dirty_ = false;
    }

    m.erase(it);
    page->id_.page_no = INVALID_PAGE_ID;
    page->pin_count_ = 0;
    free_list_.push_back(frame_id);
    return true;
}

/**
 * @description: 将buffer_pool中的所有页写回到磁盘
 * @param {int} fd 文件句柄
 */
void BufferPoolManager::flush_all_pages(int fd) {
    for (size_t s = 0; s < kShardCount; ++s) {
        std::scoped_lock<std::mutex> lk(shard_latches_[s]);
        auto &m = page_table_shards_[s];
        for (auto &entry : m) {
            const PageId &pid = entry.first;
            if (pid.fd != fd) continue;
            frame_id_t frame_id = entry.second;
            Page *page = &pages_[frame_id];
            disk_manager_->write_page(pid.fd, pid.page_no, page->data_, PAGE_SIZE);
            page->is_dirty_ = false;
        }
    }
}