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

#include <cerrno>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

/* 可以恢复的错误：语句执行失败，错误信息返回给客户端 */
class RMDBError : public std::exception {
   public:
    explicit RMDBError(const std::string& msg) : msg_(msg) {}

    const char* what() const noexcept override { return msg_.c_str(); }

   private:
    std::string msg_;
};

struct InternalError : RMDBError {
    using RMDBError::RMDBError;
};

struct SyntaxError : RMDBError {
    explicit SyntaxError(const std::string& msg) : RMDBError("syntax error, " + msg) {}
};

// 文件
struct UnixError : RMDBError {
    UnixError() : RMDBError(strerror(errno)) {}
};

struct FileNotOpenError : RMDBError {
    explicit FileNotOpenError(int fd) : RMDBError("Invalid file descriptor: " + std::to_string(fd)) {}
};

struct FileNotClosedError : RMDBError {
    explicit FileNotClosedError(const std::string& filename) : RMDBError("File is opened: " + filename) {}
};

struct FileExistsError : RMDBError {
    explicit FileExistsError(const std::string& filename) : RMDBError("File already exists: " + filename) {}
};

struct FileNotFoundError : RMDBError {
    explicit FileNotFoundError(const std::string& filename) : RMDBError("File not found: " + filename) {}
};

// 记录与索引
struct RecordNotFoundError : RMDBError {
    RecordNotFoundError(int page_no, int slot_no)
        : RMDBError("Record not found: (" + std::to_string(page_no) + "," + std::to_string(slot_no) + ")") {}
};

struct PageNotExistError : RMDBError {
    PageNotExistError(const std::string& table_name, int page_no)
        : RMDBError("Page " + std::to_string(page_no) + " in table " + table_name + " not exists") {}
};

struct InvalidRecordSizeError : RMDBError {
    explicit InvalidRecordSizeError(int size) : RMDBError("Invalid record size: " + std::to_string(size)) {}
};

struct InvalidColLengthError : RMDBError {
    explicit InvalidColLengthError(int len) : RMDBError("Invalid column length: " + std::to_string(len)) {}
};

struct IndexEntryNotFoundError : RMDBError {
    IndexEntryNotFoundError() : RMDBError("Index entry not found") {}
};

struct DuplicateKeyError : RMDBError {
    explicit DuplicateKeyError(const std::string& index_name)
        : RMDBError("Duplicate key in unique index: " + index_name) {}
};

// 元数据
struct TableNotFoundError : RMDBError {
    explicit TableNotFoundError(const std::string& tab_name) : RMDBError("Table not found: " + tab_name) {}
};

struct TableExistsError : RMDBError {
    explicit TableExistsError(const std::string& tab_name) : RMDBError("Table already exists: " + tab_name) {}
};

struct ColumnNotFoundError : RMDBError {
    explicit ColumnNotFoundError(const std::string& col_name) : RMDBError("Column not found: " + col_name) {}
};

struct AmbiguousColumnError : RMDBError {
    explicit AmbiguousColumnError(const std::string& col_name) : RMDBError("Ambiguous column: " + col_name) {}
};

struct IndexNotFoundError : RMDBError {
    explicit IndexNotFoundError(const std::string& index_name) : RMDBError("Index not found: " + index_name) {}
};

struct IndexExistsError : RMDBError {
    explicit IndexExistsError(const std::string& index_name) : RMDBError("Index already exists: " + index_name) {}
};

// 语句
struct InvalidValueCountError : RMDBError {
    InvalidValueCountError() : RMDBError("Invalid value count") {}
};

struct StringOverflowError : RMDBError {
    StringOverflowError() : RMDBError("String is too long") {}
};

struct IncompatibleTypeError : RMDBError {
    IncompatibleTypeError(const std::string& lhs, const std::string& rhs)
        : RMDBError("Incompatible type error: lhs " + lhs + ", rhs " + rhs) {}
};
