/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "execution_manager.h"

#include <fstream>

#include "analyze/analyze.h"
#include "optimizer/planner.h"
#include "record_printer.h"
#include "transaction/transaction_manager.h"

namespace {

const char* const HELP_INFO =
    "Supported SQL syntax:\n"
    "  command ;\n"
    "command:\n"
    "  HELP\n"
    "  SHOW TABLES\n"
    "  DESC table_name\n"
    "  CREATE TABLE table_name (column_name type [, column_name type ...])\n"
    "  DROP TABLE table_name\n"
    "  CREATE INDEX table_name (column_name [, column_name ...])\n"
    "  DROP INDEX table_name (column_name [, column_name ...])\n"
    "  INSERT INTO table_name VALUES (value [, value ...])\n"
    "  DELETE FROM table_name [WHERE where_clause]\n"
    "  UPDATE table_name SET column_name = value [, column_name = value ...] [WHERE where_clause]\n"
    "  SELECT selector FROM table_name [, table_name ...] [WHERE where_clause] [ORDER BY column [ASC | DESC]]\n"
    "  {BEGIN | COMMIT | ABORT | ROLLBACK}\n"
    "type:\n"
    "  {INT | FLOAT | CHAR(n)}\n"
    "where_clause:\n"
    "  condition [AND condition ...]\n"
    "condition:\n"
    "  column op {column | value}\n"
    "column:\n"
    "  [table_name.]column_name\n"
    "op:\n"
    "  {= | <> | != | < | > | <= | >=}\n"
    "selector:\n"
    "  {* | column [, column ...]}\n";

std::string to_string(const char* data, const ColMeta& col) {
    switch (col.type) {
        case TYPE_INT:
            return std::to_string(ix_load<int>(data));
        case TYPE_FLOAT:
            return std::to_string(ix_load<float>(data));
        default:
            return std::string(data, strnlen(data, col.len));
    }
}

void print_result(AbstractExecutor& plan, Context* context) {
    std::vector<std::string> row;
    for (auto& col : plan.cols()) {
        row.push_back(col.name);
    }
    RecordPrinter printer(row.size(), context);
    printer.print_header(row);
    // 先写入内存，语句执行成功后再一次性追加到文件：执行过程中事务可能因锁冲突回滚
    std::string output = output_line(row);
    size_t num_rec = 0;
    for (plan.beginTuple(); !plan.is_end(); plan.nextTuple()) {
        auto tuple = plan.Next();
        for (size_t i = 0; i < row.size(); i++) {
            row[i] = to_string(tuple->data + plan.cols()[i].offset, plan.cols()[i]);
        }
        printer.print_record(row);
        output += output_line(row);
        num_rec++;
        Context::check_memory(context->result_.size());
    }
    std::ofstream("output.txt", std::ios::app) << output;
    printer.print_separator();
    printer.print_record_count(num_rec);
}

struct StatementExecutor {
    SmManager* sm;
    Context* context;

    void operator()(std::monostate) {}

    void operator()(Help&) { context->result_ = HELP_INFO; }

    void operator()(ShowTables&) { sm->show_tables(context); }

    void operator()(DescTable& stmt) { sm->desc_table(stmt.tab_name, context); }

    void operator()(TxnBegin&) { context->txn_->set_txn_mode(true); }

    void operator()(TxnCommit&) { context->txn_mgr_->commit(context->txn_); }

    void operator()(TxnAbort&) { context->txn_mgr_->abort(context->txn_); }

    void operator()(CreateTable& stmt) { sm->create_table(stmt.tab_name, stmt.cols, context); }

    void operator()(DropTable& stmt) { sm->drop_table(stmt.tab_name, context); }

    void operator()(CreateIndex& stmt) { sm->create_index(stmt.tab_name, stmt.col_names, context); }

    void operator()(DropIndex& stmt) { sm->drop_index(stmt.tab_name, stmt.col_names, context); }

    void operator()(SelectStmt& stmt) {
        analyze(sm->db_, stmt);
        print_result(*make_plan(sm, stmt, context), context);
    }

    /* insert、delete、update */
    template <typename DmlStmt>
    void operator()(DmlStmt& stmt) {
        analyze(sm->db_, stmt);
        make_plan(sm, stmt, context)->Next();
    }
};

}  // namespace

void execute_statement(SmManager* sm, Statement& stmt, Context* context) {
    std::visit(StatementExecutor{sm, context}, stmt);
}
