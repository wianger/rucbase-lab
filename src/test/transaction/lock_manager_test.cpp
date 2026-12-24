#include "transaction/concurrency/lock_manager.h"

#include <functional>
#include <thread>

#include "gtest/gtest.h"

using Lock = std::function<bool(LockManager&, Transaction*)>;

static constexpr int TAB = 3;
static constexpr int IX = 4;
static const Rid R1{1, 1}, R2{1, 2}, R3{1, 3};

static const Lock IS = [](LockManager& m, Transaction* t) { return m.lock_IS_on_table(t, TAB); };
static const Lock IX_ = [](LockManager& m, Transaction* t) { return m.lock_IX_on_table(t, TAB); };
static const Lock S = [](LockManager& m, Transaction* t) { return m.lock_shared_on_table(t, TAB); };
static const Lock SIX = [](LockManager& m, Transaction* t) { return S(m, t) && IX_(m, t); };
static const Lock X = [](LockManager& m, Transaction* t) { return m.lock_exclusive_on_table(t, TAB); };

static bool conflicts(LockManager& m, Transaction* t, const Lock& lock) {
    try {
        EXPECT_TRUE(lock(m, t));
        return false;
    } catch (TransactionAbortException& e) {
        return true;
    }
}

TEST(LockManagerTest, CompatibilityMatrix) {
    const Lock modes[] = {IS, IX_, S, SIX, X};
    const bool expected[5][5] = {
        {true, true, true, true, false},    {true, true, false, false, false},   {true, false, true, false, false},
        {true, false, false, false, false}, {false, false, false, false, false},
    };
    for (int i = 0; i < 5; i++) {
        for (int j = 0; j < 5; j++) {
            LockManager m;
            Transaction a(1), b(2);
            modes[i](m, &a);
            EXPECT_EQ(!conflicts(m, &b, modes[j]), expected[i][j]) << i << " " << j;
        }
    }
}

TEST(LockManagerTest, Upgrade) {
    LockManager m;
    Transaction a(1), b(2), c(3);
    // S + IX = SIX，仍然允许其他事务持有IS
    S(m, &a);
    IX_(m, &a);
    EXPECT_FALSE(conflicts(m, &b, IS));
    EXPECT_TRUE(conflicts(m, &c, IX_));
    // 其他事务持有IS时不能升级为X，失败后原来的锁不变
    EXPECT_TRUE(conflicts(m, &a, X));
    m.unlock_all(&b);
    EXPECT_FALSE(conflicts(m, &a, X));
    EXPECT_FALSE(conflicts(m, &a, IS));  // 不会降级
    EXPECT_TRUE(conflicts(m, &c, IS));
    m.unlock_all(&a);
    EXPECT_TRUE(a.get_lock_set().empty());
    EXPECT_FALSE(conflicts(m, &c, X));
}

TEST(LockManagerTest, RecordLock) {
    LockManager m;
    Transaction a(1), b(2);
    EXPECT_TRUE(m.lock_shared_on_record(&a, R1, TAB));
    EXPECT_TRUE(m.lock_shared_on_record(&b, R1, TAB));
    EXPECT_THROW(m.lock_exclusive_on_record(&a, R1, TAB), TransactionAbortException);
    EXPECT_FALSE(m.try_lock_exclusive_on_record(&a, R1, TAB));
    EXPECT_TRUE(m.lock_exclusive_on_record(&a, R2, TAB));
    EXPECT_THROW(m.lock_shared_on_record(&b, R2, TAB), TransactionAbortException);
    // 行锁会自动申请表级意向锁
    EXPECT_TRUE(conflicts(m, &b, S));
}

TEST(LockManagerTest, TableLockCoversRecords) {
    LockManager m;
    Transaction a(1);
    X(m, &a);
    for (int i = 0; i < 100; i++) {
        m.lock_exclusive_on_record(&a, Rid{1, i}, TAB);
        m.lock_shared_on_record(&a, Rid{2, i}, TAB);
    }
    EXPECT_EQ(a.get_lock_set().size(), 1u);
}

TEST(LockManagerTest, GapLock) {
    LockManager m;
    Transaction a(1), b(2);
    m.lock_shared_on_range(&a, {{LockDataType::GAP, IX, R1}}, TAB);
    m.lock_shared_on_range(&b, {{LockDataType::GAP, IX, R1}}, TAB);
    // 只有自己持有间隙锁时才能插入
    EXPECT_THROW(m.check_insert_into_gap(&a, R1, IX), TransactionAbortException);
    EXPECT_NO_THROW(m.check_insert_into_gap(&a, R2, IX));
    m.unlock_all(&a);
    EXPECT_NO_THROW(m.check_insert_into_gap(&b, R1, IX));
    // 间隙锁与相同rid的行锁互不影响
    EXPECT_FALSE(
        conflicts(m, &a, [](LockManager& m, Transaction* t) { return m.lock_exclusive_on_record(t, R1, IX); }));
}

// 锁过多时升级为表锁；与其他事务冲突而无法升级时，继续使用行锁
TEST(LockManagerTest, Escalation) {
    std::vector<LockDataId> ids;
    for (int i = 0; i <= static_cast<int>(LockManager::LOCK_ESCALATION_THRESHOLD); i++) {
        ids.push_back({LockDataType::RECORD, TAB, Rid{2, i}});
    }
    for (bool has_writer : {false, true}) {
        LockManager m;
        Transaction a(1), b(2);
        if (has_writer) {
            m.lock_exclusive_on_record(&b, R1, TAB);
        }
        m.lock_shared_on_range(&a, ids, TAB);
        const size_t before = a.get_lock_set().size();
        m.lock_shared_on_range(&a, {{LockDataType::RECORD, TAB, R2}}, TAB);
        EXPECT_EQ(a.get_lock_set().size(), before + (has_writer ? 1 : 0));
        EXPECT_THROW(m.lock_exclusive_on_record(&b, R2, TAB), TransactionAbortException);
        EXPECT_EQ(
            conflicts(m, &b, [](LockManager& m, Transaction* t) { return m.lock_exclusive_on_record(t, R3, TAB); }),
            !has_writer);
    }
}

TEST(LockManagerTest, InheritGap) {
    LockManager m;
    Transaction a(1), b(2);
    m.lock_shared_on_range(&a, {{LockDataType::GAP, IX, R1}}, TAB);
    m.inherit_gap(R1, R3, IX);
    EXPECT_THROW(m.check_insert_into_gap(&b, R3, IX), TransactionAbortException);
    EXPECT_THROW(m.check_insert_into_gap(&b, R1, IX), TransactionAbortException);
    // 继承得到的锁也会随事务结束而释放
    m.unlock_all(&a);
    EXPECT_NO_THROW(m.check_insert_into_gap(&b, R3, IX));
    EXPECT_NO_THROW(m.check_insert_into_gap(&b, R1, IX));
}

// 多个线程用排他锁保护计数器，no-wait失败时重试
TEST(LockManagerTest, MutualExclusion) {
    LockManager m;
    int counter = 0;
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; t++) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 2000; i++) {
                Transaction txn(t * 10000 + i);
                while (!m.try_lock_exclusive_on_record(&txn, R1, TAB)) {
                    std::this_thread::yield();
                }
                counter++;
                m.unlock_all(&txn);
            }
        });
    }
    for (auto& thread : threads) thread.join();
    EXPECT_EQ(counter, 16000);
}
