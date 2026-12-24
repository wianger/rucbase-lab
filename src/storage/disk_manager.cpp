/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "storage/disk_manager.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cassert>
#include <filesystem>

/**
 * @description: 将数据写入文件的指定磁盘页面中
 * @param {int} fd 磁盘文件的文件句柄
 * @param {page_id_t} page_no 写入目标页面的page_id
 * @param {char} *offset 要写入磁盘的数据
 * @param {int} num_bytes 要写入磁盘的数据大小
 */
void DiskManager::write_page(int fd, page_id_t page_no, const char* offset, int num_bytes) {
    // pwrite自带偏移量，不修改共享的文件指针，因此多个线程可以并发读写同一个文件
    const off_t base = static_cast<off_t>(page_no) * PAGE_SIZE;
    int done = 0;
    while (done < num_bytes) {
        ssize_t n = pwrite(fd, offset + done, num_bytes - done, base + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw InternalError("DiskManager::write_page Error");
        done += n;
    }
}

/**
 * @description: 读取文件中指定编号的页面中的部分数据到内存中
 * @param {int} fd 磁盘文件的文件句柄
 * @param {page_id_t} page_no 指定的页面编号
 * @param {char} *offset 读取的内容写入到offset中
 * @param {int} num_bytes 读取的数据量大小
 */
void DiskManager::read_page(int fd, page_id_t page_no, char* offset, int num_bytes) {
    const off_t base = static_cast<off_t>(page_no) * PAGE_SIZE;
    int done = 0;
    while (done < num_bytes) {
        ssize_t n = pread(fd, offset + done, num_bytes - done, base + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw InternalError("DiskManager::read_page Error");  // n == 0: 超出文件末尾
        done += n;
    }
}

/**
 * @description: 分配一个新的页号
 * @return {page_id_t} 分配的新页号
 * @param {int} fd 指定文件的文件句柄
 */
page_id_t DiskManager::allocate_page(int fd) {
    // 简单的自增分配策略，指定文件的页面编号加1
    assert(fd >= 0 && fd < MAX_FD);
    return fd2pageno_[fd]++;
}

bool DiskManager::is_dir(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

void DiskManager::create_dir(const std::string& path) {
    // 直接使用系统调用而非system("mkdir ...")：避免shell注入，并且能够得到真实的错误码
    if (mkdir(path.c_str(), 0755) < 0) {
        throw UnixError();
    }
}

void DiskManager::destroy_dir(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    if (ec) {
        throw InternalError("DiskManager::destroy_dir Error: " + ec.message());
    }
}

/**
 * @description: 判断指定路径文件是否存在
 * @return {bool} 若指定路径文件存在则返回true
 * @param {string} &path 指定路径文件
 */
bool DiskManager::is_file(const std::string& path) {
    // 用struct stat获取文件信息
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

/**
 * @description: 用于创建指定路径文件
 * @return {*}
 * @param {string} &path
 */
void DiskManager::create_file(const std::string& path) {
    // O_EXCL保证"检查是否存在"与"创建"是一个原子操作
    int fd = open(path.c_str(), O_CREAT | O_EXCL | O_RDWR, 0644);
    if (fd < 0) {
        if (errno == EEXIST) throw FileExistsError(path);
        throw UnixError();
    }
    close(fd);
}

/**
 * @description: 删除指定路径的文件
 * @param {string} &path 文件所在路径
 */
void DiskManager::destroy_file(const std::string& path) {
    std::scoped_lock lock{latch_};
    if (path2fd_.count(path)) {
        throw FileNotClosedError(path);
    }
    if (unlink(path.c_str()) < 0) {
        if (errno == ENOENT) throw FileNotFoundError(path);
        throw UnixError();
    }
}

/**
 * @description: 打开指定路径文件
 * @return {int} 返回打开的文件的文件句柄
 * @param {string} &path 文件所在路径
 */
int DiskManager::open_file(const std::string& path) {
    std::scoped_lock lock{latch_};
    if (path2fd_.count(path)) {
        throw FileNotClosedError(path);
    }
    int fd = open(path.c_str(), O_RDWR);
    if (fd < 0) {
        if (errno == ENOENT) throw FileNotFoundError(path);
        throw UnixError();
    }
    if (fd >= MAX_FD) {  // fd2pageno_的容量有限
        close(fd);
        throw InternalError("DiskManager::open_file Error: too many open files");
    }
    path2fd_[path] = fd;
    fd2path_[fd] = path;
    return fd;
}

/**
 * @description:用于关闭指定路径文件
 * @param {int} fd 打开的文件的文件句柄
 */
void DiskManager::close_file(int fd) {
    std::scoped_lock lock{latch_};
    auto it = fd2path_.find(fd);
    if (it == fd2path_.end()) {
        throw FileNotOpenError(fd);
    }
    path2fd_.erase(it->second);
    fd2path_.erase(it);
    fd2pageno_[fd] = 0;  // fd会被操作系统复用，不能把页面计数遗留给下一个文件
    if (close(fd) < 0) {
        throw UnixError();
    }
}

/**
 * @description: 根据文件句柄获得文件名
 * @return {string} 文件句柄对应文件的文件名
 * @param {int} fd 文件句柄
 */
std::string DiskManager::get_file_name(int fd) {
    std::scoped_lock lock{latch_};
    auto it = fd2path_.find(fd);
    if (it == fd2path_.end()) {
        throw FileNotOpenError(fd);
    }
    return it->second;
}

void DiskManager::check_file_size(int fd, int num_pages) {
    struct stat st;
    if (fstat(fd, &st) < 0) {
        throw UnixError();
    }
    // 第0页是文件头，可能不足一个页面，读取文件头时已经检查
    if (num_pages > 1 && st.st_size < static_cast<off_t>(num_pages) * PAGE_SIZE) {
        throw InternalError("File is corrupted: " + get_file_name(fd));
    }
}

void DiskManager::mark_unclean() {
    if (unclean_) {
        return;
    }
    const int fd = open(UNCLEAN_MARKER, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0) {
        throw UnixError();
    }
    close(fd);
    unclean_ = true;
}

void DiskManager::clear_unclean() {
    if (unlink(UNCLEAN_MARKER) < 0 && errno != ENOENT) {
        throw UnixError();
    }
    unclean_ = false;
}
