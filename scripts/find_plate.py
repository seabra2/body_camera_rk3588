#!/usr/bin/env python3
"""查找车牌在哪个录像文件的第几秒。

用法：
  python3 scripts/find_plate.py                     列出全部车牌
  python3 scripts/find_plate.py 京A12345            只查一个车牌，也可以只写一部分，例如 12345
  python3 scripts/find_plate.py --hits              只列出命中名单的
  python3 scripts/find_plate.py 京A12345 --dir <录像目录>

录像程序把车牌写在录像旁边的 xxx_plates.jsonl 中，时间从录像开头算起；ffmpeg 每写完一段，
把它的起止时间写到 xxx_segments.csv。最后一段或断电时没写进去的，用 ffprobe 读取前面几段的时长推算。
"""
import argparse
import csv
import glob
import json
import os
import re
import subprocess
import sys

DEFAULT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "media", "test_output")


def duration(path):
    """文件的时长（秒），读不出来时返回 None。分片 MP4 的头里没有时长，要看最后一帧。"""
    command = ["ffprobe", "-v", "error", "-select_streams", "v:0", "-of", "csv=p=0", "-show_entries",
               "packet=pts_time,duration_time", path]
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, check=False)
    ends = []
    for line in result.stdout.decode().split():
        pts, length = (line.split(",") + ["0"])[:2]
        try:
            ends.append(float(pts) + float(length))
        except ValueError:
            continue
    return max(ends) if ends else None


def segment_index(name):
    match = re.search(r"_part(\d{3,})\.mp4$", name)
    return int(match.group(1)) if match else None


def read_segments(path):
    """返回 {分段编号: (开始秒, 结束秒)}。没有文件或最后一行不完整时，只返回读得出来的部分。"""
    segments = {}
    try:
        with open(path, encoding="utf-8", newline="") as file:
            for row in csv.reader(file):
                try:
                    segments[segment_index(row[0])] = float(row[1]), float(row[2])
                except (IndexError, ValueError):
                    continue
    except OSError:
        pass
    segments.pop(None, None)
    return segments


def locate(folder, recording, seconds):
    """把录像中的时刻换算成 (文件, 秒数)。找不到时返回 (原因, None)。"""
    stem = os.path.join(folder, os.path.splitext(recording)[0])
    if os.path.isfile(stem + ".mp4"):
        return stem + ".mp4", seconds
    listed = read_segments(stem + "_segments.csv")
    start = 0.0
    index = 0
    while True:
        path = "%s_part%03d.mp4" % (stem, index)
        following = "%s_part%03d.mp4" % (stem, index + 1)
        end = None
        if index in listed:
            start, end = listed[index]
        elif os.path.exists(following):
            length = duration(path) if os.path.exists(path) else None
            if length is None:
                return "缺少分段的时间，无法换算", None
            end = start + length
        if end is None or seconds < end:
            return (path, max(0.0, seconds - start)) if os.path.exists(path) else ("录像文件已经不在", None)
        start = end
        index += 1


def read_records(folder):
    for path in sorted(glob.glob(os.path.join(glob.escape(folder), "*_plates.jsonl"))):
        with open(path, encoding="utf-8", errors="replace") as file:
            for line in file:
                try:
                    record = json.loads(line)
                    record["recording"], record["video_ms"], record["plate"]
                except (ValueError, KeyError, TypeError):
                    continue  # 断电时最后一行可能不完整
                yield record


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("plate", nargs="?", default="")
    parser.add_argument("--dir", default=DEFAULT_DIR)
    parser.add_argument("--hits", action="store_true")
    args = parser.parse_args()

    found = 0
    for record in read_records(args.dir):
        if args.plate not in record["plate"] or (args.hits and not record.get("hit")):
            continue
        found += 1
        path, seconds = locate(args.dir, record["recording"], record["video_ms"] / 1000)
        place = path if seconds is None else "%s 第 %.2f 秒" % (os.path.normpath(path), seconds)
        hit = "  [命中：%s]" % (record.get("reason") or "未写原因") if record.get("hit") else ""
        print("%s  %s %s  %s%s" % (record.get("confirmed_at", ""), record["plate"], record.get("color", ""), place, hit))
    if not found:
        print("没有找到", file=sys.stderr)
    return 0 if found else 1


if __name__ == "__main__":
    sys.exit(main())
