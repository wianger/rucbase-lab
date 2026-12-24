/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "transaction_manager.h"

#include <iostream>

/**
 * @description: 提交事务。写操作在执行时已经直接作用于缓冲池中的页面，只需要丢弃回滚信息并释放锁
 */
void TransactionManager::commit(Transaction* txn) {
    txn->get_write_set().clear();
    lock_manager_->unlock_all(txn);
    txn->set_finished();
}

/**
 * @description: 回滚事务。必须在撤销完成之后才能释放锁，否则其他事务会读到未恢复的数据
 */
void TransactionManager::abort(Transaction* txn) {
    rollback_to(txn, 0);
    lock_manager_->unlock_all(txn);
    txn->set_finished();
}

/**
 * @description: 撤销事务在保存点之后的所有写操作，不释放锁。
 *              用于事务回滚（savepoint为0），以及单条语句执行失败时保证语句的原子性
 * @param {size_t} savepoint 保存点，即需要保留的写操作个数
 */
void TransactionManager::rollback_to(Transaction* txn, size_t savepoint) {
    Context context(lock_manager_, this, txn);
    auto& write_set = txn->get_write_set();
    while (write_set.size() > savepoint) {
        try {
            undo_write(write_set.back(), &context);
        } catch (std::exception& e) {
            // 通常是磁盘读写错误。继续撤销其余的写操作并释放锁，不影响其他连接
            std::cerr << "Failed to roll back a write: " + std::string(e.what()) + "\n";
            sm_manager_->report_incomplete_rollback();
        }
        write_set.pop_back();
    }
}

/**
 * @description: 撤销一个写操作。写操作可能只执行了一部分（记录已经修改，但某个索引更新失败），
 *              因此索引的撤销操作是幂等的：只删除确实指向该记录的索引项，只插入不存在的索引项
 */
void TransactionManager::undo_write(WriteRecord& write_record, Context* context) {
    auto& [type, tab_name, rid, old_record] = write_record;
    RmFileHandle* fh = sm_manager_->fhs_.at(tab_name).get();
    // 事务仍然持有rid上的排他锁，因此不需要再次加锁（context传入nullptr）
    if (type == WType::DELETE_TUPLE) {
        // 必须恢复到原位置：其他索引项、write_set以及锁都通过rid引用该记录
        fh->insert_record(rid, old_record.data());
    } else {
        const bool is_update = type == WType::UPDATE_TUPLE;
        auto record = fh->get_record(rid, nullptr);
        sm_manager_->undo_index_insert(tab_name, record->data, rid, context, is_update ? old_record.data() : nullptr);
        if (!is_update) {
            fh->delete_record(rid, nullptr);
            return;
        }
        fh->update_record(rid, old_record.data(), nullptr);
    }
    sm_manager_->undo_index_delete(tab_name, old_record.data(), rid, context);
}
