"""测试公用：启动/停止rmdb服务端，以及一个最小的客户端。"""
import os
import re
import shutil
import signal
import socket
import subprocess
import time


def parse_rows(reply):
    """解析select语句的响应，返回去掉表头后的结果"""
    assert "Total record(s)" in reply, reply
    lines = [line for line in reply.splitlines() if line.startswith("|")]
    return [tuple(cell.strip() for cell in line.strip("|").split("|")) for line in lines[1:]]


class Client:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=30)
        self.buffer = b""  # 已经收到但尚未处理的数据

    def send_raw(self, data):
        self.sock.sendall(data)

    def recv(self):
        """读取一条以'\\0'结尾的响应"""
        chunks = [self.buffer]
        while b"\0" not in chunks[-1]:  # 只检查新收到的数据，避免结果很长时反复搜索
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("server closed the connection")
            chunks.append(chunk)
        reply, self.buffer = b"".join(chunks).split(b"\0", 1)
        return reply.decode()

    def sql(self, text):
        self.send_raw(text.encode() + b"\0")
        return self.recv()

    def rows(self, text):
        """执行select语句，返回去掉表头后的结果"""
        return parse_rows(self.sql(text))

    def close(self):
        self.sock.close()


class Server:
    """只管理自己启动的进程，不影响系统中其他名称包含rmdb的进程"""

    def __init__(self, rmdb, workdir, db_name="test_db", fresh=True):
        self.rmdb = os.path.abspath(rmdb)
        self.workdir = os.path.abspath(workdir)
        self.db_name = db_name
        self.db_path = os.path.join(self.workdir, db_name)
        self.port = None  # 由操作系统分配，因此多个服务端可以并行
        self.process = None
        os.makedirs(self.workdir, exist_ok=True)
        if fresh:
            shutil.rmtree(self.db_path, ignore_errors=True)

    def start(self):
        log_path = os.path.join(self.workdir, "server.log")
        with open(log_path, "a") as log:
            log_start = log.tell()
            self.process = subprocess.Popen([self.rmdb, self.db_name, "0"], cwd=self.workdir, stdout=log,
                                            stderr=subprocess.STDOUT)
        deadline = time.time() + 20
        while time.time() < deadline:
            exited = self.process.poll() is not None
            with open(log_path, errors="replace") as log:
                log.seek(log_start)
                match = re.search(r"Listening on port (\d+)\n", log.read())
            if match:
                self.port = int(match.group(1))
                return self
            if exited:
                raise RuntimeError("rmdb exited with %d, see server.log" % self.process.returncode)
            time.sleep(0.01)
        self.stop()
        raise RuntimeError("rmdb did not start")

    def stop(self):
        """发送SIGINT并等待正常退出，返回退出码"""
        if self.process is None:
            return 0
        if self.process.poll() is None:
            self.process.send_signal(signal.SIGINT)
            try:
                self.process.wait(30)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        code, self.process = self.process.returncode, None
        return code

    def client(self):
        return Client(self.port)

    def output(self):
        with open(os.path.join(self.db_path, "output.txt")) as f:
            return f.read()

    def __enter__(self):
        return self.start()

    def __exit__(self, *_):
        self.stop()
