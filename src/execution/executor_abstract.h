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
#include <vector>

#include "common/common.h"
#include "common/context.h"
#include "index/ix.h"
#include "record/rm.h"
#include "system/sm.h"

/* 火山模型的算子。产生元组的算子实现beginTuple/nextTuple/is_end/Next，修改数据的算子只实现Next */
class AbstractExecutor {
   public:
    virtual ~AbstractExecutor() = default;

    virtual size_t tupleLen() const { return 0; }

    virtual const std::vector<ColMeta>& cols() const { throw InternalError("Executor has no output columns"); }

    virtual void beginTuple() {}

    virtual void nextTuple() {}

    virtual bool is_end() const { return true; }

    /* 当前元组在表中的位置，只有扫描算子支持 */
    virtual Rid rid() const { throw InternalError("Executor has no rid"); }

    virtual std::unique_ptr<RmRecord> Next() = 0;
};

inline const ColMeta& find_col(const std::vector<ColMeta>& cols, const TabCol& target) {
    for (auto& col : cols) {
        if (col.tab_name == target.tab_name && col.name == target.col_name) return col;
    }
    throw ColumnNotFoundError(target.tab_name + '.' + target.col_name);
}

/* 取出扫描得到的全部位置。必须在修改之前完成，否则更新后的记录可能被再次扫描到 */
inline std::vector<Rid> collect_rids(AbstractExecutor& scan) {
    std::vector<Rid> rids;
    for (scan.beginTuple(); !scan.is_end(); scan.nextTuple()) {
        rids.push_back(scan.rid());
    }
    return rids;
}
