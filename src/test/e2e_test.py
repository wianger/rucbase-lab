#!/usr/bin/env python3
"""
端到端测试：覆盖官方用例之外的场景（重启、失败语句、断开连接、索引范围、并发一致性）。

用法：python3 src/test/e2e_test.py [--build build] [unittest参数]
每个测试使用独立的端口和数据库目录，可以同时运行多个进程。
"""
import os
import random
import re
import shutil
import sqlite3
import subprocess
import sys
import threading
import time
import unittest
from contextlib import closing

from rmdb_server import Server, parse_rows

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.join(HERE, "../../build")
STRESS_SECONDS = float(os.environ.get("STRESS_SECONDS", "4"))


class E2ETest(unittest.TestCase):
    def setUp(self):
        self.server = Server(os.path.join(BUILD, "bin/rmdb"), os.path.join(BUILD, "e2e_test", self.id()))
        self.server.start()
        self.addCleanup(self.server.stop)

    def client(self):
        client = self.server.client()
        self.addCleanup(client.close)
        return client

    def ok(self, client, *statements):
        for sql in statements:
            self.assertEqual(client.sql(sql), "", sql)

    def restart(self):
        self.assertEqual(self.server.stop(), 0)
        self.server.start()

    # ---------------------------------------------------------------- 持久化

    def test_restart(self):
        c = self.client()
        self.ok(c, "create table t (id int, name char(8), score float);", "create index t (id);",
                "create index t (name, id);")
        for i in range(500):
            self.ok(c, "insert into t values (%d, 'n%d', %d.5);" % (i, i % 7, i))
        self.ok(c, "delete from t where id >= 100;")
        self.restart()

        c = self.client()
        self.assertEqual(len(c.rows("select id from t;")), 100)
        self.assertEqual(c.rows("select * from t where id = 42;"), [("42", "n0", "42.500000")])
        # 重启后继续分配新页面，不能覆盖已有的页面
        for i in range(1000, 1500):
            self.ok(c, "insert into t values (%d, 'n%d', %d.5);" % (i, i % 7, i))
        self.restart()

        c = self.client()
        self.assertEqual(len(c.rows("select id from t where id < 1000;")), 100)
        self.assertEqual([int(r[0]) for r in c.rows("select id from t where id > 1400;")], list(range(1401, 1500)))
        self.assertEqual(len(c.rows("select id from t where name = 'n3' and id < 100;")), 14)

    def test_drop_and_recreate(self):
        """文件句柄会被操作系统复用，旧文件的页面不能残留在缓冲池中"""
        c = self.client()
        for round_no in range(5):
            self.ok(c, "create table a (x int);", "create index a (x);", "create table b (y int);")
            for i in range(50):
                self.ok(c, "insert into a values (%d);" % (i + round_no), "insert into b values (%d);" % i)
            self.assertEqual(len(c.rows("select * from a where x >= 0;")), 50)
            self.ok(c, "drop table a;", "drop table b;")
        self.assertIn("Error", c.sql("select * from a;"))

    # ---------------------------------------------------------------- 失败的语句

    def test_errors_do_not_kill_server(self):
        c = self.client()
        self.ok(c, "create table t (id int, name char(4));", "insert into t values (1, 'a');")
        for sql in ("selec * from t;", "select * from missing;", "select nope from t;", "select * from t where id = 'x';",
                    "select * from t where name = 1;", "update t set id = 'x';", "insert into t values (1);",
                    "insert into t values ('a', 'b');", "insert into t values (2, 'too long');",
                    "create table t (id int);", "create table u (a int, a int);", "create index t (nope);",
                    "drop index t (id);", "drop table missing;", "desc missing;", "select * from t, t;",
                    "select * from t order by nope;", "select * from t where name = 'too long';"):
            self.assertIn("Error", c.sql(sql), sql)
        self.assertEqual(c.sql("-- comment only"), "")
        self.assertEqual(c.rows("select * from t;"), [("1", "a")])

    def test_unique_index(self):
        c = self.client()
        self.ok(c, "create table t (id int, v int);", "create index t (id);", "insert into t values (1, 1);",
                "insert into t values (2, 2);")
        self.assertIn("Error", c.sql("insert into t values (1, 9);"))
        self.assertIn("Error", c.sql("update t set id = 1 where id = 2;"))
        self.assertEqual(c.rows("select * from t;"), [("1", "1"), ("2", "2")])
        self.assertEqual(c.rows("select * from t where id = 2;"), [("2", "2")])
        # 已有重复值的列上不能创建索引，且失败后不留下任何文件
        self.ok(c, "insert into t values (3, 2);")
        self.assertIn("Error", c.sql("create index t (v);"))
        self.ok(c, "delete from t where id = 3;", "create index t (v);")
        self.assertEqual(c.rows("select * from t where v = 2;"), [("2", "2")])

    def test_statement_atomicity(self):
        """显式事务中，失败的语句被整体撤销，之前的语句不受影响"""
        c = self.client()
        self.ok(c, "create table t (id int, v int);", "create index t (id);")
        self.ok(c, *["insert into t values (%d, 0);" % i for i in range(5)])
        self.ok(c, "begin;", "insert into t values (10, 0);")
        self.assertIn("Error", c.sql("update t set id = 7, v = 1;"))  # 第二行开始出现重复键
        self.assertEqual(len(c.rows("select * from t where v = 0;")), 6)
        self.assertEqual(c.rows("select * from t where id = 7;"), [])
        self.assertEqual(len(c.rows("select * from t where id >= 0;")), 6)
        self.ok(c, "commit;")
        self.assertEqual(len(c.rows("select * from t;")), 6)

    def test_malformed_statements_have_no_effect(self):
        """无法识别的输入必须报错，不能被忽略后执行另一条含义不同的语句"""
        c, other = self.client(), self.client()
        self.ok(c, "create table t (id int, f float);", "insert into t values (1, 1.0);", "insert into t values (2, 2.0);")
        for sql in ("delete from t where id = #1;", "delete from t; delete from t;", "delete from t where id = 1; x",
                    "insert into t values (99999999999, 1.0);", "insert into t values (-2147483649, 1.0);",
                    "insert into t values (3, 9%s.0);" % ("9" * 40), "insert into t values (3, 'a);", "/* unclosed"):
            self.assertIn("Error", c.sql(sql), sql)
            self.assertEqual(len(other.rows("select * from t;")), 2, sql)  # 错误不会影响后续语句以及其他连接
        self.assertEqual(c.rows("select id from t where id != 1; -- trailing comment"), [("2",)])
        self.ok(c, "insert into t values (2147483647, 1.0);", "insert into t values (-2147483648, 1.0);")
        self.assertEqual(len(c.rows("select * from t;")), 4)

    def test_oversized_definitions(self):
        c = self.client()
        for sql in ("create table t (a char(2147483647), b char(2147483647), c int);", "create table t (a char(513));",
                    "create table t (a char(300), b char(300));", "create table t (a char(0));"):
            self.assertIn("Error", c.sql(sql), sql)
        self.ok(c, "create table t (a char(256), b char(256));")
        self.assertIn("Error", c.sql("create index t (a, a);"))
        self.ok(c, "create index t (a, b);")
        self.ok(c, *["insert into t values ('%d', 'x');" % i for i in range(60)])
        self.assertEqual(len(c.rows("select a from t where a >= '0';")), 60)

    def test_index_files(self):
        c = self.client()
        # 表名和字段名拼接后相同的两个索引互不影响
        self.ok(c, "create table a (b int, c int);", "create table a_b (c int);", "create index a (b, c);",
                "create index a_b (c);", "insert into a values (1, 2);", "insert into a_b values (3);")
        self.restart()
        c = self.client()
        self.assertEqual(c.rows("select * from a where b = 1;"), [("1", "2")])
        self.assertEqual(c.rows("select * from a_b where c = 3;"), [("3",)])
        # 文件名过长时失败，不影响表的使用
        cols = ["c%d" % i for i in range(512)]
        self.ok(c, "create table w (%s);" % ", ".join(col + " char(1)" for col in cols))
        self.assertIn("Error", c.sql("create index w (%s);" % ", ".join(cols)))
        self.ok(c, "create index w (%s);" % ", ".join(cols[:50]),
                "insert into w values (%s);" % ", ".join(["'x'"] * 512))
        self.restart()
        self.assertIn("Total record(s): 1", self.client().sql("select c0 from w where c0 = 'x';"))

    def test_database_is_exclusive(self):
        other = Server(self.server.rmdb, self.server.workdir, fresh=False)
        with self.assertRaisesRegex(RuntimeError, "rmdb exited"):
            other.start()
        self.ok(self.client(), "create table t (id int);")

    def test_stale_files(self):
        """异常退出残留的文件不影响创建同名的表和索引"""
        for name in ("t", "t.id.idx"):
            open(os.path.join(self.server.db_path, name), "w").close()
        c = self.client()
        self.ok(c, "create table t (id int);", "create index t (id);", "insert into t values (1);")
        self.assertEqual(c.rows("select * from t where id = 1;"), [("1",)])

    def test_out_of_file_descriptors(self):
        """文件描述符用尽时服务端不能空转，连接关闭后恢复正常"""
        with open(self.server.rmdb, "rb") as f:
            if b"__asan_init" in f.read():
                self.skipTest("AddressSanitizer itself aborts when it cannot create a pipe")
        script = os.path.join(self.server.workdir, "rmdb_limited")
        with open(script, "w") as f:
            f.write('#!/bin/sh\nulimit -n 40\nexec "%s" "$@"\n' % self.server.rmdb)
        os.chmod(script, 0o755)
        with Server(script, os.path.join(self.server.workdir, "limited")) as server:
            c = server.client()
            conns = [server.client() for _ in range(38)]  # 不能超过文件描述符与监听队列的容量之和
            time.sleep(1)
            self.assertLess(os.path.getsize(os.path.join(server.workdir, "server.log")), 100000)
            for conn in conns:
                conn.close()
            time.sleep(1.5)  # 每秒回收一次
            self.assertLess(len(os.listdir("/proc/%d/fd" % server.process.pid)), 15)
            self.ok(c, "create table t (id int);", "insert into t values (1);")
            self.assertEqual(server.client().rows("select * from t;"), [("1",)])
            self.assertEqual(server.stop(), 0)

    def open_unclean(self, server):
        """没有正常关闭的数据库会拒绝打开，删除标记文件后可以强行打开"""
        with self.assertRaises(RuntimeError):
            server.start()
        with open(os.path.join(server.workdir, "server.log"), errors="replace") as f:
            self.assertIn("not closed cleanly", f.read())
        os.remove(os.path.join(server.db_path, "UNCLEAN"))
        return server.start()

    def kill(self):
        self.server.process.kill()
        self.server.process.wait()

    def test_killed_server(self):
        """强制结束后，要么恢复到上次正常关闭时的状态，要么拒绝打开，不会给出互相矛盾的结果"""
        c = self.client()
        self.ok(c, "create table t (id int, s char(500));", *["insert into t values (%d, '');" % i for i in range(50)])
        self.restart()
        self.ok(self.client(), "insert into t values (50, '');")
        self.kill()  # 没有写回过任何页面
        self.server.start()
        self.assertEqual(len(self.client().rows("select id from t;")), 50)
        self.restart()
        c = self.client()
        self.ok(c, "insert into t values (50, '');", "create index t (id);")
        self.kill()  # 索引已经写入文件，但表中的新记录还没有
        self.open_unclean(self.server)
        self.restart()  # 正常关闭后不再有标记
        self.assertEqual(len(self.client().rows("select id from t;")), 50)

    def test_damaged_index_file(self):
        """索引文件损坏时拒绝打开；运行过程中读取失败时只有当前语句出错，服务端继续运行"""
        c = self.client()
        self.ok(c, "create table t (id int);", "create index t (id);", "create table u (id int);",
                "insert into u values (1);", *["insert into t values (%d);" % i for i in range(1000)])
        self.restart()
        path = os.path.join(self.server.db_path, "t.id.idx")
        with open(path, "rb") as f:
            content = f.read()
        os.truncate(path, 4096)
        c = self.client()
        self.assertIn("Error", c.sql("insert into t values (5000);"))  # 回滚时也无法读取索引
        self.ok(self.client(), "insert into u values (2);")
        self.assertEqual(c.rows("select * from u;"), [("1",), ("2",)])
        self.assertEqual(self.server.stop(), 1)
        self.assertTrue(os.path.exists(os.path.join(self.server.db_path, "UNCLEAN")))
        os.remove(os.path.join(self.server.db_path, "UNCLEAN"))
        os.truncate(path, len(content) - 4096)
        with self.assertRaises(RuntimeError):
            self.server.start()
        with open(path, "wb") as f:
            f.write(content)
        self.server.start()
        self.assertEqual(self.client().rows("select * from t where id = 999;"), [("999",)])

    def test_disk_full_on_shutdown(self):
        """关闭时某张表写入失败，不影响其他表"""
        script = os.path.join(self.server.workdir, "rmdb_limited")
        with open(script, "w") as f:  # 限制单个文件的大小，忽略SIGXFSZ使写入返回错误
            f.write('#!/bin/sh\ntrap "" XFSZ\nulimit -f 200\nexec "%s" "$@"\n' % self.server.rmdb)
        os.chmod(script, 0o755)
        workdir = os.path.join(self.server.workdir, "limited")
        shutil.rmtree(workdir, ignore_errors=True)  # 日志也受文件大小的限制，不能在多次运行中累积
        with Server(script, workdir) as server:
            c = server.client()
            for name in ("a", "b", "d", "e"):
                self.ok(c, "create table %s (id int);" % name, "create index %s (id);" % name,
                        "insert into %s values (1);" % name)
            self.ok(c, "create table big (id int, s char(500));")
            for i in range(800):
                c.sql("insert into big values (%d, '');" % i)  # 缓冲池较小时，这里就会因为换页而返回写入错误
            self.assertEqual(server.stop(), 1)
        self.open_unclean(Server(self.server.rmdb, workdir, fresh=False)).stop()
        with Server(self.server.rmdb, workdir, fresh=False) as server:
            for name in ("a", "b", "d", "e"):
                self.assertEqual(server.client().rows("select * from %s;" % name), [("1",)])
                self.assertEqual(server.client().rows("select * from %s where id = 1;" % name), [("1",)])

    def test_long_result(self):
        """结果和字段内容都不会被截断"""
        c = self.client()
        text = "x" * 200
        self.ok(c, "create table t (id int, s char(200));", *["insert into t values (%d, '%s');" % (i, text)
                                                             for i in range(1000)])
        self.assertEqual(c.rows("select * from t;"), [(str(i), text) for i in range(1000)])

    def test_syntax_error_message(self):
        c = self.client()
        self.assertIn("syntax error, unexpected FROM", c.sql("select from t;"))
        self.assertIn("unexpected character: #", c.sql("select # from t;"))
        self.assertIn("unclosed comment", c.sql("/* x"))
        self.assertIn("SELECT selector", c.sql("help;"))

    # ---------------------------------------------------------------- 事务

    def test_rollback(self):
        c = self.client()
        self.ok(c, "create table t (id int, v int);", "create index t (id);")
        self.ok(c, *["insert into t values (%d, %d);" % (i, i) for i in range(20)])
        self.ok(c, "begin;", "delete from t where id < 10;", "insert into t values (3, 33);",
                "update t set id = 100 where id = 15;", "update t set id = 15 where id = 100;",
                "update t set id = 200 where id = 16;", "delete from t where id = 3;", "abort;")
        expected = [(str(i), str(i)) for i in range(20)]
        self.assertEqual(sorted(c.rows("select * from t;")), sorted(expected))
        self.assertEqual(c.rows("select * from t where id >= 0;"), expected)

    def test_create_index_after_write(self):
        """事务修改过的表不能创建索引：DDL不支持回滚，而撤销修改可能恢复出重复的键"""
        c = self.client()
        self.ok(c, "create table t (id int);", "insert into t values (1);", "insert into t values (1);")
        self.ok(c, "begin;", "delete from t;")
        self.assertIn("Error", c.sql("create index t (id);"))
        self.ok(c, "abort;")
        self.assertEqual(c.rows("select * from t where id = 1;"), [("1",), ("1",)])

    def test_aborted_transaction_rejects_statements(self):
        """事务因锁冲突回滚后，剩余的语句不能被单独提交"""
        a, b = self.client(), self.client()
        for end in ("commit;", "rollback;"):
            self.ok(a, "create table t (id int);", "begin;", "insert into t values (1);")
            self.ok(b, "begin;")
            self.assertEqual(b.sql("select * from t;"), "abort\n")
            self.ok(a, "commit;")
            for sql in ("insert into t values (2);", "begin;", "drop table t;"):
                self.assertEqual(b.sql(sql), "abort\n", sql)
            self.ok(b, end, "insert into t values (3);")
            self.assertEqual(a.rows("select * from t;"), [("1",), ("3",)])
            self.ok(a, "drop table t;")

    def test_disconnect_rolls_back(self):
        a, b = self.client(), self.client()
        self.ok(b, "create table t (id int);")
        self.ok(a, "begin;", "insert into t values (1);")
        self.assertEqual(b.sql("select * from t;"), "abort\n")
        a.close()
        deadline = time.time() + 5
        while b.sql("select * from t;") == "abort\n":
            self.assertLess(time.time(), deadline)
            time.sleep(0.01)
        self.assertEqual(b.rows("select * from t;"), [])

    def test_shutdown_with_open_transaction(self):
        a = self.client()
        self.ok(a, "create table t (id int);", "insert into t values (1);", "begin;", "insert into t values (2);")
        self.restart()
        self.assertEqual(self.client().rows("select * from t;"), [("1",)])

    def test_uncommitted_delete_keeps_slot(self):
        """未提交的删除释放的槽位不能被其他事务占用，否则无法回滚"""
        a, b = self.client(), self.client()
        self.ok(a, "create table t (id int);", "insert into t values (1);", "insert into t values (2);")
        self.ok(a, "begin;", "delete from t where id = 1;")
        for i in range(3, 6):
            b.sql("insert into t values (%d);" % i)
        self.ok(a, "abort;")
        rows = sorted(a.rows("select * from t;"))
        self.assertIn(("1",), rows)
        self.assertEqual(len(rows), len(set(rows)))

    def test_gap_lock(self):
        a, b = self.client(), self.client()
        self.ok(a, "create table t (id int);", "create index t (id);")
        self.ok(a, *["insert into t values (%d);" % i for i in (10, 20, 30, 40)])
        self.ok(a, "begin;")
        self.assertEqual(len(a.rows("select * from t where id > 10 and id < 25;")), 1)
        self.assertEqual(b.sql("insert into t values (22);"), "abort\n")   # 范围之内
        self.assertEqual(b.sql("delete from t where id = 20;"), "abort\n")
        self.ok(b, "insert into t values (35);", "insert into t values (5);")  # 范围之外不受影响
        self.assertEqual(len(a.rows("select * from t where id > 10 and id < 25;")), 1)
        self.assertEqual(a.rows("select * from t where id = 50;"), [])     # 查询不存在的键
        self.assertEqual(b.sql("insert into t values (50);"), "abort\n")
        self.ok(a, "commit;")
        self.ok(b, "insert into t values (22);", "insert into t values (50);")

    # ---------------------------------------------------------------- 协议

    def test_request_framing(self):
        c = self.client()
        self.ok(c, "create table t (id int);")
        c.send_raw(b"insert into t val")
        time.sleep(0.05)
        c.send_raw(b"ues (1);\0insert into t values (2);\0select * from t;\0")
        self.assertEqual([c.recv(), c.recv()], ["", ""])
        self.assertIn("Total record(s): 2", c.recv())

    # ---------------------------------------------------------------- 查询结果的正确性

    def test_random_sql_matches_sqlite(self):
        """随机生成的语句，执行结果与SQLite一致"""
        for seed in range(12):
            with self.subTest(seed=seed), closing(sqlite3.connect(":memory:", isolation_level=None)) as model:
                self.compare_with_sqlite(random.Random(seed), model)

    def test_equi_join_keys(self):
        """哈希连接的键：不同长度的字符串、正负零、重复值、多个等值条件"""
        c = self.client()
        self.ok(c, "create table a (s char(2), f float, i int);", "create table b (r char(5), g float, j int);",
                "insert into a values ('ab', 0.0, 1);", "insert into a values ('ab', 1.5, 2);",
                "insert into a values ('', -0.0, 3);", "insert into b values ('ab', -0.0, 1);",
                "insert into b values ('abc', 0.0, 2);", "insert into b values ('', 1.5, 3);")
        for cond, expected in (("s = r", [("1", "1"), ("2", "1"), ("3", "3")]),
                               ("g = f", [("1", "1"), ("1", "2"), ("2", "3"), ("3", "1"), ("3", "2")]),
                               ("s = r and f = g", [("1", "1")]),
                               ("s = r and i < j", [])):
            self.assertEqual(sorted(c.rows("select i, j from a, b where %s;" % cond)), expected, cond)

    def compare_with_sqlite(self, rng, model):
        self.restart()
        c = self.client()
        for name in ("a", "b", "d"):
            c.sql("drop table %s;" % name)
        types = {"int": lambda: str(rng.choice([rng.randrange(-4, 9), rng.randrange(-4, 9), 2**31 - 1, -2**31])),
                 "float": lambda: rng.choice(["%d.25", "%d.5", "%d"]) % rng.randrange(-3, 6),
                 "char(3)": lambda: "'%s'" % "".join(rng.choices("ab ", k=rng.randrange(4)))}
        affinity = {"int": "integer", "float": "real", "char(3)": "text"}
        tables = {name: [(name + str(i), rng.choice(list(types))) for i in range(rng.randrange(1, 5))]
                  for name in ("a", "b", "d")}
        indexes, in_txn = set(), False

        def both(sql, model_sql=None):
            """两者同时成功或同时失败"""
            try:
                model.execute(model_sql or sql)
                failed = False
            except sqlite3.Error:
                failed = True
            reply = c.sql(sql)
            self.assertEqual(reply.startswith("Error"), failed, (sql, reply))
            return not failed

        def where(names):
            conds = []
            for _ in range(rng.randrange(4)):
                col, kind = rng.choice([col for name in names for col in tables[name]])
                others = [other for name in names for other, other_kind in tables[name] if other_kind == kind]
                conds.append("%s %s %s" % (col, rng.choice(["=", "=", "<", ">", "<=", ">=", "<>"]),
                                           rng.choice(others) if rng.random() < 0.3 else types[kind]()))
            return " where " + " and ".join(conds) if conds else ""

        for name, cols in tables.items():
            self.assertTrue(both("create table %s (%s);" % (name, ", ".join("%s %s" % col for col in cols)),
                                 "create table %s (%s)" % (name, ", ".join(n + " " + affinity[k] for n, k in cols))))
        for _ in range(200):
            name = rng.choice(list(tables))
            cols = tables[name]
            some = rng.sample(cols, rng.randrange(1, len(cols) + 1))
            action = rng.choices(["insert", "index", "delete", "update", "txn", "select"], [40, 8, 6, 10, 8, 28])[0]
            if action == "insert":
                both("insert into %s values (%s);" % (name, ", ".join(types[kind]() for _, kind in cols)))
            elif action == "index" and not in_txn:  # DDL不支持回滚
                key = ", ".join(col for col, _ in some)
                if key in indexes:
                    both("drop index %s (%s);" % (name, key), 'drop index "%s"' % key)
                    indexes.remove(key)
                elif both("create index %s (%s);" % (name, key),
                          'create unique index "%s" on %s (%s)' % (key, name, key)):
                    indexes.add(key)
            elif action == "delete":
                both("delete from %s%s;" % (name, where([name])))
            elif action == "update":
                values = ", ".join("%s = %s" % (col, types[kind]()) for col, kind in some)
                both("update %s set %s%s;" % (name, values, where([name])))
            elif action == "txn":
                both(rng.choice(["commit;", "rollback;"]) if in_txn else "begin;")
                in_txn = not in_txn
            elif action == "select":
                names = rng.sample(list(tables), rng.randrange(1, 4))
                picked = [col for table in names for col, _ in tables[table]]
                picked = rng.sample(picked, rng.randrange(1, len(picked) + 1))
                sql = "select %s from %s%s order by %s" % (", ".join(picked), ", ".join(names), where(names), picked[0])
                expected = [tuple("%f" % v if isinstance(v, float) else str(v).strip() for v in row)
                            for row in model.execute(sql)]
                actual = c.rows(sql + ";")
                self.assertEqual([row[0] for row in actual], [row[0] for row in expected], sql)
                self.assertEqual(sorted(actual), sorted(expected), sql)

    def test_join_and_sort(self):
        c = self.client()
        self.ok(c, "create table a (id int, x int);", "create table b (id int, y int);", "create table e (z int);")
        self.assertEqual(c.rows("select * from a, b;"), [])
        self.ok(c, *["insert into a values (%d, %d);" % (i, i % 3) for i in range(6)])
        self.assertEqual(c.rows("select * from a, b;"), [])
        self.ok(c, *["insert into b values (%d, %d);" % (i, 9 - i) for i in range(0, 6, 2)])
        self.assertEqual(sorted(c.rows("select a.id, x, y from a, b where a.id = b.id;")),
                         [("0", "0", "9"), ("2", "2", "7"), ("4", "1", "5")])
        self.assertEqual(len(c.rows("select * from a, b;")), 18)
        self.assertEqual(len(c.rows("select * from a, b where a.id < b.id;")), 6)
        self.assertEqual(len(c.rows("select * from a, b where b.id > a.id and b.y = b.y;")), 6)
        self.assertEqual(c.rows("select * from a, b, e where a.id = b.id;"), [])
        self.assertEqual([r[0] for r in c.rows("select y from b order by y;")], ["5", "7", "9"])
        self.assertEqual([r[0] for r in c.rows("select id from a order by id desc;")], list("543210"))
        self.assertEqual([r[0] for r in c.rows("select x from a, b where a.id = b.id order by y;")], ["1", "2", "0"])
        self.assertIn("Error", c.sql("select * from a, b order by id;"))

    def test_join_order(self):
        """from中的顺序不影响结果，也不会因为先连接无关的表而丢失或重复应用条件"""
        c = self.client()
        self.ok(c, "create table a (x int);", "create table b (x int, y int);", "create table d (y int, z float);")
        self.ok(c, *["insert into a values (%d);" % i for i in range(4)])
        self.ok(c, *["insert into b values (%d, %d);" % (i, i * 10) for i in range(6)])
        self.ok(c, *["insert into d values (%d, %d.5);" % (i * 10, i) for i in range(2, 8)])
        where = "where d.y = b.y and b.x = a.x and z < 3 and b.x >= a.x"
        for tabs in ("a, b, d", "a, d, b", "d, a, b", "b, d, a", "a join b join d"):
            self.assertEqual(c.rows("select a.x, z from %s %s;" % (tabs, where)), [("2", "2.500000")], tabs)
        # e与其他表之间没有条件
        self.ok(c, "create table e (v int);", "insert into e values (7);", "insert into e values (8);")
        for tabs in ("e, a, b, d", "a, e, d, b"):
            self.assertEqual(sorted(c.rows("select v, z from %s %s;" % (tabs, where))),
                             [("7", "2.500000"), ("8", "2.500000")], tabs)

    def test_int_literal_to_float(self):
        c = self.client()
        self.ok(c, "create table t (f float, i int);", "create index t (f);", "insert into t values (2, 1);",
                "insert into t values (3.5, 2);", "update t set f = -4 where f = 2;")
        self.assertEqual(c.rows("select f from t where f < 3;"), [("-4.000000",)])
        self.assertEqual(c.rows("select f from t where f > 3;"), [("3.500000",)])
        for sql in ("insert into t values (1.0, 2.0);", "select * from t where i = 2.0;",
                    "select * from t where i = f;"):  # 其他方向的转换会丢失精度，不允许
            self.assertIn("Incompatible type", c.sql(sql), sql)

    def test_multi_block_join(self):
        """左表超过连接缓冲区（1MB）时分为多个块处理"""
        c = self.client()
        self.ok(c, "create table a (id int, pad char(500));", "create table b (k int, pad2 char(500));")
        self.ok(c, *["insert into a values (%d, 'x');" % i for i in range(2500)])
        self.ok(c, *["insert into b values (%d, 'y');" % i for i in range(0, 5000, 100)])
        self.assertEqual(sorted(int(r[0]) for r in c.rows("select id from a, b where a.id = b.k;")),
                         list(range(0, 2500, 100)))
        self.assertIn("Total record(s): 125000\n", c.sql("select k from a, b;"))

    # ---------------------------------------------------------------- 并发

    def test_concurrent_ddl(self):
        """DDL与DML并发执行时，语句要么成功，要么返回错误，服务端不会崩溃"""
        stop = time.time() + STRESS_SECONDS / 2
        errors = []
        self.ok(self.client(), "create table t (id int);")

        def run(worker):
            rng = random.Random(worker)
            client = self.server.client()
            try:
                while time.time() < stop:
                    client.sql(rng.choice(["create table t (id int);", "drop table t;", "create index t (id);",
                                           "drop index t (id);", "begin;", "commit;", "abort;", "show tables;",
                                           "select * from t where id > 5;", "delete from t;"]
                                          + ["insert into t values (%d);" % rng.randrange(50)] * 8))
                client.sql("abort;")
            except Exception as e:  # noqa: BLE001
                errors.append(repr(e))
            finally:
                client.close()

        threads = [threading.Thread(target=run, args=(i,)) for i in range(6)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(errors, [])
        self.restart()
        c = self.client()
        c.sql("create table t (id int);")
        c.sql("create index t (id);")
        self.assertEqual(sorted(c.rows("select * from t;")), sorted(c.rows("select * from t where id >= 0;")))

    def test_ddl_is_not_starved(self):
        """持续有查询时，DDL也能及时执行"""
        c = self.client()
        self.ok(c, "create table t (id int, s char(200));",
                *["insert into t values (%d, 'x');" % i for i in range(3000)])
        stop = threading.Event()

        def read():
            client = self.server.client()
            while not stop.is_set():
                client.sql("select id from t where s = 'y';")
            client.close()

        threads = [threading.Thread(target=read) for _ in range(12)]
        for t in threads:
            t.start()
        try:
            time.sleep(0.5)
            start = time.time()
            for i in range(5):
                self.ok(c, "create table d%d (id int);" % i)
            self.assertLess(time.time() - start, 5)
        finally:
            stop.set()
            for t in threads:
                t.join()

    def test_huge_result(self):
        """结果或排序的数据过大时报错，不会耗尽内存"""
        c = self.client()
        for name in ("a", "b"):  # 连接后共90000行，每行约800字节
            self.ok(c, "create table %s (%s int, s%s char(400));" % (name, name * 2, name),
                    *["insert into %s values (%d, '%s');" % (name, i, "x" * 400) for i in range(300)])
        self.ok(c, "begin;", "insert into a values (1000, '');")
        self.assertIn("too large", c.sql("select * from a, b;"))
        self.assertIn("too large", c.sql("select aa from a, b order by aa;"))
        self.assertEqual(len(c.rows("select aa from a;")), 301)  # 只有出错的语句失败，事务可以继续
        self.ok(c, "commit;")
        self.assertEqual(len(c.rows("select aa from a, b where bb < 50 order by aa;")), 301 * 50)

    def test_shutdown_with_client_not_reading(self):
        """客户端不接收结果时，服务端也能正常关闭，其他数据不丢失"""
        c = self.client()
        self.ok(c, "create table t (id int, s char(500));", "create table u (k int);", "insert into u values (1);",
                *["insert into t values (%d, 'x');" % i for i in range(300)])
        self.client().send_raw(b"select * from t, u;\0" * 200)
        self.client().send_raw(b"select a from t;\0")
        time.sleep(0.5)
        start = time.time()
        self.restart()
        self.assertLess(time.time() - start, 10)
        self.assertEqual(len(self.client().rows("select id from t;")), 300)

    def test_command_line_client(self):
        """客户端程序：语句的切分、注释、命令，以及使用文档中的示例"""
        program = os.path.join(BUILD, "client/rucbase_client")
        if not os.path.exists(program):
            self.skipTest("rucbase_client is not built in build/client")

        def run(text):
            result = subprocess.run([program, "-p", str(self.server.port)], input=text, stdout=subprocess.PIPE,
                                    encoding="utf-8", env={**os.environ, "LC_ALL": "C"}, timeout=30)
            self.assertEqual(result.returncode, 0)
            self.assertNotIn("Error", result.stdout)
            return result.stdout

        run("create table t (s char(9)); insert into t values ('a;b'); -- note; x\n"
            "/* a;\n b */ insert into\n t values ('--c');;\n -- '\ninsert into t values ('/*');")
        self.assertEqual(self.client().rows("select * from t;"), [("a;b",), ("--c",), ("/*",)])
        run("insert into t values ('中文');")  # 不受语言环境的影响
        self.assertEqual(self.client().rows("select * from t where s = '中文';"), [("中文",)])
        self.assertIn("Supported SQL syntax", run("HELP\n"))
        self.assertNotIn("Tables", run("Quit;\nshow tables;\n").split("Bye.")[1])
        self.assertNotIn("Total record", run("exit\nselect * from t;\n"))
        with open(os.path.join(HERE, "../../docs/Rucbase使用文档.md"), encoding="utf-8") as f:
            demo = re.search(r"```sql\n(.*?)```", f.read(), re.S).group(1)
        self.assertIn("Calculus", run(demo))

    def test_runaway_query(self):
        """很慢的查询不会阻塞其他语句和DDL，客户端断开连接或服务端关闭时会中止"""
        c = self.client()
        self.ok(c, "create table t (id int);", "create table u (id int);", "create index u (id);",
                *["insert into t values (%d);" % i for i in range(2000)])
        for name in ("v", "w"):
            self.ok(c, "create table %s (a%s int);" % (name, name),
                    *["insert into %s values (%d);" % (name, i) for i in range(2000)])
        slow = b"select id from t, v, w where id < av and av < aw and aw < id;\0"  # 需要比较数十亿对元组
        runaway = self.server.client()
        self.ok(runaway, "begin;", "insert into u values (1);")
        runaway.send_raw(slow)
        time.sleep(0.3)
        self.assertIn("Error", c.sql("create table z (id int);"))  # 等待超时
        self.assertEqual(c.rows("select * from t where id = 5;"), [("5",)])
        runaway.close()
        time.sleep(1)
        self.ok(c, "create table z (id int);", "insert into u values (1);")  # 事务已经回滚并释放锁
        self.client().send_raw(slow)
        time.sleep(0.3)
        start = time.time()
        self.restart()
        self.assertLess(time.time() - start, 15)  # 如果没有中止，查询需要执行几分钟
        self.assertEqual(self.client().rows("select * from u;"), [("1",)])

    def test_random_history_is_serializable(self):
        """
        多个连接随机交错地执行事务，然后按提交顺序在SQLite上依次执行已提交的事务，每条语句的结果都必须相同。
        锁冲突不会等待，因此可以用一个线程控制所有连接，提交顺序是确定的
        """
        for seed in range(40):
            with self.subTest(seed=seed), closing(sqlite3.connect(":memory:", isolation_level=None)) as model:
                for sql, reply in self.random_history(random.Random(seed)):
                    try:
                        rows = [tuple(map(str, row)) for row in model.execute(sql)]
                        self.assertNotIn("Error", reply, sql)
                    except sqlite3.Error:
                        self.assertIn("Error", reply, sql)
                        continue
                    if sql.startswith("select"):
                        self.assertEqual(sorted(parse_rows(reply)), sorted(rows), sql)

    def random_history(self, rng):
        """返回已提交的语句及其响应，按事务的提交顺序排列"""
        self.restart()
        clients = [self.client() for _ in range(4)]
        for name in ("t", "u"):
            clients[0].sql("drop table %s;" % name)
        history = [(sql, clients[0].sql(sql)) for sql in ("create table t (k int, v int);",
                                                          "create table u (k int, w int);")]
        indexes = set()

        def toggle_index(client):
            """创建或删除一个随机的索引"""
            name, cols = rng.choice([("t", "k"), ("t", "v, k"), ("u", "k"), ("u", "w")])
            index = '"%s %s"' % (name, cols)
            create = index not in indexes
            reply = client.sql("%s index %s (%s);" % ("create" if create else "drop", name, cols))
            if reply != "abort\n":
                history.append(("create unique index %s on %s (%s)" % (index, name, cols) if create else
                                "drop index " + index, reply))
            if reply == "":
                indexes.symmetric_difference_update({index})

        def value():
            return rng.randrange(8)

        def where(names, conds=()):
            conds = list(conds)
            for _ in range(rng.choice([0, 1, 1, 1, 2])):
                name = rng.choice(names)
                conds.append("%s.%s %s %d" % (name, rng.choice(["k", "v" if name == "t" else "w"]),
                                              rng.choice(["=", "=", "=", "<", ">", "<=", ">=", "<>"]), value()))
            return " where " + " and ".join(conds) if conds else ""

        def statement():
            name, col = rng.choice([("t", "v"), ("u", "w")])
            return rng.choices(["insert into %s values (%d, %d);" % (name, value(), value()),
                                "delete from %s%s;" % (name, where([name], ["%s.k = %d" % (name, value())])),
                                "update %s set %s = %d%s;" % (name, rng.choice(["k", col]), value(), where([name])),
                                "select * from t, u%s;" % where(["t", "u"], ["t.k = u.k"]),
                                "select * from %s%s;" % (name, where([name]))], [33, 8, 20, 10, 29])[0]

        for _ in range(3):  # 表为空时创建一定成功，使多数语句通过索引执行，从而检验间隙锁
            toggle_index(clients[0])
        txns = [None] * len(clients)  # 每个连接的显式事务中已经执行的语句
        for _ in range(250):
            i = rng.randrange(len(clients))
            client, action = clients[i], rng.random()
            if txns[i] is not None and action < 0.2:
                end = rng.choice(["commit;", "commit;", "rollback;"])
                self.ok(client, end)
                history += txns[i] if end == "commit;" else []
                txns[i] = None
            elif txns[i] is None and action < 0.7:
                self.ok(client, "begin;")
                txns[i] = []
            elif txns[i] is None and action < 0.72:
                toggle_index(client)
            else:
                sql = statement()
                reply = client.sql(sql)
                if reply == "abort\n":
                    if txns[i] is not None:
                        self.ok(client, "rollback;")
                        txns[i] = None
                else:
                    (history if txns[i] is None else txns[i]).append((sql, reply))
        for client, txn in zip(clients, txns):
            if txn is not None:
                self.ok(client, "rollback;")
        return history + [(sql, clients[0].sql(sql)) for sql in ("select * from t;", "select * from t where k >= 0;",
                                                                "select * from u;", "select * from u where k >= 0;")]

    def test_concurrent_consistency(self):
        """
        并发执行转账、插入删除、扫描：
          * 每个已提交的事务看到的总余额不变（可串行化）
          * 结束后全表扫描与索引扫描的结果一致
        """
        accounts, workers = 30, 8
        c = self.client()
        self.ok(c, "create table t (id int, v int);", "create index t (id);")
        self.ok(c, *["insert into t values (%d, 100);" % (i * 10) for i in range(accounts)])
        stop = time.time() + STRESS_SECONDS
        errors, commits, aborts = [], [0] * workers, [0] * workers

        def run(worker):
            rng = random.Random(worker)
            client = self.server.client()

            def execute(sql):
                reply = client.sql(sql)
                if reply == "abort\n":
                    client.sql("rollback;")
                    raise InterruptedError
                assert "Error" not in reply, (sql, reply)
                return reply

            def total(sql):
                execute("begin;")
                reply = execute(sql)
                rows = [line.strip("|").split("|") for line in reply.splitlines() if line.startswith("|")][1:]
                execute("commit;")
                assert sum(int(r[1]) for r in rows) == accounts * 100, reply

            def transfer():
                src, dst = rng.sample(range(accounts), 2)
                execute("begin;")
                values = []
                for account in (src, dst):
                    reply = execute("select v from t where id = %d;" % (account * 10))
                    values.append(int([l for l in reply.splitlines() if l.startswith("|")][1].strip("| ")))
                execute("update t set v = %d where id = %d;" % (values[0] - 1, src * 10))
                execute("update t set v = %d where id = %d;" % (values[1] + 1, dst * 10))
                execute("commit;" if rng.random() < 0.8 else "abort;")

            def move_key():  # 拆分账户到新的键再合并回来，或者中途回滚
                key = rng.randrange(accounts * 10)
                if key % 10 == 0:
                    return
                execute("begin;")
                execute("insert into t values (%d, 0);" % key)
                execute("update t set id = %d where id = %d;" % (key + 1000, key))
                execute("delete from t where id = %d;" % (key + 1000))
                execute(rng.choice(["commit;", "abort;"]))

            try:
                while time.time() < stop:
                    try:
                        rng.choice([transfer, transfer, transfer, move_key,
                                    lambda: total("select * from t where id >= 0;"),
                                    lambda: total("select * from t;")])()
                        commits[worker] += 1
                    except InterruptedError:
                        aborts[worker] += 1
            except Exception as e:  # noqa: BLE001 线程中的异常需要转交给主线程
                errors.append(repr(e))
            finally:
                client.close()

        threads = [threading.Thread(target=run, args=(i,)) for i in range(workers)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(errors, [])
        self.assertGreater(sum(commits), workers)
        print("commits=%d aborts=%d" % (sum(commits), sum(aborts)), file=sys.stderr)
        for _ in range(2):  # 重启前后各检查一次
            c = self.client()
            table, index = c.rows("select * from t;"), c.rows("select * from t where id >= 0;")
            self.assertEqual(sorted(table), sorted(index))
            self.assertEqual([int(r[0]) for r in index], [i * 10 for i in range(accounts)])
            self.assertEqual(sum(int(r[1]) for r in table), accounts * 100)
            self.restart()


if __name__ == "__main__":
    if len(sys.argv) > 2 and sys.argv[1] == "--build":
        BUILD = os.path.abspath(sys.argv[2])
        del sys.argv[1:3]
    unittest.main()
