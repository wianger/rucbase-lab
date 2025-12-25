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
#include "execution_defs.h"
#include "execution_manager.h"
#include "executor_abstract.h"
#include "index/ix.h"
#include "record/rm_defs.h"
#include "system/sm.h"

class InsertExecutor : public AbstractExecutor {
   private:
    TabMeta tab_;                // 表的元数据
    std::vector<Value> values_;  // 需要插入的数据
    RmFileHandle* fh_;           // 表的数据文件句柄
    std::string tab_name_;       // 表名称
    Rid rid_;                    // 插入的位置，由于系统默认插入时不指定位置，因此当前rid_在插入后才赋值
    SmManager* sm_manager_;

   public:
    InsertExecutor(SmManager* sm_manager, const std::string& tab_name, std::vector<Value> values, Context* context) {
        sm_manager_ = sm_manager;
        tab_ = sm_manager_->db_.get_table(tab_name);
        values_ = values;
        tab_name_ = tab_name;
        if (values.size() != tab_.cols.size()) throw InvalidValueCountError();
        fh_ = sm_manager_->fhs_.at(tab_name).get();
        context_ = context;
    };

    std::unique_ptr<RmRecord> Next() override {
        // 表级意向写锁
        if (context_ != nullptr && context_->txn_ != nullptr && context_->lock_mgr_ != nullptr) {
            context_->lock_mgr_->lock_IX_on_table(context_->txn_, fh_->GetFd());
        }

        // Make record buffer
        RmRecord rec(fh_->get_file_hdr().record_size);
        for (size_t i = 0; i < values_.size(); i++) {
            auto& col = tab_.cols[i];
            auto& val = values_[i];
            if (col.type != val.type) throw IncompatibleTypeError(coltype2str(col.type), coltype2str(val.type));
            if (val.raw == nullptr) val.init_raw(col.len);
            memcpy(rec.data + col.offset, val.raw->data, col.len);
        }

        // --- 间隙锁（next-key/gap lock）---
        // 在真正插入前，先对每个索引的“插入位置后继记录”加 X 锁，避免并发范围读产生幻读
        std::vector<std::pair<IxIndexHandle*, std::vector<char>>> index_keys;
        index_keys.reserve(tab_.indexes.size());
        for (auto& index : tab_.indexes) {
            auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols)).get();
            std::vector<char> key(index.col_tot_len);
            int off = 0;
            for (size_t j = 0; j < index.col_num; ++j) {
                memcpy(key.data() + off, rec.data + index.cols[j].offset, index.cols[j].len);
                off += index.cols[j].len;
            }
            // 锁住后继（或 supremum）
            if (context_ != nullptr && context_->txn_ != nullptr && context_->lock_mgr_ != nullptr) {
                Iid succ_iid = ih->lower_bound(key.data());
                Iid end = ih->leaf_end();
                Rid succ{RM_NO_PAGE, RM_NO_PAGE};
                if (succ_iid != end) {
                    IxScan succ_scan(ih, succ_iid, end, sm_manager_->get_bpm());
                    succ = succ_scan.rid();
                }
                context_->lock_mgr_->lock_exclusive_on_record(context_->txn_, succ, fh_->GetFd());
            }
            index_keys.emplace_back(ih, std::move(key));
        }

        // Insert into record file
        rid_ = fh_->insert_record(rec.data, context_);
        // 对新插入的记录加行级排他锁（严格 2PL，避免其他事务读到未提交插入）
        if (context_ != nullptr && context_->txn_ != nullptr && context_->lock_mgr_ != nullptr) {
            context_->lock_mgr_->lock_exclusive_on_record(context_->txn_, rid_, fh_->GetFd());
        }

        // 维护 write_set（用于 abort 回滚）
        if (context_ != nullptr && context_->txn_ != nullptr) {
            context_->txn_->append_write_record(new WriteRecord(WType::INSERT_TUPLE, tab_name_, rid_));
        }

        // Insert into index
        for (auto& p : index_keys) {
            p.first->insert_entry(p.second.data(), rid_, context_->txn_);
        }
        return nullptr;
    }
    Rid& rid() override { return rid_; }
};