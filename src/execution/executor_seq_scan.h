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

#include <cassert>

#include "execution_defs.h"
#include "execution_manager.h"
#include "executor_abstract.h"
#include "index/ix.h"
#include "record/rm_scan.h"
#include "system/sm.h"

class SeqScanExecutor : public AbstractExecutor {
   private:
    std::string tab_name_;              // 表的名称
    std::vector<Condition> conds_;      // scan的条件
    RmFileHandle* fh_;                  // 表的数据文件句柄
    std::vector<ColMeta> cols_;         // scan后生成的记录的字段
    size_t len_;                        // scan后生成的每条记录的长度
    std::vector<Condition> fed_conds_;  // 同conds_，两个字段相同

    Rid rid_;
    std::unique_ptr<RecScan> scan_;  // table_iterator

    SmManager* sm_manager_;

    /**
     * @brief 从当前位置开始检查，找到第一个满足谓词条件的元组
     */
    void checkCondition() {
        while (!scan_->is_end()) {
            Rid curr_rid = scan_->rid();
            std::unique_ptr<RmRecord> record = fh_->get_record(curr_rid, context_);
            bool satisfy = true;
            for (const auto& cond : fed_conds_) {
                if (!cond.eval_conds(record->data, cols_)) {
                    satisfy = false;
                    break;
                }
            }
            if (satisfy) {
                rid_ = curr_rid;
                return;
            }
            scan_->next();
        }
        rid_ = Rid{RM_NO_PAGE, RM_NO_PAGE};
    }

   public:
    SeqScanExecutor(SmManager* sm_manager, std::string tab_name, std::vector<Condition> conds, Context* context) {
        sm_manager_ = sm_manager;
        tab_name_ = std::move(tab_name);
        conds_ = std::move(conds);
        TabMeta& tab = sm_manager_->db_.get_table(tab_name_);
        fh_ = sm_manager_->fhs_.at(tab_name_).get();
        cols_ = tab.cols;
        len_ = cols_.back().offset + cols_.back().len;
        context_ = context;
        fed_conds_ = conds_;
    }

    std::string getType() override { return "SeqScan"; }

    size_t tupleLen() const override { return len_; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    bool is_end() const override { return scan_->is_end(); }

    ColMeta get_col_offset(const TabCol& target) override {
        assert(target.tab_name == tab_name_);
        return *get_col(cols_, target);
    }

    /**
     * @brief 构建表迭代器scan_,并开始迭代扫描,直到扫描到第一个满足谓词条件的元组停止,并赋值给rid_
     *
     */
    void beginTuple() override {
        // 表级意向读锁（多粒度锁）
        if (context_ != nullptr && context_->txn_ != nullptr && context_->lock_mgr_ != nullptr) {
            context_->lock_mgr_->lock_IS_on_table(context_->txn_, fh_->GetFd());
            // 若表上存在索引，为规避“插入到最大 key 之后”的幻读，需要额外锁住 supremum（用伪 RID 表示）
            const auto& tab = sm_manager_->db_.get_table(tab_name_);
            if (!tab.indexes.empty()) {
                context_->lock_mgr_->lock_shared_on_record(context_->txn_, Rid{RM_NO_PAGE, RM_NO_PAGE}, fh_->GetFd());
            }
        }
        scan_ = std::make_unique<RmScan>(fh_);
        checkCondition();
    }

    /**
     * @brief 从当前scan_指向的记录开始迭代扫描,直到扫描到第一个满足谓词条件的元组停止,并赋值给rid_
     *
     */
    void nextTuple() override {
        scan_->next();
        checkCondition();
    }

    /**
     * @brief 返回下一个满足扫描条件的记录
     *
     * @return std::unique_ptr<RmRecord>
     */
    std::unique_ptr<RmRecord> Next() override {
        if (is_end()) return nullptr;
        return fh_->get_record(rid_, context_);
    }

    Rid& rid() override { return rid_; }
};