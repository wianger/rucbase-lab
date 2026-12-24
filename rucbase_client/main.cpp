#include <netdb.h>
#include <readline/history.h>
#include <readline/readline.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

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

/**
 * 从input中取出所有以分号结束的语句，未结束的部分留在input中。字符串和注释中的分号不是语句的结尾，规则与lex.l一致。
 * 只有空白和注释的语句会被忽略
 */
std::vector<std::string> take_statements(std::string* input) {
    std::vector<std::string> statements;
    const std::string& s = *input;
    size_t begin = 0;
    bool has_content = false, unclosed = false;
    for (size_t i = 0; i < s.size(); i++) {
        const bool line_comment = s.compare(i, 2, "--") == 0, block_comment = s.compare(i, 2, "/*") == 0;
        if (s[i] == ';') {
            if (has_content) statements.push_back(s.substr(begin, i + 1 - begin));
            begin = i + 1;
            has_content = false;
        } else if (line_comment || block_comment || s[i] == '\'') {
            const char* terminator = line_comment ? "\n" : block_comment ? "*/" : "'";
            const size_t end = s.find(terminator, i + (s[i] == '\'' ? 1 : 2));
            has_content |= s[i] == '\'';
            if (end == std::string::npos) {
                unclosed = !line_comment;
                break;
            }
            i = end + strlen(terminator) - 1;
        } else if (!isspace(static_cast<unsigned char>(s[i]))) {
            has_content = true;
        }
    }
    *input = has_content || unclosed ? s.substr(begin) : "";
    return statements;
}

/* 语句是否只有一个单词word，不区分大小写，忽略首尾的空白和分号 */
bool is_word(const std::string& statement, const char* word) {
    const size_t begin = statement.find_first_not_of(" \t\r\n");
    const size_t end = statement.find_last_not_of(" \t\r\n;");
    return begin != std::string::npos && end != std::string::npos && begin <= end &&
           strcasecmp(statement.substr(begin, end + 1 - begin).c_str(), word) == 0;
}

/* 读取一行输入，到达末尾时返回false。只在终端中使用readline：它会按语言环境解释输入，可能改变管道中的非ASCII字符 */
bool read_line(const char* prompt, std::string* line) {
    if (!isatty(STDIN_FILENO)) {
        return static_cast<bool>(std::getline(std::cin, *line));
    }
    char* text = readline(prompt);
    if (text == nullptr) return false;
    if (*text != '\0') add_history(text);
    *line = text;
    free(text);
    return true;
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
    std::string input;  // 尚未结束的语句，可以跨越多行
    bool finished = false;
    while (!finished) {
        std::string line;
        if (!read_line(input.empty() ? "Rucbase> " : "      -> ", &line)) break;
        input += line;
        if (is_word(input, "exit") || is_word(input, "quit") || is_word(input, "help")) {
            input += ';';  // 这几个命令可以省略分号
        }
        input += '\n';
        for (auto& statement : take_statements(&input)) {
            if (is_word(statement, "exit") || is_word(statement, "quit")) {
                finished = true;
                break;
            }
            if (!execute(fd, statement)) {
                close(fd);
                return 1;
            }
        }
    }
    close(fd);
    printf("Bye.\n");
    return 0;
}
