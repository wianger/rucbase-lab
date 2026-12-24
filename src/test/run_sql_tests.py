#!/usr/bin/env python3
"""
使用已经编译好的程序，依次运行全部官方SQL测试用例（Lab3、Lab4以及附加实验）。

用例、标准答案、判定规则和分值与原来的官方脚本相同，区别在于：
  * 不删除和重新编译build目录
  * 轮询端口等待服务端就绪，而不是固定等待3秒
  * 只结束自己启动的服务端进程
  * 每个用例使用独立的端口和数据库，可以并行

用法：python3 src/test/run_sql_tests.py [--build build] [名称的一部分 ...]
"""
import argparse
import collections
import itertools
import os
import sys
from concurrent.futures import ThreadPoolExecutor

from rmdb_server import Server

HERE = os.path.dirname(os.path.abspath(__file__))

CASES = [("query", "basic_query_test%d" % i, "basic_query_answer%d.txt" % i, score, "lines")
         for i, score in enumerate([25, 15, 15, 15, 30], 1)]
CASES += [("transaction", name, name + "_output.txt", 20, "lines") for name in ("commit_test", "abort_test")]
CASES += [("transaction", name, name + "_output.txt", 10, "lines")
          for name in ("commit_index_test", "abort_index_test")]
CASES += [("concurrency", name, name + "_output.txt", 10, "lines")
          for name in ("concurrency_read_test", "dirty_write_test", "dirty_read_test", "lost_update_test",
                       "unrepeatable_read_test", "unrepeatable_read_test_hard")]
CASES += [("concurrency", "phantom_read_test_%d" % i, "phantom_read_test_%d_output.txt" % i, 5, "ordered")
          for i in range(1, 5)]


def same(expected_path, actual_path, mode):
    with open(expected_path) as f:
        expected = f.read()
    with open(actual_path) as f:
        actual = f.read()
    if mode == "lines":  # 忽略行的顺序
        count = lambda text: collections.Counter(line for line in text.split("\n") if line)
        return count(expected) == count(actual)
    strip = lambda text: ["".join(line.split()) for line in text.splitlines()]  # 等价于diff -w
    return strip(expected) == strip(actual)


def read_lines(path):
    with open(path) as f:
        return f.read().splitlines()


def run_script(server, path):
    """在一个连接中依次执行每一行"""
    client = server.client()
    for line in read_lines(path):
        client.sql(line)
    client.close()


def run_permutation(server, path, output):
    """
    执行并发用例，把每条语句的响应依次写入output。文件由若干段组成，每段的首行为"名称 行数"：
      preload      预先执行的语句
      txn1、txn2…  一个连接中的语句，每行为"语句名 语句"
      permutation  各个连接的语句的执行顺序，每行为一个语句名
    """
    operations = {}  # 语句名 -> (连接, 语句)
    lines = iter(read_lines(path))
    with open(output, "w") as out:
        for header in lines:
            if not header.strip():
                continue
            section, count = header.split()
            body = [line for line in itertools.islice(lines, int(count)) if line.strip()]  # 有的用例把段后的空行也计入了行数
            if section == "permutation":
                for name in body:
                    client, sql = operations[name]
                    out.write(client.sql(sql))
                continue
            client = server.client()
            for line in body:
                if section == "preload":
                    client.sql(line)
                else:
                    name, sql = line.split(" ", 1)
                    operations[name] = (client, sql)


def run_case(build, kind, name, answer, mode):
    sql_dir = os.path.join(HERE, kind, kind + "_sql")
    script = os.path.join(sql_dir, name + ".sql")
    with Server(os.path.join(build, "bin", "rmdb"), os.path.join(build, "sql_test", name)) as server:
        try:
            if kind == "concurrency":
                output = os.path.join(server.db_path, "client_output.txt")
                run_permutation(server, script, output)
            else:
                output = os.path.join(server.db_path, "output.txt")
                run_script(server, script)
        except OSError as e:  # 服务端崩溃或没有响应
            print(name, repr(e))
            return False
        return server.stop() == 0 and same(os.path.join(sql_dir, answer), output, mode)  # 服务端必须能正常退出


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build", default=os.path.join(HERE, "../../build"))
    parser.add_argument("filters", nargs="*")
    args = parser.parse_args()

    cases = [case for case in CASES if not args.filters or any(f in case[1] for f in args.filters)]
    with ThreadPoolExecutor(4) as pool:
        results = list(pool.map(lambda c: run_case(args.build, c[0], c[1], c[2], c[4]), cases))
    for (kind, name, _, points, _), ok in zip(cases, results):
        print("%-4s %-12s %-28s %3d" % ("ok" if ok else "FAIL", kind, name, points))
    print("score: %d / %d" % (sum(c[3] for c, ok in zip(cases, results) if ok), sum(c[3] for c in cases)))
    return 0 if cases and all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
