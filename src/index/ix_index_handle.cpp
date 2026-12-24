/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "ix_index_handle.h"

#include <algorithm>

/* -------------------------------- 结点内的操作 -------------------------------- */

/**
 * @brief 在当前node中查找第一个>=target的key_idx
 *
 * @return key_idx，范围为[0,num_key]，如果返回的key_idx=num_key，则表示target大于最后一个key
 * @note 返回key index（同时也是rid index），作为slot no
 */
int IxNodeHandle::lower_bound(const char* target) const {
    int left = 0, right = get_size();
    while (left < right) {
        int mid = left + (right - left) / 2;
        if (compare_key(mid, target) < 0) {
            left = mid + 1;
        } else {
            right = mid;
        }
    }
    return left;
}

/**
 * @brief 在当前node中查找第一个>target的key_idx
 *
 * @return key_idx，范围为[0,num_key]，如果返回的key_idx=num_key，则表示target大于等于最后一个key
 */
int IxNodeHandle::upper_bound(const char* target) const {
    int left = 0, right = get_size();
    while (left < right) {
        int mid = left + (right - left) / 2;
        if (compare_key(mid, target) <= 0) {
            left = mid + 1;
        } else {
            right = mid;
        }
    }
    return left;
}

/**
 * @brief 用于叶子结点根据key来查找该结点中的键值对
 * 值value作为传出参数，函数返回是否查找成功
 *
 * @param key 目标key
 * @param[out] value 传出参数，目标key对应的Rid
 * @return 目标key是否存在
 */
bool IxNodeHandle::leaf_lookup(const char* key, Rid** value) const {
    int pos = lower_bound(key);
    if (pos == get_size() || compare_key(pos, key) != 0) {
        return false;
    }
    *value = get_rid(pos);
    return true;
}

/**
 * 用于内部结点（非叶子节点）查找目标key所在的孩子结点（子树）
 * @param key 目标key
 * @return page_id_t 目标key所在的孩子节点（子树）的存储页面编号
 */
page_id_t IxNodeHandle::internal_lookup(const char* key) const {
    // 每个key是对应子树中的最小值，因此目标子树是最后一个key<=target的子树；
    // target比所有key都小时，归入第一个子树
    return value_at(std::max(upper_bound(key) - 1, 0));
}

/**
 * @brief 在指定位置插入n个连续的键值对
 * 将key的前n位插入到原来keys中的pos位置；将rid的前n位插入到原来rids中的pos位置
 *
 * @param pos 要插入键值对的位置
 * @param (key, rid) 连续键值对的起始地址，也就是第一个键值对，可以通过(key, rid)来获取n个键值对
 * @param n 键值对数量
 * @note [0,pos)           [pos,num_key)
 *                            key_slot
 *                            /      \
 *                           /        \
 *       [0,pos)     [pos,pos+n)   [pos+n,num_key+n)
 *                      key           key_slot
 */
void IxNodeHandle::insert_pairs(int pos, const char* key, const Rid* rid, int n) {
    const int size = get_size();
    assert(pos >= 0 && pos <= size && size + n <= get_max_size());
    const size_t key_len = file_hdr->col_tot_len_;
    memmove(get_key(pos + n), get_key(pos), (size - pos) * key_len);
    memcpy(get_key(pos), key, n * key_len);
    memmove(get_rid(pos + n), get_rid(pos), (size - pos) * sizeof(Rid));
    memcpy(get_rid(pos), rid, n * sizeof(Rid));
    set_size(size + n);
}

/**
 * @brief 用于在结点中插入单个键值对，重复的key不插入。
 * 函数返回插入后的键值对数量
 *
 * @param (key, value) 要插入的键值对
 * @return int 键值对数量
 */
int IxNodeHandle::insert(const char* key, const Rid& value) {
    int pos = lower_bound(key);
    if (pos == get_size() || compare_key(pos, key) != 0) {
        insert_pair(pos, key, value);
    }
    return get_size();
}

/**
 * @brief 用于在结点中的指定位置删除单个键值对
 *
 * @param pos 要删除键值对的位置
 */
void IxNodeHandle::erase_pair(int pos) {
    const int size = get_size();
    assert(pos >= 0 && pos < size);
    memmove(get_key(pos), get_key(pos + 1), static_cast<size_t>(size - pos - 1) * file_hdr->col_tot_len_);
    memmove(get_rid(pos), get_rid(pos + 1), (size - pos - 1) * sizeof(Rid));
    set_size(size - 1);
}

/**
 * @brief 用于在结点中删除指定key的键值对。函数返回删除后的键值对数量
 *
 * @param key 要删除的键值对key值
 * @return 完成删除操作后的键值对数量
 */
int IxNodeHandle::remove(const char* key) {
    int pos = lower_bound(key);
    if (pos < get_size() && compare_key(pos, key) == 0) {
        erase_pair(pos);
    }
    return get_size();
}

/**
 * @brief 由parent调用，寻找child，返回child在parent中的rid_idx∈[0,page_hdr->num_key)
 */
int IxNodeHandle::find_child(page_id_t child_page_no) const {
    for (int i = 0; i < get_size(); i++) {
        if (value_at(i) == child_page_no) {
            return i;
        }
    }
    throw InternalError("IxNodeHandle::find_child Error: B+ tree is corrupted");
}

/* -------------------------------- 查找 -------------------------------- */

IxIndexHandle::IxIndexHandle(DiskManager* disk_manager, BufferPoolManager* buffer_pool_manager, int fd)
    : disk_manager_(disk_manager), buffer_pool_manager_(buffer_pool_manager), fd_(fd) {
    alignas(int) char buf[PAGE_SIZE];
    disk_manager_->read_page(fd, IX_FILE_HDR_PAGE, buf, PAGE_SIZE);
    file_hdr_ = std::make_unique<IxFileHdr>();
    file_hdr_->deserialize(buf);
    // disk_manager管理的fd对应的文件中，设置从file_hdr_->num_pages开始分配page_no
    disk_manager_->set_fd2pageno(fd, file_hdr_->num_pages_);
}

/**
 * @brief 用于查找指定键所在的叶子结点，要求树非空
 * @param key 要查找的目标key值
 * @return 目标叶子结点，离开作用域时自动unpin
 */
IxNodeGuard IxIndexHandle::find_leaf_page(const char* key) const {
    IxNodeGuard node = fetch_guard(file_hdr_->root_page_);
    while (!node->is_leaf_page()) {
        node = fetch_guard(node->internal_lookup(key));
    }
    return node;
}

/**
 * @brief 用于查找指定键在叶子结点中的对应的值result
 *
 * @param key 查找的目标key值
 * @param result 用于存放结果的容器
 * @param transaction 事务指针
 * @return bool 返回目标键值对是否存在
 */
bool IxIndexHandle::get_value(const char* key, std::vector<Rid>* result, Transaction* transaction) {
    std::shared_lock latch{root_latch_};
    Rid rid;
    if (!find_entry(key, nullptr, &rid)) {
        return false;
    }
    result->push_back(rid);
    return true;
}

/**
 * @brief 查找key对应的索引项
 * @param[out] iid 索引项的位置，不需要时可以传入nullptr
 * @param[out] rid 索引项指向的记录
 */
bool IxIndexHandle::find_entry(const char* key, Iid* iid, Rid* rid) const {
    if (is_empty()) {
        return false;
    }
    IxNodeGuard leaf = find_leaf_page(key);
    Rid* value;
    if (!leaf->leaf_lookup(key, &value)) {
        return false;
    }
    *rid = *value;
    if (iid != nullptr) {
        *iid = Iid{leaf->get_page_no(), static_cast<int>(value - leaf->get_rid(0))};
    }
    return true;
}

/**
 * @brief 查找第一个>=key（strictly_greater为false）或>key（strictly_greater为true）的索引项的位置
 * @return 不存在满足条件的索引项时返回end_position()
 */
Iid IxIndexHandle::locate(const char* key, bool strictly_greater) const {
    if (is_empty()) {
        return end_position();
    }
    IxNodeGuard leaf = find_leaf_page(key);
    int slot_no = strictly_greater ? leaf->upper_bound(key) : leaf->lower_bound(key);
    if (slot_no == leaf->get_size() && leaf->get_page_no() != file_hdr_->last_leaf_) {
        return Iid{leaf->get_next_leaf(), 0};  // 规范化：落在叶子末尾时指向下一个叶子的开头
    }
    return Iid{leaf->get_page_no(), slot_no};
}

/** @brief FindLeafPage + lower_bound */
Iid IxIndexHandle::lower_bound(const char* key) const {
    std::shared_lock latch{root_latch_};
    return locate(key, false);
}

/** @brief FindLeafPage + upper_bound */
Iid IxIndexHandle::upper_bound(const char* key) const {
    std::shared_lock latch{root_latch_};
    return locate(key, true);
}

/**
 * @brief 指向最后一个叶子的最后一个结点的后一个
 * 用处在于可以作为IxScan的最后一个
 *
 * @return Iid
 */
Iid IxIndexHandle::leaf_end() const {
    std::shared_lock latch{root_latch_};
    return end_position();
}

Iid IxIndexHandle::end_position() const {
    IxNodeGuard node = fetch_guard(file_hdr_->last_leaf_);
    return Iid{file_hdr_->last_leaf_, node->get_size()};
}

/**
 * @brief 指向第一个叶子的第一个结点
 * 用处在于可以作为IxScan的第一个
 *
 * @return Iid
 */
Iid IxIndexHandle::leaf_begin() const {
    std::shared_lock latch{root_latch_};
    return Iid{file_hdr_->first_leaf_, 0};
}

/**
 * @brief 这里把iid转换成了rid，即iid的slot_no作为node的rid_idx(key_idx)
 * node其实就是把slot_no作为键值对数组的下标
 * 换而言之，每个iid对应的索引槽存了一对(key,rid)，指向了(要建立索引的属性首地址,插入/删除记录的位置)
 *
 * @param iid
 * @return Rid
 * @note iid和rid存的不是一个东西，rid是上层传过来的记录位置，iid是索引内部生成的索引槽位置
 */
Rid IxIndexHandle::get_rid(const Iid& iid) const {
    std::shared_lock latch{root_latch_};
    IxNodeGuard node = fetch_guard(iid.page_no);
    if (iid.slot_no >= node->get_size()) {
        throw IndexEntryNotFoundError();
    }
    return *node->get_rid(iid.slot_no);
}

/* -------------------------------- 带事务锁的操作 -------------------------------- */

/**
 * @brief 返回以iid处的索引项为右端点的间隙的标识；iid为末尾位置时返回SUPREMUM_RID
 */
Rid IxIndexHandle::gap_owner_at(const Iid& iid) const {
    IxNodeGuard node = fetch_guard(iid.page_no);
    return iid.slot_no < node->get_size() ? *node->get_rid(iid.slot_no) : SUPREMUM_RID;
}

/**
 * @brief 返回iid处索引项的后继索引项所标识的间隙
 */
Rid IxIndexHandle::successor_of(const Iid& iid) const {
    IxNodeGuard node = fetch_guard(iid.page_no);
    if (iid.slot_no + 1 < node->get_size() || iid.page_no == file_hdr_->last_leaf_) {
        return gap_owner_at(Iid{iid.page_no, iid.slot_no + 1});
    }
    return gap_owner_at(Iid{node->get_next_leaf(), 0});
}

/**
 * @brief 返回范围内所有索引项指向的记录，按索引键升序排列
 * @param range 扫描范围
 * @param tab_fd 索引所属表的数据文件句柄，用于申请记录锁
 * @param context 提供事务和锁管理器，对范围内的每条记录加S锁，并对扫描经过的每个间隙加S锁（next-key locking），
 *                使得其他事务不能在该范围内插入、删除或修改记录，从而避免幻读。
 *                等值查询命中时只需要记录锁：唯一索引中不可能再插入相同的键
 */
std::vector<Rid> IxIndexHandle::scan_range(const IxScanRange& range, int tab_fd, Context* context) {
    Transaction* txn = context != nullptr ? context->txn_ : nullptr;
    std::shared_lock latch{root_latch_};
    std::vector<Rid> rids;
    std::vector<LockDataId> locks;  // 当前叶子结点中需要加锁的对象，一次申请以减少对锁管理器的访问
    const Iid begin = locate(range.lower.data(), !range.lower_inclusive);
    IxNodeGuard leaf = fetch_guard(begin.page_no);
    for (int slot_no = begin.slot_no;; slot_no = 0) {
        bool finished = false;
        for (; slot_no < leaf->get_size() && !finished; slot_no++) {
            const Rid rid = *leaf->get_rid(slot_no);
            const int cmp = leaf->compare_key(slot_no, range.upper.data());
            const bool in_range = cmp < 0 || (cmp == 0 && range.upper_inclusive);
            if (!(in_range && range.is_point)) {
                locks.push_back({LockDataType::GAP, fd_, rid});
            }
            if (in_range) {
                locks.push_back({LockDataType::RECORD, tab_fd, rid});
                rids.push_back(rid);
            }
            finished = !in_range || range.is_point;
        }
        const bool is_last = leaf->get_page_no() == file_hdr_->last_leaf_;
        if (!finished && is_last) {
            locks.push_back({LockDataType::GAP, fd_, SUPREMUM_RID});
        }
        if (txn != nullptr) {
            context->lock_mgr_->lock_shared_on_range(txn, locks, tab_fd);
        }
        if (finished || is_last) {
            return rids;
        }
        locks.clear();
        leaf = fetch_guard(leaf->get_next_leaf());
    }
}

/**
 * @brief 事务插入索引项
 * @param key 索引键
 * @param value 新记录的位置，事务已经持有其排他锁
 * @param tab_fd 索引所属表的数据文件句柄
 * @note 唯一性冲突时抛出DuplicateKeyError，锁冲突时抛出TransactionAbortException，两种情况下索引都不会被修改
 */
void IxIndexHandle::insert_entry(const char* key, const Rid& value, int tab_fd, Context* context) {
    Transaction* txn = context != nullptr ? context->txn_ : nullptr;
    std::unique_lock latch{root_latch_};
    Rid existing;
    if (find_entry(key, nullptr, &existing)) {
        if (txn != nullptr) {
            // 已有的索引项可能来自未提交的插入，加锁成功才能确认它真实存在
            context->lock_mgr_->lock_shared_on_record(txn, existing, tab_fd);
        }
        throw DuplicateKeyError(disk_manager_->get_file_name(fd_));
    }
    const Rid next = gap_owner_at(locate(key, false));
    if (txn != nullptr) {
        context->lock_mgr_->check_insert_into_gap(txn, next, fd_);
    }
    insert_into_tree(key, value);
    if (txn != nullptr) {
        // 间隙(prev, next)分裂为(prev, key)和(key, next)，事务自己持有的间隙锁需要覆盖两个部分
        context->lock_mgr_->inherit_gap(next, value, fd_);
    }
}

/**
 * @brief 事务删除索引项
 * @param key 索引键
 * @param value 被删除记录的位置，事务已经持有其排他锁
 */
void IxIndexHandle::delete_entry(const char* key, const Rid& value, Context* context) {
    std::unique_lock latch{root_latch_};
    Iid iid;
    Rid rid;
    if (!find_entry(key, &iid, &rid) || rid != value) {
        throw IndexEntryNotFoundError();
    }
    if (context != nullptr && context->txn_ != nullptr) {
        // 删除后索引项两侧的间隙合并到后继索引项。事务结束前必须排他地持有合并后的间隙：
        // 其他事务如果扫描它会读到未提交的删除，如果在其中插入相同的键则会使当前事务无法回滚
        const Rid next = successor_of(iid);
        context->lock_mgr_->lock_exclusive_on_gap(context->txn_, value, fd_);
        context->lock_mgr_->lock_exclusive_on_gap(context->txn_, next, fd_);
    }
    delete_from_tree(key);
}

/**
 * @brief 撤销索引项的插入，索引项不存在或者指向其他记录时不做任何操作
 */
void IxIndexHandle::undo_insert(const char* key, const Rid& value, Context* context) {
    std::unique_lock latch{root_latch_};
    Iid iid;
    Rid rid;
    if (!find_entry(key, &iid, &rid) || rid != value) {
        return;
    }
    // 其他事务可能以该索引项为右端点持有间隙锁，索引项消失后由后继索引项继承
    context->lock_mgr_->inherit_gap(value, successor_of(iid), fd_);
    delete_from_tree(key);
}

/**
 * @brief 撤销索引项的删除，索引项已经存在时不做任何操作
 */
void IxIndexHandle::undo_delete(const char* key, const Rid& value, Context* context) {
    std::unique_lock latch{root_latch_};
    Rid rid;
    if (find_entry(key, nullptr, &rid)) {
        return;
    }
    const Rid next = gap_owner_at(locate(key, false));
    insert_into_tree(key, value);
    context->lock_mgr_->inherit_gap(next, value, fd_);
}

/* -------------------------------- 插入 -------------------------------- */

/**
 * @brief 将指定键值对插入到B+树中
 * @param (key, value) 要插入的键值对
 * @param transaction 事务指针
 * @return page_id_t 插入到的叶结点的page_no，key已经存在时返回IX_NO_PAGE
 */
page_id_t IxIndexHandle::insert_entry(const char* key, const Rid& value, Transaction* transaction) {
    std::unique_lock latch{root_latch_};
    return insert_into_tree(key, value);
}

page_id_t IxIndexHandle::insert_into_tree(const char* key, const Rid& value) {
    if (is_empty()) {
        IxNodeGuard root = create_node();
        root->page_hdr->is_leaf = true;
        link_leaf(root, IX_LEAF_HEADER_PAGE, IX_LEAF_HEADER_PAGE);
        file_hdr_->root_page_ = root->get_page_no();
    }

    IxNodeGuard leaf = find_leaf_page(key);
    const int old_size = leaf->get_size();
    if (leaf->insert(key, value) == old_size) {
        return IX_NO_PAGE;
    }
    leaf.mark_dirty();
    maintain_parent(leaf);  // 插入的key可能成为结点的最小值
    if (leaf->get_size() < leaf->get_max_size()) {
        return leaf->get_page_no();
    }
    IxNodeGuard new_leaf = split(leaf);
    insert_into_parent(leaf, new_leaf->get_key(0), new_leaf);
    return new_leaf->compare_key(0, key) <= 0 ? new_leaf->get_page_no() : leaf->get_page_no();
}

/**
 * @brief  将传入的一个node拆分(Split)成两个结点，在node的右边生成一个新结点new node
 * @param node 需要拆分的结点
 * @return 拆分得到的new_node，其父结点暂时与node相同
 */
IxNodeGuard IxIndexHandle::split(IxNodeGuard& node) {
    IxNodeGuard new_node = create_node();
    new_node->page_hdr->is_leaf = node->is_leaf_page();
    new_node->set_parent_page_no(node->get_parent_page_no());

    const int pos = node->get_size() / 2;
    new_node->insert_pairs(0, node->get_key(pos), node->get_rid(pos), node->get_size() - pos);
    node->set_size(pos);
    node.mark_dirty();

    if (node->is_leaf_page()) {
        link_leaf(new_node, node->get_page_no(), node->get_next_leaf());
    } else {
        for (int i = 0; i < new_node->get_size(); i++) {
            maintain_child(new_node, i);
        }
    }
    return new_node;
}

/**
 * @brief Insert key & value pair into internal page after split
 * 拆分(Split)后，向上找到old_node的父结点
 * 将new_node的第一个key插入到父结点，其位置在 父结点指向old_node的孩子指针 之后
 * 如果插入后>=maxsize，则必须继续拆分父结点，然后在其父结点的父结点再插入，即需要递归
 * 直到找到的old_node为根结点时，结束递归（此时将会新建一个根R，关键字为key，old_node和new_node为其孩子）
 *
 * @param (old_node, new_node) 原结点为old_node，old_node被分裂之后产生了新的右兄弟结点new_node
 * @param key 要插入parent的key
 */
void IxIndexHandle::insert_into_parent(IxNodeGuard& old_node, const char* key, IxNodeGuard& new_node) {
    if (old_node->is_root_page()) {
        IxNodeGuard root = create_node();
        root->insert_pair(0, old_node->get_key(0), Rid{old_node->get_page_no(), -1});
        root->insert_pair(1, key, Rid{new_node->get_page_no(), -1});
        old_node->set_parent_page_no(root->get_page_no());
        new_node->set_parent_page_no(root->get_page_no());
        file_hdr_->root_page_ = root->get_page_no();
        return;
    }
    IxNodeGuard parent = fetch_guard(old_node->get_parent_page_no());
    const int index = parent->find_child(old_node->get_page_no());
    parent->insert_pair(index + 1, key, Rid{new_node->get_page_no(), -1});
    parent.mark_dirty();
    if (parent->get_size() == parent->get_max_size()) {
        IxNodeGuard new_parent = split(parent);
        insert_into_parent(parent, new_parent->get_key(0), new_parent);
    }
}

/* -------------------------------- 删除 -------------------------------- */

/**
 * @brief 用于删除B+树中含有指定key的键值对
 * @param key 要删除的key值
 * @param transaction 事务指针
 * @return 是否删除成功，key不存在时返回false
 */
bool IxIndexHandle::delete_entry(const char* key, Transaction* transaction) {
    std::unique_lock latch{root_latch_};
    return delete_from_tree(key);
}

bool IxIndexHandle::delete_from_tree(const char* key) {
    if (is_empty()) {
        return false;
    }
    IxNodeGuard leaf = find_leaf_page(key);
    const int old_size = leaf->get_size();
    if (leaf->remove(key) == old_size) {
        return false;
    }
    leaf.mark_dirty();
    if (leaf->get_size() > 0) {
        maintain_parent(leaf);  // 被删除的可能是结点的最小值
    }
    coalesce_or_redistribute(leaf);
    return true;
}

/**
 * @brief 用于处理合并和重分配的逻辑，用于删除键值对后调用
 *
 * @param node 执行完删除操作的结点
 * @note If sibling's size + input page's size >= 2 * page's minsize, then redistribute.
 * Otherwise, merge(Coalesce).
 */
void IxIndexHandle::coalesce_or_redistribute(IxNodeGuard& node) {
    if (node->is_root_page()) {
        adjust_root(node);
        return;
    }
    if (node->get_size() >= node->get_min_size()) {
        return;
    }
    IxNodeGuard parent = fetch_guard(node->get_parent_page_no());
    const int index = parent->find_child(node->get_page_no());
    // 优先选取前驱结点作为兄弟结点
    IxNodeGuard neighbor = fetch_guard(parent->value_at(index > 0 ? index - 1 : index + 1));
    if (node->get_size() + neighbor->get_size() >= 2 * node->get_min_size()) {
        redistribute(neighbor, node, parent, index);
    } else if (index > 0) {
        coalesce(neighbor, node, parent, index);
    } else {
        coalesce(node, neighbor, parent, index + 1);
    }
}

/**
 * @brief 用于当根结点被删除了一个键值对之后的处理
 * 1. 根结点是内部结点且只剩一个孩子：孩子成为新的根结点
 * 2. 根结点是叶子结点且为空：整棵树变为空树
 * @note size of root page can be less than min size and this method is only called within coalesce_or_redistribute()
 */
void IxIndexHandle::adjust_root(IxNodeGuard& root) {
    if (!root->is_leaf_page() && root->get_size() == 1) {
        IxNodeGuard child = fetch_guard(root->value_at(0));
        child->set_parent_page_no(IX_NO_PAGE);
        child.mark_dirty();
        file_hdr_->root_page_ = child->get_page_no();
        release_node(root);
    } else if (root->is_leaf_page() && root->get_size() == 0) {
        erase_leaf(root);
        file_hdr_->root_page_ = IX_NO_PAGE;
        release_node(root);
    }
}

/**
 * @brief 重新分配node和兄弟结点neighbor的键值对，从neighbor中移动一个键值对到node
 *
 * @param neighbor sibling page of input "node"
 * @param node 刚被删除过一个key的结点
 * @param parent the parent of "node" and "neighbor"
 * @param index node在parent中的rid_idx
 * index=0，则neighbor是node后继结点，表示：node(left)      neighbor(right)
 * index>0，则neighbor是node前驱结点，表示：neighbor(left)  node(right)
 */
void IxIndexHandle::redistribute(IxNodeGuard& neighbor, IxNodeGuard& node, IxNodeGuard& parent, int index) {
    const bool from_right = index == 0;
    const int src = from_right ? 0 : neighbor->get_size() - 1;
    const int dst = from_right ? node->get_size() : 0;
    node->insert_pair(dst, neighbor->get_key(src), *neighbor->get_rid(src));
    neighbor->erase_pair(src);
    maintain_child(node, dst);
    // 只有右侧结点的最小值发生了变化，它不是parent的第一个孩子，因此不需要继续向上更新
    if (from_right) {
        parent->set_key(index + 1, neighbor->get_key(0));
    } else {
        parent->set_key(index, node->get_key(0));
    }
    neighbor.mark_dirty();
    node.mark_dirty();
    parent.mark_dirty();
}

/**
 * @brief 合并(Coalesce)函数将right中的所有键值对移动到其直接前驱left中，然后删除right，
 * 并对parent递归地进行合并或重分配
 *
 * @param (left, right) 相邻的两个兄弟结点
 * @param parent 两个结点的父结点
 * @param right_index right在parent中的rid_idx
 */
void IxIndexHandle::coalesce(IxNodeGuard& left, IxNodeGuard& right, IxNodeGuard& parent, int right_index) {
    const int old_size = left->get_size();
    left->insert_pairs(old_size, right->get_key(0), right->get_rid(0), right->get_size());
    for (int i = old_size; i < left->get_size(); i++) {
        maintain_child(left, i);
    }
    left.mark_dirty();

    if (right->is_leaf_page()) {
        erase_leaf(right);
    }
    release_node(right);

    parent->erase_pair(right_index);
    parent.mark_dirty();
    coalesce_or_redistribute(parent);
}

/* -------------------------------- 辅助函数 -------------------------------- */

/** @brief 获取一个指定结点，离开作用域时自动unpin */
IxNodeGuard IxIndexHandle::fetch_guard(page_id_t page_no) const {
    return IxNodeGuard(file_hdr_.get(), PageGuard::fetch(buffer_pool_manager_, PageId{fd_, page_no}));
}

/**
 * @brief 获取一个指定结点，供单元测试遍历B+树使用，内部实现统一使用fetch_guard
 *
 * @note pin the page, remember to unpin it outside!
 */
IxNodeHandle* IxIndexHandle::fetch_node(int page_no) const {
    Page* page = buffer_pool_manager_->fetch_page(PageId{fd_, page_no});
    return new IxNodeHandle(file_hdr_.get(), page);
}

/**
 * @brief 创建一个新的内部结点，优先复用已经删除的结点的页面
 */
IxNodeGuard IxIndexHandle::create_node() {
    const page_id_t free_page_no = file_hdr_->first_free_page_no_;
    IxNodeGuard node = free_page_no != IX_NO_PAGE
                           ? fetch_guard(free_page_no)
                           : IxNodeGuard(file_hdr_.get(), PageGuard::create(buffer_pool_manager_, fd_));
    if (free_page_no != IX_NO_PAGE) {
        file_hdr_->first_free_page_no_ = node->page_hdr->next_free_page_no;
    } else {
        file_hdr_->num_pages_++;
    }
    *node->page_hdr = IxPageHdr{IX_NO_PAGE, IX_NO_PAGE, 0, false, IX_NO_PAGE, IX_NO_PAGE};
    node.mark_dirty();
    return node;
}

/**
 * @brief 删除结点，将其页面加入空闲页面链表
 */
void IxIndexHandle::release_node(IxNodeGuard& node) {
    node->set_size(0);
    node->page_hdr->next_free_page_no = file_hdr_->first_free_page_no_;
    node.mark_dirty();
    file_hdr_->first_free_page_no_ = node->get_page_no();
}

/**
 * @brief 从node开始更新其父节点的第一个key，一直向上更新直到根节点
 */
void IxIndexHandle::maintain_parent(IxNodeGuard& node) {
    const char* first_key = node->get_key(0);  // node在整个过程中保持pin，指针始终有效
    page_id_t child_no = node->get_page_no();
    page_id_t parent_no = node->get_parent_page_no();
    while (parent_no != IX_NO_PAGE) {
        IxNodeGuard parent = fetch_guard(parent_no);
        const int index = parent->find_child(child_no);
        if (parent->compare_key(index, first_key) == 0) {
            return;
        }
        parent->set_key(index, first_key);
        parent.mark_dirty();
        if (index != 0) {
            return;  // parent的最小值没有改变
        }
        child_no = parent_no;
        parent_no = parent->get_parent_page_no();
    }
}

/**
 * @brief 将叶子结点插入到叶子链表的prev和next之间。
 * 链表以IX_LEAF_HEADER_PAGE为哨兵构成环，哨兵的后继为首叶结点，前驱为尾叶结点
 */
void IxIndexHandle::link_leaf(IxNodeGuard& leaf, page_id_t prev_page_no, page_id_t next_page_no) {
    const page_id_t page_no = leaf->get_page_no();
    leaf->set_prev_leaf(prev_page_no);
    leaf->set_next_leaf(next_page_no);
    leaf.mark_dirty();

    IxNodeGuard prev = fetch_guard(prev_page_no);
    prev->set_next_leaf(page_no);
    prev.mark_dirty();
    IxNodeGuard next = fetch_guard(next_page_no);
    next->set_prev_leaf(page_no);
    next.mark_dirty();

    if (prev_page_no == IX_LEAF_HEADER_PAGE) file_hdr_->first_leaf_ = page_no;
    if (next_page_no == IX_LEAF_HEADER_PAGE) file_hdr_->last_leaf_ = page_no;
}

/**
 * @brief 要删除leaf之前调用此函数，更新leaf前驱结点的next指针和后继结点的prev指针
 *
 * @param leaf 要删除的leaf
 */
void IxIndexHandle::erase_leaf(IxNodeGuard& leaf) {
    const page_id_t prev_page_no = leaf->get_prev_leaf();
    const page_id_t next_page_no = leaf->get_next_leaf();

    IxNodeGuard prev = fetch_guard(prev_page_no);
    prev->set_next_leaf(next_page_no);
    prev.mark_dirty();
    IxNodeGuard next = fetch_guard(next_page_no);
    next->set_prev_leaf(prev_page_no);
    next.mark_dirty();

    if (prev_page_no == IX_LEAF_HEADER_PAGE) file_hdr_->first_leaf_ = next_page_no;
    if (next_page_no == IX_LEAF_HEADER_PAGE) file_hdr_->last_leaf_ = prev_page_no;
}

/**
 * @brief 将node的第child_idx个孩子结点的父节点置为node，叶子结点没有孩子，不做任何操作
 */
void IxIndexHandle::maintain_child(IxNodeGuard& node, int child_idx) {
    if (node->is_leaf_page()) {
        return;
    }
    IxNodeGuard child = fetch_guard(node->value_at(child_idx));
    child->set_parent_page_no(node->get_page_no());
    child.mark_dirty();
}
