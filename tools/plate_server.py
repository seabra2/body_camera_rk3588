#!/usr/bin/env python3
"""测试用的车牌接收后台，配合 scripts/plate_uploader.py 使用。没有登录验证，只在自己的局域网里用。

用法：
  python3 tools/plate_server.py --db plates.db                  只有本机能访问
  python3 tools/plate_server.py --db plates.db --bind 0.0.0.0   开发板也能访问

接口：
  POST /VIID/MotorVehicles     接收记录，编号相同的只存一次
  GET  /plates?plate=京A12345  按车牌号查询，可以只写一部分；不写 plate 时返回最近 100 条
"""
import argparse
import json
import sqlite3
import threading
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

MAX_BODY = 1024 * 1024
COLUMNS = ("MotorVehicleID", "DeviceID", "PlateNo", "PlateColor", "PassTime", "Recording", "VideoMs", "Hit", "HitReason")


class Store:
    def __init__(self, path):
        self.lock = threading.Lock()
        self.db = sqlite3.connect(path, check_same_thread=False)
        with self.db:
            self.db.execute("CREATE TABLE IF NOT EXISTS plates (seq INTEGER PRIMARY KEY AUTOINCREMENT,"
                            " MotorVehicleID TEXT UNIQUE, DeviceID TEXT, PlateNo TEXT, PlateColor TEXT, PassTime TEXT,"
                            " Recording TEXT, VideoMs INTEGER, Hit INTEGER, HitReason TEXT)")

    def add(self, vehicles):
        """要么全部存下，要么都不存。返回新增的条数。"""
        rows = [tuple(vehicle.get(name) for name in COLUMNS) for vehicle in vehicles]
        with self.lock, self.db:
            before = self.db.total_changes
            self.db.executemany("INSERT INTO plates (%s) VALUES (%s) ON CONFLICT (MotorVehicleID) DO NOTHING"
                                % (", ".join(COLUMNS), ", ".join("?" * len(COLUMNS))), rows)
            return self.db.total_changes - before

    def find(self, plate):
        with self.lock:
            rows = self.db.execute("SELECT %s FROM plates WHERE instr(PlateNo, ?) > 0 OR ? = '' ORDER BY seq DESC LIMIT 100"
                                   % ", ".join(COLUMNS), (plate, plate)).fetchall()
        return [dict(zip(COLUMNS, row)) for row in rows]


def parse(body):
    """取出请求中的车辆列表，格式不对时抛出 ValueError。"""
    try:
        vehicles = json.loads(body.decode("utf-8"))["MotorVehicleListObject"]["MotorVehicleObject"]
        valid = isinstance(vehicles, list) and all(
            isinstance(v, dict) and v.get("MotorVehicleID") and v.get("PlateNo")
            and all(v.get(name) is None or isinstance(v[name], (str, int)) for name in COLUMNS) for v in vehicles)
    except (KeyError, TypeError) as error:
        raise ValueError("missing field: %s" % error) from error
    if not valid:
        raise ValueError("bad vehicle")
    return vehicles


class Handler(BaseHTTPRequestHandler):
    def reply(self, status, data):
        body = json.dumps(data, ensure_ascii=False).encode("utf-8")
        try:
            self.send_response(status)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        except ConnectionError:  # 对方已经断开，没收到回复会重传
            self.close_connection = True

    def do_POST(self):
        if urllib.parse.urlsplit(self.path).path != "/VIID/MotorVehicles":
            self.reply(404, {"error": "not found"})
            return
        try:
            length = int(self.headers.get("Content-Length", ""))
            if not 0 <= length <= MAX_BODY:
                raise ValueError("bad length")
            vehicles = parse(self.rfile.read(length))
        except ValueError as error:
            self.reply(400, {"error": str(error)})
            return
        added = self.server.store.add(vehicles)  # 存好了才回复成功
        self.reply(200, {"received": len(vehicles), "added": added})

    def do_GET(self):
        url = urllib.parse.urlsplit(self.path)
        if url.path != "/plates":
            self.reply(404, {"error": "not found"})
            return
        self.reply(200, self.server.store.find(urllib.parse.parse_qs(url.query).get("plate", [""])[0]))


class Server(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, bind, port, db, handler=Handler):
        self.store = Store(db)
        super().__init__((bind, port), handler)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--db", required=True, help="保存记录的 sqlite 文件")
    parser.add_argument("--bind", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=18080)
    args = parser.parse_args()
    server = Server(args.bind, args.port, args.db)
    print("plate_server: listening on http://%s:%d" % (args.bind, server.server_port), flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
