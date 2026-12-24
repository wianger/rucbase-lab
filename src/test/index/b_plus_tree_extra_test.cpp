#include <map>
#include <random>

#include "gtest/gtest.h"

#define private public
#include "index/ix.h"
#undef private

#include "storage/buffer_pool_manager.h"

static const std::string TAB = "extra_table";

/* 补充测试：官方用例没有覆盖的空树、页面回收、重新打开、复合键以及范围扫描 */
class BPlusTreeExtraTest : public ::testing::Test {
   public:
    using Model = std::map<std::pair<int, std::string>, Rid>;

    DiskManager disk_manager_;
    BufferPoolManager bpm_{64, &disk_manager_};  // 比树小得多的缓冲池，可以暴露没有unpin的页面
    IxManager ix_{&disk_manager_, &bpm_};
    const IndexMeta index_{9, {{TAB, "a", TYPE_INT, 4, 0}, {TAB, "b", TYPE_STRING, 5, 4}}};
    const std::vector<std::string> cols_ = index_.col_names();
    std::unique_ptr<IxIndexHandle> ih_;
    Model model_;

    void SetUp() override {
        if (ix_.exists(TAB, cols_)) ix_.destroy_index(TAB, cols_);
        ix_.create_index(TAB, index_);
        open();
    }

    void TearDown() override {
        ix_.close_index(ih_.get());
        ix_.destroy_index(TAB, cols_);
    }

    void open(int order = 4) {
        ih_ = ix_.open_index(TAB, cols_);
        ih_->file_hdr_->btree_order_ = order;
    }

    static std::vector<char> encode(int a, const std::string& b) {
        std::vector<char> key(9, 0);
        memcpy(key.data(), &a, 4);
        memcpy(key.data() + 4, b.data(), b.size());
        return key;
    }

    void insert(int a, const std::string& b, Rid rid) {
        bool inserted = ih_->insert_entry(encode(a, b).data(), rid, static_cast<Transaction*>(nullptr)) != IX_NO_PAGE;
        ASSERT_EQ(inserted, model_.emplace(std::make_pair(a, b), rid).second);
    }

    void erase(int a, const std::string& b) {
        bool deleted = ih_->delete_entry(encode(a, b).data(), static_cast<Transaction*>(nullptr));
        ASSERT_EQ(deleted, model_.erase({a, b}) == 1);
    }

    // 检查子树的结构，返回叶子的深度
    int check_subtree(page_id_t page_no, page_id_t parent, const char* separator) {
        IxNodeGuard node = ih_->fetch_guard(page_no);
        EXPECT_EQ(node->get_parent_page_no(), parent);
        EXPECT_LT(node->get_size(), node->get_max_size());
        if (parent == IX_NO_PAGE) {
            EXPECT_GE(node->get_size(), node->is_leaf_page() ? !model_.empty() : 2);  // 新建的索引有一个空的根结点
        } else {
            EXPECT_GE(node->get_size(), node->get_min_size());
            EXPECT_EQ(node->compare_key(0, separator), 0);
        }
        for (int i = 1; i < node->get_size(); i++) {
            EXPECT_LT(node->compare_key(i - 1, node->get_key(i)), 0);
        }
        if (node->is_leaf_page()) return 1;
        int depth = 0;
        for (int i = 0; i < node->get_size(); i++) {
            int d = check_subtree(node->value_at(i), page_no, node->get_key(i));
            EXPECT_TRUE(i == 0 || d == depth);
            depth = d;
        }
        return depth + 1;
    }

    void check() {
        if (!ih_->is_empty()) check_subtree(ih_->file_hdr_->root_page_, IX_NO_PAGE, nullptr);
        std::vector<Rid> rids;
        for (IxScan scan(ih_.get(), ih_->leaf_begin(), ih_->leaf_end(), &bpm_); !scan.is_end(); scan.next()) {
            rids.push_back(scan.rid());
        }
        std::vector<Rid> expected;
        for (auto& [_, rid] : model_) expected.push_back(rid);
        ASSERT_EQ(rids.size(), expected.size());
        ASSERT_TRUE(std::equal(rids.begin(), rids.end(), expected.begin()));
    }
};

TEST_F(BPlusTreeExtraTest, EmptyAndRefill) {
    for (int round = 0; round < 3; round++) {
        check();
        for (int i = 0; i < 200; i++) insert(i, "x", Rid{i, round});
        check();
        for (int i = 0; i < 200; i++) erase(round % 2 ? i : 199 - i, "x");
        EXPECT_TRUE(ih_->is_empty());
        EXPECT_TRUE(ih_->leaf_begin() == ih_->leaf_end());
        erase(1, "x");  // 在空树上删除
    }
    // 被删除的结点会被复用，文件不会随着轮数增长
    EXPECT_LE(ih_->file_hdr_->num_pages_, 200);
}

TEST_F(BPlusTreeExtraTest, RandomOperationsAndReopen) {
    std::mt19937 rng(7);
    const std::string suffix[] = {"", "a", "ab", "zzzzz"};
    for (int step = 0; step < 12000; step++) {
        int a = static_cast<int>(rng() % 400) - 200;
        const std::string& b = suffix[rng() % 4];
        // 交替处于增长阶段和收缩阶段
        if (rng() % 10 < (step / 3000 % 2 == 0 ? 7u : 2u)) {
            insert(a, b, Rid{step, a});
        } else {
            erase(a, b);
        }
        if (step % 500 == 0) check();
        if (step % 3000 == 2999) {
            ix_.close_index(ih_.get());
            open(step % 2 ? 4 : 5);
            check();
        }
    }
    for (auto& [key, rid] : model_) {
        std::vector<Rid> result;
        ASSERT_TRUE(ih_->get_value(encode(key.first, key.second).data(), &result, nullptr));
        ASSERT_TRUE(result.size() == 1 && result[0] == rid);
    }
}

TEST_F(BPlusTreeExtraTest, RangeScan) {
    for (int i = 0; i < 300; i += 3) insert(i, "k", Rid{i, 0});
    for (int lo = -2; lo < 304; lo += 7) {
        for (int hi = lo; hi < 310; hi += 23) {
            for (int flags = 0; flags < 4; flags++) {
                IxScanRange range;
                range.lower = encode(lo, "k");
                range.upper = encode(hi, "k");
                range.lower_inclusive = flags & 1;
                range.upper_inclusive = flags & 2;
                std::vector<int> expected;
                for (int i = 0; i < 300; i += 3) {
                    if ((flags & 1 ? i >= lo : i > lo) && (flags & 2 ? i <= hi : i < hi)) expected.push_back(i);
                }
                std::vector<int> actual;
                for (auto& rid : ih_->scan_range(range, 0, nullptr)) actual.push_back(rid.page_no);
                ASSERT_EQ(actual, expected) << lo << " " << hi << " " << flags;
            }
        }
    }
}

TEST_F(BPlusTreeExtraTest, UndoIsIdempotent) {
    LockManager lock_manager;
    Transaction txn(1);
    Context context(&lock_manager, nullptr, &txn);
    const Rid rid{5, 5}, other{6, 6};
    auto key = encode(5, "k");
    insert(5, "k", rid);
    ih_->undo_delete(key.data(), rid, &context);    // 已经存在
    ih_->undo_insert(key.data(), other, &context);  // 指向其他记录
    check();
    ih_->undo_insert(key.data(), rid, &context);
    ih_->undo_insert(key.data(), rid, &context);
    EXPECT_TRUE(ih_->is_empty());
    ih_->undo_delete(key.data(), rid, &context);
    check();
    EXPECT_THROW(ih_->insert_entry(key.data(), other, 0, &context), DuplicateKeyError);
    EXPECT_THROW(ih_->delete_entry(key.data(), other, &context), IndexEntryNotFoundError);
}
