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
#include <vector>

#include "common/context.h"
#include "ix_defs.h"
#include "storage/page_guard.h"

/* 从可能未对齐的地址读取一个定长数值 */
template <typename T>
inline T ix_load(const char* p) {
    T v;
    memcpy(&v, p, sizeof(T));
    return v;
}

inline int ix_compare(const char* a, const char* b, ColType type, int col_len) {
    switch (type) {
        case TYPE_INT: {
            int ia = ix_load<int>(a), ib = ix_load<int>(b);
            return (ia < ib) ? -1 : ((ia > ib) ? 1 : 0);
        }
        case TYPE_FLOAT: {
            float fa = ix_load<float>(a), fb = ix_load<float>(b);
            return (fa < fb) ? -1 : ((fa > fb) ? 1 : 0);
        }
        case TYPE_STRING:
            return memcmp(a, b, col_len);
        default:
            throw InternalError("Unexpected data type");
    }
}

inline int ix_compare(const char* a, const char* b, const std::vector<ColType>& col_types,
                      const std::vector<int>& col_lens) {
    int offset = 0;
    for (size_t i = 0; i < col_types.size(); ++i) {
        int res = ix_compare(a + offset, b + offset, col_types[i], col_lens[i]);
        if (res != 0) return res;
        offset += col_lens[i];
    }
    return 0;
}

/* 索引上的扫描范围，lower和upper都是完整的索引键 */
struct IxScanRange {
    std::vector<char> lower;
    std::vector<char> upper;
    bool lower_inclusive = true;
    bool upper_inclusive = true;
    bool is_point = false;  // 所有索引列上都是等值条件，至多匹配一个索引项
};

/* 管理B+树中的每个节点，只是对页面内容的解释，不负责页面的pin/unpin */
class IxNodeHandle {
    friend class IxIndexHandle;
    friend class IxScan;

   private:
    const IxFileHdr* file_hdr = nullptr;  // 节点所在文件的头部信息
    Page* page = nullptr;                 // 存储节点的页面
    IxPageHdr* page_hdr = nullptr;        // page->data的第一部分，指针指向首地址，长度为sizeof(IxPageHdr)
    char* keys =
        nullptr;  // page->data的第二部分，指针指向首地址，长度为file_hdr->keys_size，每个key的长度为file_hdr->col_len
    Rid* rids = nullptr;  // page->data的第三部分，指针指向首地址

   public:
    IxNodeHandle() = default;

    IxNodeHandle(const IxFileHdr* file_hdr_, Page* page_) : file_hdr(file_hdr_), page(page_) {
        page_hdr = reinterpret_cast<IxPageHdr*>(page->get_data());
        keys = page->get_data() + sizeof(IxPageHdr);
        rids = reinterpret_cast<Rid*>(keys + file_hdr->keys_size_);
    }

    int get_size() const { return page_hdr->num_key; }

    void set_size(int size) { page_hdr->num_key = size; }

    int get_max_size() const { return file_hdr->btree_order_ + 1; }

    int get_min_size() const { return get_max_size() / 2; }

    int key_at(int i) const { return ix_load<int>(get_key(i)); }

    /* 得到第i个孩子结点的page_no */
    page_id_t value_at(int i) const { return get_rid(i)->page_no; }

    page_id_t get_page_no() const { return page->get_page_id().page_no; }

    PageId get_page_id() const { return page->get_page_id(); }

    page_id_t get_next_leaf() const { return page_hdr->next_leaf; }

    page_id_t get_prev_leaf() const { return page_hdr->prev_leaf; }

    page_id_t get_parent_page_no() const { return page_hdr->parent; }

    bool is_leaf_page() const { return page_hdr->is_leaf; }

    bool is_root_page() const { return get_parent_page_no() == INVALID_PAGE_ID; }

    void set_next_leaf(page_id_t page_no) { page_hdr->next_leaf = page_no; }

    void set_prev_leaf(page_id_t page_no) { page_hdr->prev_leaf = page_no; }

    void set_parent_page_no(page_id_t parent) { page_hdr->parent = parent; }

    char* get_key(int key_idx) const { return keys + key_idx * file_hdr->col_tot_len_; }

    Rid* get_rid(int rid_idx) const { return &rids[rid_idx]; }

    void set_key(int key_idx, const char* key) { memcpy(get_key(key_idx), key, file_hdr->col_tot_len_); }

    int compare_key(int key_idx, const char* target) const {
        return ix_compare(get_key(key_idx), target, file_hdr->col_types_, file_hdr->col_lens_);
    }

    int lower_bound(const char* target) const;

    int upper_bound(const char* target) const;

    void insert_pairs(int pos, const char* key, const Rid* rid, int n);

    page_id_t internal_lookup(const char* key) const;

    bool leaf_lookup(const char* key, Rid** value) const;

    int insert(const char* key, const Rid& value);

    void insert_pair(int pos, const char* key, const Rid& rid) { insert_pairs(pos, key, &rid, 1); }

    void erase_pair(int pos);

    int remove(const char* key);

    int find_child(page_id_t child_page_no) const;
};

/* 持有页面pin的节点句柄，析构时自动unpin */
class IxNodeGuard {
   public:
    IxNodeGuard(const IxFileHdr* file_hdr, PageGuard guard) : guard_(std::move(guard)), node_(file_hdr, guard_.get()) {}

    IxNodeHandle* operator->() { return &node_; }
    IxNodeHandle& operator*() { return node_; }

    void mark_dirty() { guard_.mark_dirty(); }

   private:
    PageGuard guard_;
    IxNodeHandle node_;
};

/**
 * B+树唯一索引
 *
 * 并发控制分为两层：
 * 1. 物理层：树级读写闩root_latch_，查找之间可以并发，插入/删除独占整棵树，仅在单次操作期间持有；
 * 2. 逻辑层：带Context参数的接口在持有闩的同时，通过LockManager申请记录锁和间隙锁，
 *    使"检查锁"与"访问索引项"成为一个原子操作，锁会保持到事务结束。
 */
class IxIndexHandle {
    friend class IxScan;
    friend class IxManager;

   private:
    DiskManager* disk_manager_;
    BufferPoolManager* buffer_pool_manager_;
    int fd_;  // 存储B+树的文件
    std::unique_ptr<IxFileHdr>
        file_hdr_;  // 存了root_page，但其初始化为2（第0页存FILE_HDR_PAGE，第1页存LEAF_HEADER_PAGE）
    mutable std::shared_mutex root_latch_;

   public:
    IxIndexHandle(DiskManager* disk_manager, BufferPoolManager* buffer_pool_manager, int fd);

    // 不涉及事务锁的接口
    bool get_value(const char* key, std::vector<Rid>* result, Transaction* transaction);

    page_id_t insert_entry(const char* key, const Rid& value, Transaction* transaction);

    bool delete_entry(const char* key, Transaction* transaction);

    // 执行器使用的接口，按照next-key locking协议加锁
    std::vector<Rid> scan_range(const IxScanRange& range, int tab_fd, Context* context);

    void insert_entry(const char* key, const Rid& value, int tab_fd, Context* context);

    void delete_entry(const char* key, const Rid& value, Context* context);

    // 事务回滚使用的接口，不会因锁冲突而失败，并且是幂等的
    void undo_insert(const char* key, const Rid& value, Context* context);

    void undo_delete(const char* key, const Rid& value, Context* context);

    // 用于索引扫描的位置
    Iid lower_bound(const char* key) const;

    Iid upper_bound(const char* key) const;

    Iid leaf_end() const;

    Iid leaf_begin() const;

   private:
    // 以下函数均要求调用者已经持有root_latch_
    bool is_empty() const { return file_hdr_->root_page_ == IX_NO_PAGE; }

    IxNodeGuard find_leaf_page(const char* key) const;

    Iid locate(const char* key, bool strictly_greater) const;

    Iid end_position() const;

    Rid gap_owner_at(const Iid& iid) const;

    Rid successor_of(const Iid& iid) const;

    bool find_entry(const char* key, Iid* iid, Rid* rid) const;

    // for insert
    page_id_t insert_into_tree(const char* key, const Rid& value);

    IxNodeGuard split(IxNodeGuard& node);

    void insert_into_parent(IxNodeGuard& old_node, const char* key, IxNodeGuard& new_node);

    // for delete
    bool delete_from_tree(const char* key);

    void coalesce_or_redistribute(IxNodeGuard& node);

    void adjust_root(IxNodeGuard& root);

    void redistribute(IxNodeGuard& neighbor, IxNodeGuard& node, IxNodeGuard& parent, int index);

    void coalesce(IxNodeGuard& left, IxNodeGuard& right, IxNodeGuard& parent, int right_index);

    // for get/create node
    IxNodeGuard fetch_guard(page_id_t page_no) const;

    IxNodeHandle* fetch_node(int page_no) const;

    IxNodeGuard create_node();

    void release_node(IxNodeGuard& node);

    // for maintain data structure
    void maintain_parent(IxNodeGuard& node);

    void link_leaf(IxNodeGuard& leaf, page_id_t prev_page_no, page_id_t next_page_no);

    void erase_leaf(IxNodeGuard& leaf);

    void maintain_child(IxNodeGuard& node, int child_idx);

    // for index scan
    Rid get_rid(const Iid& iid) const;
};
