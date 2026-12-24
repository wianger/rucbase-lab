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

#include <utility>

#include "storage/buffer_pool_manager.h"

/**
 * @description: 页面的RAII守卫。构造时持有一个已经pin住的页面，析构时自动unpin，
 *              保证函数在任意路径（包括抛出TransactionAbortException）退出时都不会泄漏pin
 */
class PageGuard {
   public:
    PageGuard() = default;

    PageGuard(BufferPoolManager* bpm, Page* page) : bpm_(bpm), page_(page) {}

    PageGuard(PageGuard&& other) noexcept
        : bpm_(other.bpm_), page_(std::exchange(other.page_, nullptr)), is_dirty_(other.is_dirty_) {}

    PageGuard& operator=(PageGuard&& other) noexcept {
        if (this != &other) {
            release();
            bpm_ = other.bpm_;
            page_ = std::exchange(other.page_, nullptr);
            is_dirty_ = other.is_dirty_;
        }
        return *this;
    }

    PageGuard(const PageGuard&) = delete;
    PageGuard& operator=(const PageGuard&) = delete;

    ~PageGuard() { release(); }

    /** @brief 从缓冲池获取已有页面，缓冲池已满时抛出异常 */
    static PageGuard fetch(BufferPoolManager* bpm, PageId page_id) {
        return PageGuard(bpm, check(bpm->fetch_page(page_id)));
    }

    /** @brief 在指定文件中创建新页面，缓冲池已满时抛出异常 */
    static PageGuard create(BufferPoolManager* bpm, int fd) {
        PageId page_id{fd, INVALID_PAGE_ID};
        PageGuard guard(bpm, check(bpm->new_page(&page_id)));
        guard.mark_dirty();
        return guard;
    }

    Page* get() const { return page_; }

    /** @brief 声明页面已经被修改，unpin时会将其置脏 */
    void mark_dirty() { is_dirty_ = true; }

    void release() {
        if (page_ != nullptr) {
            bpm_->unpin_page(page_->get_page_id(), is_dirty_);
            page_ = nullptr;
        }
        is_dirty_ = false;
    }

   private:
    static Page* check(Page* page) {
        if (page == nullptr) {
            throw InternalError("Buffer pool is full: all pages are pinned");
        }
        return page;
    }

    BufferPoolManager* bpm_ = nullptr;
    Page* page_ = nullptr;
    bool is_dirty_ = false;
};
