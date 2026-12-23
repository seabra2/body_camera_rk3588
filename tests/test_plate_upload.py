#!/usr/bin/env python3
"""车牌上传的测试：断网补传、后台出错或卡住、上传程序被强制结束、队列满。在本机启动真实的测试后台，不需要开发板。"""
import importlib.util
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock
import urllib.error
import urllib.parse
import urllib.request

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.join(ROOT, "tools"))
import plate_server  # noqa: E402

UPLOADER = os.path.join(ROOT, "scripts", "plate_uploader.py")


class FaultyHandler(plate_server.Handler):
    """按 server.fault 模拟各种故障。"""

    def log_message(self, *args):
        pass

    def do_POST(self):
        self.server.requests.append(time.monotonic())
        fault = self.server.fault
        if isinstance(fault, int):
            self.rfile.read(int(self.headers["Content-Length"]))
            self.send_response(fault)
            self.send_header("Location", "/plates")  # 跟着跳转会得到 200，但记录并没有存下
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif fault == "hang":
            self.server.released.wait(30)
            self.close_connection = True
        else:
            if fault == "slow":
                time.sleep(0.01)
            super().do_POST()

    def reply(self, status, data):
        if self.server.fault == "lost_reply":  # 已经存下，但回复没有送到
            self.close_connection = True
            return
        super().reply(status, data)


def record(number, hit=False):
    return {"id": "id-%05d" % number, "plate": "京A%05d" % number, "color": "蓝色", "double_line": False, "score": 0.95,
            "confirmed_at": "2026-12-23T10:00:00+0800", "recording": "a.mp4", "video_ms": number * 10, "hit": hit,
            "reason": "模拟：套牌" if hit else ""}


class UploadTest(unittest.TestCase):
    def setUp(self):
        # 每条记录都要写盘，磁盘忙时一次可能要几秒，会被当成断网。所以尽量放在内存里
        folder = tempfile.TemporaryDirectory(dir="/dev/shm" if os.access("/dev/shm", os.W_OK) else None)
        self.addCleanup(folder.cleanup)
        self.dir = folder.name
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            self.port = probe.getsockname()[1]
        self.server = None
        self.requests = []

    def start_server(self, fault=None):
        server = plate_server.Server("127.0.0.1", self.port, os.path.join(self.dir, "server.db"), FaultyHandler)
        server.requests = self.requests
        server.released = threading.Event()
        server.fault = fault
        thread = threading.Thread(target=server.serve_forever, args=(0.02,))
        thread.start()

        def stop():
            server.released.set()
            server.shutdown()
            thread.join()
            server.server_close()
        self.addCleanup(stop)
        self.server = server
        return server

    def write(self, numbers, name="a", hits=(), tail=""):
        with open(os.path.join(self.dir, name + "_plates.jsonl"), "a", encoding="utf-8") as file:
            for number in numbers:
                file.write(json.dumps(record(number, number in hits), ensure_ascii=False) + "\n")
            file.write(tail)

    def url(self):
        return "http://127.0.0.1:%d/VIID/MotorVehicles" % self.port

    def uploader(self, *args, device=("--device-id", "cam01"), env=None, url=None):
        url = ("--url", self.url()) if url is None else url
        command = [sys.executable, UPLOADER, *url, *device,
                   "--dir", self.dir, "--interval", "0.05", "--retry-min", "0.05", "--retry-max", "0.3",
                   "--timeout", "5"]
        process = subprocess.Popen(command + list(args), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   env={**os.environ, **(env or {})})

        def stop():
            if process.poll() is None:
                process.kill()
            process.wait()
            process.stdout.close()
        self.addCleanup(stop)
        return process

    def run_once(self, *args, **options):
        process = self.uploader("--once", *args, **options)
        output = process.communicate(timeout=20)[0].decode()
        return process.returncode, output

    def received(self):
        """后台存下的编号，按到达顺序。"""
        with self.server.store.lock:
            return [row[0] for row in self.server.store.db.execute("SELECT MotorVehicleID FROM plates ORDER BY seq")]

    def wait_for(self, condition, timeout=20):
        deadline = time.monotonic() + timeout
        while not condition() and time.monotonic() < deadline:
            time.sleep(0.02)
        self.assertTrue(condition())

    def ids(self, numbers):
        return [record(number)["id"] for number in numbers]

    def test_offline_then_recover(self):
        self.write(range(100))
        process = self.uploader()
        time.sleep(1.0)
        self.write(range(100, 150))  # 断网期间继续产生
        time.sleep(0.3)
        self.start_server()
        self.wait_for(lambda: len(self.received()) == 150)
        self.write(range(150, 160))
        self.write(range(160, 170), name="b")  # 又录了一段
        self.wait_for(lambda: len(self.received()) == 170)
        self.assertEqual(self.received(), self.ids(range(170)))
        self.assertEqual(len(self.requests), 170)  # 没有多余的重传
        process.send_signal(signal.SIGTERM)
        self.assertEqual(process.wait(5), 0)

    def test_killed_while_uploading(self):
        self.start_server("slow")
        self.write(range(300), hits=range(0, 300, 7))
        kills = 0
        while len(self.received()) < 300 and kills < 50:
            process = self.uploader()
            before = len(self.received())
            self.wait_for(lambda: len(self.received()) >= min(300, before + 40))
            process.kill()  # SIGKILL，来不及做任何收尾
            process.wait()
            kills += 1
        self.assertGreaterEqual(kills, 5)
        self.server.fault = None
        self.assertEqual(self.run_once()[0], 0)
        self.assertEqual(self.received(), self.ids(range(300)))

    def test_lost_reply(self):
        self.start_server("lost_reply")
        self.write(range(5))
        self.assertEqual(self.run_once()[0], 1)
        self.server.fault = None
        self.assertEqual(self.run_once()[0], 0)
        self.assertEqual(self.received(), self.ids(range(5)))
        self.assertEqual(len(self.requests), 6)  # 第一条传了两次，只存一条

    def test_server_errors(self):
        self.start_server()
        self.write(range(3))
        for fault in (500, 503, 404, 302):
            self.server.fault = fault
            code, output = self.run_once()
            self.assertEqual(code, 1)
            self.assertIn("3 pending: status %d" % fault, output)
        self.server.fault = "hang"
        start = time.monotonic()
        self.assertEqual(self.run_once("--timeout", "0.5")[0], 1)
        self.assertLess(time.monotonic() - start, 5)
        self.server.fault = None
        self.assertEqual(self.run_once()[0], 0)
        self.assertEqual(self.received(), self.ids(range(3)))

    def test_retry_slows_down(self):
        self.start_server(500)
        self.write(range(1))
        self.uploader()
        self.wait_for(lambda: len(self.requests) >= 7)
        gaps = [b - a for a, b in zip(self.requests, self.requests[1:])]
        self.assertLess(gaps[0], min(gaps[3:]))
        self.assertGreater(min(gaps[3:]), 0.25)
        self.server.fault = None
        self.wait_for(lambda: self.received() == self.ids(range(1)))

    def test_rejected_record_does_not_block(self):
        self.start_server(400)
        self.write(range(1))
        self.assertEqual(self.run_once()[0], 0)
        self.server.fault = None
        self.write(range(1, 4))
        self.assertEqual(self.run_once()[0], 0)
        self.assertEqual(self.received(), self.ids(range(1, 4)))

    def test_queue_limit(self):
        self.write(range(100), hits=(0, 1, 50))
        code, output = self.run_once("--max-pending", "20")
        self.assertEqual(code, 1)
        self.assertIn("dropped 80 oldest", output)
        self.start_server()
        self.assertEqual(self.run_once("--max-pending", "20")[0], 0)
        self.assertEqual(self.received(), self.ids([0, 1, 50] + list(range(83, 100))))

        # 全是命中的，超过上限也不丢
        self.server.fault = 500
        self.write(range(200, 230), hits=range(200, 230))
        self.assertEqual(self.run_once("--max-pending", "20")[0], 1)
        self.server.fault = None
        self.assertEqual(self.run_once("--max-pending", "20")[0], 0)
        self.assertEqual(self.received()[-30:], self.ids(range(200, 230)))

    def test_damaged_and_replaced_files(self):
        self.start_server()
        line = json.dumps(record(2), ensure_ascii=False) + "\n"
        self.write(range(2), tail="{bad json}\n[1]\n{\"id\": \"x\"}\n" + line[:30])
        code, output = self.run_once()
        self.assertEqual((code, output.count("ignored")), (0, 3))
        self.assertEqual(self.received(), self.ids(range(2)))
        self.write((), tail=line[30:])  # 没写完的一行补全了
        self.assertEqual(self.run_once()[0], 0)
        self.assertEqual(self.received(), self.ids(range(3)))

        # 同名文件重新录：无论比原来长还是短，都从头读
        path = os.path.join(self.dir, "a_plates.jsonl")
        for numbers in (range(10, 30), range(40, 41)):
            os.unlink(path)
            self.write(numbers)
            self.assertEqual(self.run_once()[0], 0)
            self.assertEqual(self.received()[-len(numbers):], self.ids(numbers))

    def test_device_id(self):
        """没有写 --device-id 时和录像水印用同一个编号。"""
        self.start_server()
        for number, (device, value) in enumerate((((), "JJ-9"), ((), ""), (("--device-id", "cam02"), "JJ-9"))):
            self.write((number,))
            self.assertEqual(self.run_once(device=device, env={"RECORD_APP_DEVICE_ID": value})[0], 0)
        with self.server.store.lock:
            rows = self.server.store.db.execute("SELECT DeviceID FROM plates ORDER BY seq").fetchall()
        self.assertEqual([row[0] for row in rows], ["JJ-9", "CAM-001", "cam02"])

    def test_url_from_environment(self):
        """由 systemd 启动时地址来自设置文件。没有填就正常退出，写错时返回 2，两种情况都不再重启。"""
        self.start_server()
        self.write(range(2))
        for value in ("", " "):
            process = self.uploader(url=(), env={"RECORD_APP_PLATE_UPLOAD_URL": value})
            self.assertIn(b"no server address", process.communicate(timeout=20)[0])
            self.assertEqual(process.returncode, 0)
        for value in ("127.0.0.1:18080", "http://<服务器IP>:18080/x", "http://a:port/"):
            process = self.uploader(url=(), env={"RECORD_APP_PLATE_UPLOAD_URL": value})
            self.assertIn(b"usage", process.communicate(timeout=20)[0])
            self.assertEqual(process.returncode, 2)
        self.assertFalse(os.path.exists(os.path.join(self.dir, "plate_upload.db")))
        self.assertEqual(self.run_once(url=(), env={"RECORD_APP_PLATE_UPLOAD_URL": self.url()})[0], 0)
        self.assertEqual(self.received(), self.ids(range(2)))

    def test_root_hands_over_queue(self):
        """以 root 运行时，新建的队列文件交给项目目录的所有者；已有的文件不改。"""
        spec = importlib.util.spec_from_file_location("plate_uploader", UPLOADER)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        self.start_server()
        folder = os.path.join(self.dir, "new")
        database = os.path.join(folder, "plate_upload.db")
        argv = [UPLOADER, "--url", self.url(), "--dir", folder, "--once"]
        for expected in ([folder, database, database + ".lock"], []):
            with mock.patch("os.geteuid", return_value=0), mock.patch("os.chown") as chown, \
                    mock.patch("signal.signal"), mock.patch("sys.argv", argv):
                self.assertEqual(module.main(), 0)
            owner = os.stat(os.path.dirname(os.path.dirname(UPLOADER)))
            self.assertEqual([call[0] for call in chown.call_args_list],
                             [(path, owner.st_uid, owner.st_gid) for path in expected])

    def test_only_one_uploader(self):
        process = self.uploader()
        self.wait_for(lambda: os.path.exists(os.path.join(self.dir, "plate_upload.db")))
        self.assertIn("already running", self.run_once()[1])
        self.assertIsNone(process.poll())

    def test_server_query(self):
        self.start_server()
        self.write((1, 2, 12), hits=(12,))
        self.assertEqual(self.run_once()[0], 0)

        def get(path):
            with urllib.request.urlopen("http://127.0.0.1:%d%s" % (self.port, path), timeout=5) as response:
                return json.loads(response.read().decode())
        found = get("/plates?plate=" + urllib.parse.quote("京A00012"))
        self.assertEqual(found, [{"MotorVehicleID": "id-00012", "DeviceID": "cam01", "PlateNo": "京A00012",
                                  "PlateColor": "蓝色", "PassTime": "20261223100000", "Recording": "a.mp4", "VideoMs": 120,
                                  "Hit": 1, "HitReason": "模拟：套牌"}])
        self.assertEqual(len(get("/plates?plate=0001")), 2)  # 京A00012 和 京A00001
        self.assertEqual([v["PlateNo"] for v in get("/plates")], ["京A00012", "京A00002", "京A00001"])
        self.assertEqual(get("/plates?plate=" + urllib.parse.quote("' OR 1=1 --")), [])
        for body in (b"", b"[]", b"{}", b'{"MotorVehicleListObject":{"MotorVehicleObject":[{"PlateNo":"x"}]}}', b"\xff"):
            request = urllib.request.Request("http://127.0.0.1:%d/VIID/MotorVehicles" % self.port, data=body)
            with self.assertRaises(urllib.error.HTTPError) as caught:
                urllib.request.urlopen(request, timeout=5)
            self.assertEqual(caught.exception.code, 400)
            caught.exception.close()


if __name__ == "__main__":
    unittest.main()
