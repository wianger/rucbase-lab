#include <netdb.h>
#include <readline/history.h>
#include <readline/readline.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

/* 连接服务端，失败时返回-1 */
int connect_server(const char* host, const char* port) {
    addrinfo hints{}, *addresses = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (int err = getaddrinfo(host, port, &hints, &addresses); err != 0) {
        fprintf(stderr, "Invalid address %s:%s: %s\n", host, port, gai_strerror(err));
        return -1;
    }
    int fd = socket(addresses->ai_family, addresses->ai_socktype, addresses->ai_protocol);
    if (fd >= 0 && connect(fd, addresses->ai_addr, addresses->ai_addrlen) < 0) {
        close(fd);
        fd = -1;
    }
    if (fd < 0) {
        fprintf(stderr, "Failed to connect to %s:%s: %s\n", host, port, strerror(errno));
    }
    freeaddrinfo(addresses);
    return fd;
}

/* 发送一条以'\0'结尾的请求，并打印以'\0'结尾的响应。TCP可能把一条响应拆分为多个片段，因此需要循环读取 */
bool execute(int fd, const std::string& sql) {
    if (send(fd, sql.c_str(), sql.size() + 1, MSG_NOSIGNAL) < 0) {
        fprintf(stderr, "Connection was broken: %s\n", strerror(errno));
        return false;
    }
    char buf[8192];
    while (true) {
        ssize_t len = recv(fd, buf, sizeof(buf), 0);
        if (len < 0 && errno == EINTR) continue;
        if (len <= 0) {
            fprintf(stderr, "Connection was broken: %s\n", len == 0 ? "closed by the server" : strerror(errno));
            return false;
        }
        const bool finished = buf[len - 1] == '\0';
        fwrite(buf, 1, finished ? len - 1 : len, stdout);
        if (finished) return true;
    }
}

int main(int argc, char* argv[]) {
    const char *host = "127.0.0.1", *port = "8765";
    for (int opt; (opt = getopt(argc, argv, "h:p:")) != -1;) {
        if (opt == 'h') {
            host = optarg;
        } else if (opt == 'p') {
            port = optarg;
        } else {
            fprintf(stderr, "Usage: %s [-h host] [-p port]\n", argv[0]);
            return 1;
        }
    }
    int fd = connect_server(host, port);
    if (fd < 0) {
        return 1;
    }
    std::string command;  // 语句可以跨越多行，以分号结束
    while (char* line = readline(command.empty() ? "Rucbase> " : "      -> ")) {
        command += line;
        free(line);
        const size_t last = command.find_last_not_of(" \t\n");
        if (last == std::string::npos) {
            command.clear();
            continue;
        }
        if (command == "exit" || command == "exit;") break;
        if (command[last] != ';') {
            command += '\n';
            continue;
        }
        add_history(command.c_str());
        if (!execute(fd, command)) {
            close(fd);
            return 1;
        }
        command.clear();
    }
    close(fd);
    printf("Bye.\n");
    return 0;
}
