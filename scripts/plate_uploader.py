#!/usr/bin/env python3
"""把识别到的车牌上传到后台。

用法：
  python3 scripts/plate_uploader.py --url http://<后台地址>:18080/VIID/MotorVehicles --device-id cam01
没有写 --url、--device-id 时使用环境变量 RECORD_APP_PLATE_UPLOAD_URL、RECORD_APP_DEVICE_ID，后者和录像水印上的编号相同。
安装开机自启后，由 body-camera-upload 服务运行，这两项写在 /etc/default/body-camera；没有写地址时直接退出，不算出错。

这是独立的程序，只读取录像目录中的 *_plates.jsonl，所以无论后台卡住、报错还是它自己退出，都不影响录像。
记录先存进本地的队列文件，收到后台的成功回复才删除：
  断网时留在队列里，恢复后按顺序补传，重试间隔逐渐加长；
  中途被结束或断电，重启后接着传。如果断在“后台已收到、还没收到回复”的时刻，会再传一次，后台按编号去重；
  队列超过上限时，先丢最早的未命中记录，命中名单的一直保留。
"""
import argparse
import datetime
import fcntl
import glob
import http.client
import json
import os
import signal
import sqlite3
import sys
import threading
import urllib.parse

DEFAULT_DEVICE_ID = "CAM-001"  # 与 config/ 中的 OSD_DEVICE_ID 相同
ROOT_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_DIR = os.path.join(ROOT_DIR, "media", "test_output")
BATCH = 50  # 连续发送这么多条之后，回头看一次有没有新记录
REJECTED = (400, 413, 422)  # 后台认为这一条的内容有问题，重传也没有用


def log(message):
    print("plate_uploader: " + message, flush=True)


def hand_over(paths):
    """以 root 运行时，把新建的文件交给项目目录的所有者，之后普通用户还能继续使用。"""
    if os.geteuid() != 0:
        return
    owner = os.stat(ROOT_DIR)
    for path in paths:
        try:
            os.chown(path, owner.st_uid, owner.st_gid, follow_symlinks=False)
        except OSError as error:
            log("cannot change the owner of %s: %s" % (path, error))


def to_message(record, device_id):
    """字段名参考 GA/T 1400 的机动车对象，但编号和颜色没有按标准编码，不能直接对接标准平台。"""
    pass_time = datetime.datetime.strptime(record["confirmed_at"], "%Y-%m-%dT%H:%M:%S%z").strftime("%Y%m%d%H%M%S")
    vehicle = {
        "MotorVehicleID": record["id"],
        "DeviceID": device_id,
        "PlateNo": record["plate"],
        "PlateColor": record.get("color", ""),
        "PassTime": pass_time,
        # 以下是自己加的
        "Recording": record.get("recording", ""),
        "VideoMs": record.get("video_ms", 0),
        "Hit": bool(record.get("hit")),
        "HitReason": record.get("reason", ""),
    }
    return {"MotorVehicleListObject": {"MotorVehicleObject": [vehicle]}}


class Queue:
    """待上传的记录，以及每个记录文件读到了哪里。两者在同一个事务里更新，所以不会漏读或重复读。"""

    def __init__(self, path, max_pending):
        self.db = sqlite3.connect(path)
        self.max_pending = max_pending
        self.seen = {}  # 没有变化的文件不用再打开
        with self.db:
            self.db.execute("PRAGMA synchronous = FULL")
            self.db.execute("CREATE TABLE IF NOT EXISTS files (name TEXT PRIMARY KEY, head BLOB, offset INTEGER)")
            self.db.execute("CREATE TABLE IF NOT EXISTS queue (seq INTEGER PRIMARY KEY AUTOINCREMENT, id TEXT UNIQUE,"
                            " hit INTEGER, rejected INTEGER DEFAULT 0, body TEXT)")

    def collect(self, folder, device_id):
        for path in sorted(glob.glob(os.path.join(glob.escape(folder), "*_plates.jsonl")), key=self.sort_key):
            try:
                info = os.stat(path)
                state = info.st_ino, info.st_size, info.st_mtime_ns
                if self.seen.get(path) != state:
                    self.read(path, device_id)
                    self.seen[path] = state
            except OSError as error:
                log("cannot read %s: %s" % (path, error))

    @staticmethod
    def sort_key(path):
        try:
            return os.stat(path).st_mtime_ns, path
        except OSError:
            return 0, path

    def read(self, path, device_id):
        name = os.path.basename(path)
        row = self.db.execute("SELECT head, offset FROM files WHERE name = ?", (name,)).fetchone()
        with open(path, "rb") as file:
            # 用同一个文件名重新录像时，第一行会不同，要从头读
            head = file.readline()
            offset = row[1] if row and row[0] == head and os.fstat(file.fileno()).st_size >= row[1] else 0
            file.seek(offset)
            data = file.read()
        data = data[:data.rfind(b"\n") + 1]  # 最后一行可能还没写完
        if not data:
            return
        with self.db:
            for line in data.splitlines():
                try:
                    record = json.loads(line.decode("utf-8"))
                    body = json.dumps(to_message(record, device_id), ensure_ascii=False)
                    values = str(record["id"]), int(bool(record.get("hit"))), body
                except (ValueError, KeyError, TypeError, AttributeError) as error:
                    log("bad record in %s ignored: %s" % (name, error))
                    continue
                self.db.execute("INSERT OR IGNORE INTO queue (id, hit, body) VALUES (?, ?, ?)", values)
            self.db.execute("INSERT OR REPLACE INTO files VALUES (?, ?, ?)", (name, head, offset + len(data)))
            self.trim()

    def trim(self):
        extra = self.db.execute("SELECT COUNT(*) FROM queue").fetchone()[0] - self.max_pending
        if extra > 0:
            dropped = self.db.execute("DELETE FROM queue WHERE seq IN (SELECT seq FROM queue WHERE hit = 0"
                                      " ORDER BY rejected DESC, seq LIMIT ?)", (extra,)).rowcount
            if dropped:
                log("queue is full, dropped %d oldest records without hits" % dropped)

    def next(self):
        return self.db.execute("SELECT seq, body FROM queue WHERE rejected = 0 ORDER BY seq LIMIT 1").fetchone()

    def remove(self, seq):
        with self.db:
            self.db.execute("DELETE FROM queue WHERE seq = ?", (seq,))

    def reject(self, seq):
        with self.db:
            self.db.execute("UPDATE queue SET rejected = 1 WHERE seq = ?", (seq,))

    def pending(self):
        return self.db.execute("SELECT COUNT(*) FROM queue WHERE rejected = 0").fetchone()[0]


class Sender:
    def __init__(self, url, timeout):
        parts = urllib.parse.urlsplit(url)
        if parts.scheme not in ("http", "https") or not parts.hostname or not parts.hostname.isascii():
            raise ValueError("bad url: " + url)
        self.connection_type = http.client.HTTPSConnection if parts.scheme == "https" else http.client.HTTPConnection
        self.host = parts.hostname
        self.port = parts.port
        self.path = (parts.path or "/") + ("?" + parts.query if parts.query else "")
        self.timeout = timeout

    def send(self, body):
        """返回 HTTP 状态码。连不上、超时或回复不完整时抛出 OSError 或 HTTPException。"""
        connection = self.connection_type(self.host, self.port, timeout=self.timeout)
        try:
            connection.request("POST", self.path, body.encode("utf-8"), {"Content-Type": "application/json; charset=utf-8"})
            response = connection.getresponse()
            response.read(65536)
            return response.status
        finally:
            connection.close()


def upload(queue, sender, stop):
    """按顺序发送一批。返回 False 表示要过一会儿再试。"""
    for _ in range(BATCH):
        item = queue.next()
        if item is None or stop.is_set():
            return True
        seq, body = item
        try:
            status = sender.send(body)
        except (OSError, http.client.HTTPException) as error:
            log("upload failed, %d pending: %s" % (queue.pending(), error or type(error).__name__))
            return False
        if 200 <= status < 300:
            queue.remove(seq)
        elif status in REJECTED:
            log("server rejected a record with status %d, kept in the queue file but not sent again" % status)
            queue.reject(seq)
        else:
            log("upload failed, %d pending: status %d" % (queue.pending(), status))
            return False
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--url", default=os.environ.get("RECORD_APP_PLATE_UPLOAD_URL", "").strip(),
                        help="后台地址，默认取自环境变量 RECORD_APP_PLATE_UPLOAD_URL")
    parser.add_argument("--device-id", default=os.environ.get("RECORD_APP_DEVICE_ID") or DEFAULT_DEVICE_ID,
                        help="设备编号，后台用它区分是哪台记录仪。默认取自环境变量 RECORD_APP_DEVICE_ID")
    parser.add_argument("--dir", default=DEFAULT_DIR, help="录像目录")
    parser.add_argument("--queue", help="队列文件，默认是录像目录中的 plate_upload.db")
    parser.add_argument("--max-pending", type=int, default=10000, help="队列最多保留多少条，默认 10000")
    parser.add_argument("--timeout", type=float, default=5, help="后台这么多秒没有反应就算失败，默认 5")
    parser.add_argument("--retry-min", type=float, default=1, help="第一次失败后等多少秒再试，之后每次加倍，默认 1")
    parser.add_argument("--retry-max", type=float, default=60, help="最多等多少秒，默认 60")
    parser.add_argument("--interval", type=float, default=1, help="每隔多少秒看一次有没有新记录，默认 1")
    parser.add_argument("--once", action="store_true", help="传完现有的记录就退出，传不完时返回 1")
    args = parser.parse_args()
    if not args.url:
        log("no server address, nothing to do; set RECORD_APP_PLATE_UPLOAD_URL or --url")
        return 0
    try:
        sender = Sender(args.url, args.timeout)
    except ValueError as error:
        parser.error(str(error))

    stop = threading.Event()
    for number in (signal.SIGINT, signal.SIGTERM):
        signal.signal(number, lambda *_: stop.set())

    path = args.queue or os.path.join(args.dir, "plate_upload.db")
    folder = os.path.dirname(os.path.abspath(path))
    created = [name for name in (folder, path, path + ".lock") if not os.path.exists(name)]
    os.makedirs(folder, exist_ok=True)
    lock = open(path + ".lock", "w")  # 退出时由系统释放
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        log("already running with queue " + path)
        return 1
    queue = Queue(path, args.max_pending)
    hand_over(created)
    log("uploading %s, %d pending" % (args.dir, queue.pending()))

    retry = args.retry_min
    wait = 0.0  # 离下一次上传还有多久
    while not stop.is_set():
        try:
            queue.collect(args.dir, args.device_id)
            if wait <= 0:
                if upload(queue, sender, stop):
                    retry = args.retry_min
                elif args.once:
                    return 1
                else:
                    wait = retry
                    retry = min(retry * 2, args.retry_max)
            if wait <= 0 and queue.pending():
                continue
        except sqlite3.OperationalError as error:  # 例如磁盘已满：事务会撤销，过一会儿再来
            log("queue error: %s" % error)
            if args.once:
                return 1
        if args.once:
            return 0
        pause = min(args.interval, wait) if wait > 0 else args.interval
        stop.wait(pause)
        wait -= pause
    log("stopped, %d pending" % queue.pending())
    return 0


if __name__ == "__main__":
    sys.exit(main())
