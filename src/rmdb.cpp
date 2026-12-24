/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <list>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <thread>

#include "execution/execution_manager.h"
#include "transaction/transaction_manager.h"

static constexpr int DEFAULT_PORT = 8765;
static constexpr int LISTEN_BACKLOG = 8;
// 单条请求的最大长度，超过时断开连接，避免不完整的请求无限占用内存
static constexpr size_t MAX_REQUEST_LENGTH = 1 << 20;
// DDL等待其他语句完成的最长时间。等待期间新的语句也需要排队，因此不能无限等待一条很慢的查询
static constexpr std::chrono::seconds DDL_WAIT_TIMEOUT{3};
// 关闭服务端时，等待各个连接发送完响应的最长时间
static constexpr std::chrono::seconds SHUTDOWN_TIMEOUT{3};

// 全局的管理器对象
static DiskManager disk_manager;
static BufferPoolManager buffer_pool_manager(BUFFER_POOL_SIZE, &disk_manager);
static RmManager rm_manager(&disk_manager, &buffer_pool_manager);
static IxManager ix_manager(&disk_manager, &buffer_pool_manager);
static SmManager sm_manager(&disk_manager, &buffer_pool_manager, &rm_manager, &ix_manager);
static LockManager lock_manager;
static TransactionManager txn_manager(&lock_manager, &sm_manager);

// 保护数据库的元数据以及打开的文件：DDL语句独占，其他语句共享。只在单条语句执行期间持有
static std::shared_mutex schema_latch;
// 申请schema_latch之前先排队。shared_mutex可能一直优先满足读者，使DDL在持续有查询时无法执行
static std::mutex schema_queue;

/* 一个客户端连接 */
struct Connection {
    int fd;
    std::thread worker;
    std::atomic<bool> finished{false};

    explicit Connection(int fd_) : fd(fd_) {}
};

/* 一个连接的事务状态 */
struct Session {
    std::unique_ptr<Transaction> txn;  // 正在执行的事务，没有事务时为空
    bool aborted = false;              // 显式事务已经因为锁冲突回滚，但客户端还没有结束它
};

bool is_ddl(const Statement& stmt) {
    return std::holds_alternative<CreateTable>(stmt) || std::holds_alternative<DropTable>(stmt) ||
           std::holds_alternative<CreateIndex>(stmt) || std::holds_alternative<DropIndex>(stmt);
}

/**
 * @description: 将执行失败的语句的信息返回给客户端，并写入output.txt文件
 * @param {string&} message 返回给客户端的信息
 * @param {string&} record 写入output.txt的内容
 */
void report_failure(const std::string& message, const std::string& record, Context* context) {
    context->result_ = message;  // 覆盖已经写入的部分结果
    std::ofstream("output.txt", std::ios::app) << record;
}

/**
 * @description: 执行一条SQL语句
 * @param {string&} sql SQL语句
 * @param {Session&} session 当前连接的事务状态
 * @param {int} client_fd 客户端的socket
 * @return {string} 返回给客户端的结果
 */
std::string execute_sql(const std::string& sql, Session& session, int client_fd) {
    Context context(&lock_manager, &txn_manager, nullptr);
    context.client_fd_ = client_fd;

    Statement stmt;
    try {
        stmt = parse_sql(sql);
    } catch (RMDBError& e) {
        report_failure("Error: " + std::string(e.what()) + "\n", "failure\n", &context);
        return std::move(context.result_);
    }

    if (session.aborted) {
        // 拒绝事务中剩余的语句，否则它们会各自作为单条语句的事务提交
        if (std::holds_alternative<TxnCommit>(stmt) || std::holds_alternative<TxnAbort>(stmt)) {
            session.aborted = false;
        } else {
            report_failure("abort\n", "abort\n", &context);
        }
        return std::move(context.result_);
    }

    std::unique_lock exclusive_latch(schema_latch, std::defer_lock);
    std::shared_lock shared_latch(schema_latch, std::defer_lock);
    {
        std::scoped_lock queue{schema_queue};
        if (is_ddl(stmt)) {
            const auto deadline = std::chrono::steady_clock::now() + DDL_WAIT_TIMEOUT;
            while (!exclusive_latch.try_lock()) {
                if (std::chrono::steady_clock::now() > deadline) {
                    report_failure("Error: Other statements are still running, please retry later\n", "failure\n",
                                   &context);
                    return std::move(context.result_);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        } else {
            shared_latch.lock();
        }
    }

    if (session.txn == nullptr) {
        session.txn = txn_manager.begin();
    }
    context.txn_ = session.txn.get();
    const size_t savepoint = context.txn_->get_write_set().size();
    try {
        execute_statement(&sm_manager, stmt, &context);
        // 单条语句是一个完整的事务，执行完成后自动提交
        if (!context.txn_->get_txn_mode() && !context.txn_->is_finished()) {
            txn_manager.commit(context.txn_);
        }
    } catch (TransactionAbortException& e) {
        std::cout << "Transaction " + std::to_string(context.txn_->get_transaction_id()) + ": " + e.what() + "\n";
        session.aborted = context.txn_->get_txn_mode();
        txn_manager.abort(context.txn_);
        report_failure("abort\n", "abort\n", &context);
    } catch (std::exception& e) {  // 除了RMDBError，还包括内存不足等标准库的异常
        // 语句执行失败，需要撤销它已经完成的修改。显式事务可以继续执行后续语句，单条语句的事务直接回滚
        if (context.txn_->get_txn_mode()) {
            txn_manager.rollback_to(context.txn_, savepoint);
        } else {
            txn_manager.abort(context.txn_);
        }
        report_failure("Error: " + std::string(e.what()) + "\n", "failure\n", &context);
    }
    if (context.txn_->is_finished()) {
        session.txn.reset();
    }
    return std::move(context.result_);
}

/**
 * @description: 从客户端读取一条请求。请求以'\0'结尾，一次read可能只读到请求的一部分，也可能读到多条请求
 * @param {string*} pending 已经读取但尚未处理的数据
 * @return 连接关闭、出错或者请求过长时返回空
 */
std::optional<std::string> read_request(int fd, std::string* pending) {
    char buf[8192];
    size_t scanned = 0;
    while (true) {
        const size_t end = pending->find('\0', scanned);
        if (end != std::string::npos) {
            std::string request = pending->substr(0, end);
            pending->erase(0, end + 1);
            return request;
        }
        scanned = pending->size();
        if (scanned > MAX_REQUEST_LENGTH) {
            std::cout << "Request is too long" << std::endl;
            return std::nullopt;
        }
        const ssize_t bytes = read(fd, buf, sizeof(buf));
        if (bytes == -1 && errno == EINTR) {
            continue;
        }
        if (bytes <= 0) {
            std::cout << (bytes == 0 ? "Maybe the client has closed" : "Client read error!") << std::endl;
            return std::nullopt;
        }
        pending->append(buf, bytes);
    }
}

/**
 * @description: 发送完整的响应，MSG_NOSIGNAL使得客户端断开时返回错误，而不是用SIGPIPE终止整个服务端
 */
bool send_response(int fd, const char* data, size_t len) {
    while (len > 0) {
        const ssize_t bytes = send(fd, data, len, MSG_NOSIGNAL);
        if (bytes == -1) {
            if (errno == EINTR) continue;
            return false;
        }
        data += bytes;
        len -= bytes;
    }
    return true;
}

void client_handler(Connection* connection) {
    const int fd = connection->fd;
    Session session;
    std::string pending;

    std::cout << "establish client connection, sockfd: " + std::to_string(fd) + "\n";

    while (auto request = read_request(fd, &pending)) {
        if (*request == "exit") {
            std::cout << "Client exit." << std::endl;
            break;
        }
        std::cout << "Read from client " + std::to_string(fd) + ": " + *request + "\n";

        const std::string response = execute_sql(*request, session, fd);
        if (!send_response(fd, response.c_str(), response.size() + 1)) {  // 以'\0'结尾
            break;
        }
    }

    // 客户端在事务中途断开连接，回滚事务并释放锁
    if (session.txn != nullptr) {
        std::shared_lock latch{schema_latch};
        txn_manager.abort(session.txn.get());
    }
    std::cout << "Terminating current client_connection..." << std::endl;
    connection->finished = true;  // socket由主线程在回收线程之后关闭，避免fd被提前复用
}

/* 回收已经结束的连接 */
void reap_connections(std::list<Connection>* connections) {
    for (auto it = connections->begin(); it != connections->end();) {
        if (it->finished) {
            it->worker.join();
            close(it->fd);
            it = connections->erase(it);
        } else {
            ++it;
        }
    }
}

/**
 * @description: 启动服务端，直到收到SIGINT或SIGTERM信号
 * @param {int} port 监听的端口
 * @param {int} signal_fd 用于接收信号的文件描述符
 */
void start_server(int port, int signal_fd) {
    // 初始化连接
    int sockfd_server = socket(AF_INET, SOCK_STREAM, 0);  // ipv4,TCP
    if (sockfd_server == -1) {
        throw UnixError();
    }
    int val = 1;
    setsockopt(sockfd_server, SOL_SOCKET, SO_REUSEADDR, &val, sizeof(val));

    struct sockaddr_in s_addr_in{};
    s_addr_in.sin_family = AF_INET;
    s_addr_in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // 没有身份验证，因此只接受本机的连接
    s_addr_in.sin_port = htons(port);
    if (bind(sockfd_server, (struct sockaddr*)(&s_addr_in), sizeof(s_addr_in)) == -1) {
        throw UnixError();  // 端口已被占用等
    }
    if (listen(sockfd_server, LISTEN_BACKLOG) == -1) {
        throw UnixError();
    }

    std::list<Connection> connections;
    struct pollfd poll_fds[] = {{sockfd_server, POLLIN, 0}, {signal_fd, POLLIN, 0}};
    socklen_t addr_len = sizeof(s_addr_in);
    getsockname(sockfd_server, (struct sockaddr*)(&s_addr_in), &addr_len);  // 端口为0时由操作系统分配
    std::cout << "Listening on port " << ntohs(s_addr_in.sin_port) << std::endl;
    while (true) {
        // 等待新的连接或信号，同时每秒回收一次已经结束的连接，及时释放它们占用的文件描述符
        if (poll(poll_fds, 2, 1000) == -1) {
            if (errno == EINTR) continue;
            break;
        }
        reap_connections(&connections);
        if (poll_fds[1].revents != 0) {
            std::cout << "The Server receive Ctrl+C, will be closed\n";
            break;
        }
        if (poll_fds[0].revents == 0) {
            continue;
        }

        int sockfd = accept(sockfd_server, nullptr, nullptr);
        if (sockfd == -1) {
            // 通常是文件描述符用尽，等待其他连接关闭。监听的socket始终可读，不等待会使循环空转
            std::cout << "Accept error!" << std::endl;
            poll(&poll_fds[1], 1, 100);
            continue;
        }
        // 和客户端建立连接，并开启一个线程负责处理客户端请求
        Connection& connection = connections.emplace_back(sockfd);
        connection.worker = std::thread(client_handler, &connection);
    }

    // 关闭所有连接的读取端，等待正在执行的语句完成或中止，未提交的事务由各个线程回滚
    std::cout << "Try to close all client-connection.\n";
    close(sockfd_server);
    for (auto& connection : connections) {
        shutdown(connection.fd, SHUT_RD);
    }
    // 客户端不接收结果时，发送响应的线程会一直阻塞，超时后断开这些连接
    const auto deadline = std::chrono::steady_clock::now() + SHUTDOWN_TIMEOUT;
    for (auto& connection : connections) {
        while (!connection.finished && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!connection.finished) {
            shutdown(connection.fd, SHUT_RDWR);
        }
    }
    for (auto& connection : connections) {
        connection.worker.join();
        close(connection.fd);
    }
}

int main(int argc, char** argv) {
    const int port = argc == 3 ? atoi(argv[2]) : DEFAULT_PORT;
    if (argc < 2 || argc > 3 || port < 0 || port > 65535) {
        // 需要指定数据库名称，端口可以省略
        std::cerr << "Usage: " << argv[0] << " <database> [port]" << std::endl;
        exit(1);
    }

    // 屏蔽信号并改为从signal_fd中读取，使得关闭过程在主线程的正常控制流中执行。之后创建的线程会继承该屏蔽字
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    int signal_fd = signalfd(-1, &signals, SFD_CLOEXEC);

    try {
        std::cout << "\n"
                     "  _____  __  __ _____  ____  \n"
                     " |  __ \\|  \\/  |  __ \\|  _ \\ \n"
                     " | |__) | \\  / | |  | | |_) |\n"
                     " |  _  /| |\\/| | |  | |  _ < \n"
                     " | | \\ \\| |  | | |__| | |_) |\n"
                     " |_|  \\_\\_|  |_|_____/|____/ \n"
                     "\n"
                     "Welcome to RMDB!\n"
                     "Type 'help;' for help.\n"
                     "\n";
        // Database name is passed by args
        std::string db_name = argv[1];
        if (!disk_manager.is_dir(db_name)) {
            // Database not found, create a new one
            sm_manager.create_db(db_name);
        }
        // Open database
        sm_manager.open_db(db_name);

        // 开启服务端，开始接受客户端连接
        start_server(port, signal_fd);

        sm_manager.close_db();
        std::cout << "DB has been closed.\n";
        std::cout << "Server shuts down." << std::endl;
    } catch (RMDBError& e) {
        std::cerr << "Error: " << e.what() << std::endl;
        exit(1);
    }
    return 0;
}
