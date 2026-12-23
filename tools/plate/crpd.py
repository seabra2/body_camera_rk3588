"""解析 CRPD 数据集的标注，挑选含黄牌的图片。

用法：python crpd.py CRPD目录 每类校准张数 每类测试张数 输出目录
某一类数量不足时，最多拿五分之一做校准，其余用来测试。
先用 fetch_crpd.py 下载标注。单层黄牌、双层黄牌分别挑选，输出 calibrate.txt 和 test.txt，再用 fetch_crpd.py 下载图片。
"""
import collections
import glob
import os
import random
import re
import sys

import numpy as np

import ccpd
from plate_pipeline import CHARACTERS

TYPES = ("蓝牌", "单层黄牌", "双层黄牌", "白牌")
YELLOW = (1, 2)
BROKEN = ("CRPD_multi/val/labels/47_0076.txt",)  # 数据集里的原图就是坏的，车牌处是一片灰色

Plate = collections.namedtuple("Plate", "category text corners double")


def sort_corners(points):
    """按左上、右上、右下、左下排列。"""
    points = np.array(points, float).reshape(4, 2)
    total, difference = points.sum(1), points[:, 1] - points[:, 0]
    return points[[total.argmin(), difference.argmin(), total.argmax(), difference.argmax()]]


def parse_label(path):
    """返回一张图片中的全部车牌。每行是 8 个坐标、类型、车牌号。"""
    plates = []
    with open(path, encoding="utf-8-sig") as file:
        for line in file:
            fields = [field for field in re.split(r"[,\s]+", line.strip()) if field]
            if len(fields) == 10:
                kind = int(fields[8])
                plates.append(Plate(TYPES[kind], fields[9], sort_corners(fields[:8]), kind == 2))
    return plates


def read_plates(path):
    """返回图片中标注的车牌，CRPD 和 CCPD 的图片都可以。CCPD 用目录名作类别。"""
    if os.path.basename(os.path.dirname(path)) == "images":
        folder = os.path.dirname(os.path.dirname(path))
        return parse_label(os.path.join(folder, "labels", os.path.basename(path)[:-3] + "txt"))
    text, _, corners = ccpd.parse_name(path)
    return [Plate(ccpd.category(path), text, corners, False)]


def readable(plate):
    """车牌号完整，且识别模型的字符表里都有。"""
    return 7 <= len(plate.text) <= 8 and all(character in CHARACTERS[1:] for character in plate.text)


def image_path(label):
    return label.replace("labels", "images")[:-3] + "jpg"


def choose(labels, calibrate_count, test_count, seed=0):
    """labels：标注路径 -> 车牌列表。任何一个车牌都不会同时出现在两份图片里。"""
    order = sorted(labels)
    random.Random(seed).shuffle(order)
    parts, owner = {"calibrate": [], "test": []}, {}  # owner：车牌号 -> 分给了哪一份
    for kind in YELLOW:
        counts = dict.fromkeys(parts, 0)
        usable = [path for path in order if any(plate.category == TYPES[kind] for plate in labels[path])
                  and all(map(readable, labels[path])) and not path.replace(os.sep, "/").endswith(BROKEN)]
        for path in usable:
            plates = labels[path]
            if any(plate.text in owner for plate in plates if plate.category == TYPES[kind]):
                continue
            for part, limit in (("calibrate", min(calibrate_count, len(usable) // 5)), ("test", test_count)):
                if counts[part] < limit and all(owner.get(plate.text, part) == part for plate in plates):
                    owner.update((plate.text, part) for plate in plates)
                    parts[part].append(path)
                    counts[part] += 1
                    break
    return parts


def main():
    if len(sys.argv) != 5:
        sys.exit(__doc__)
    paths = glob.glob(os.path.join(os.path.abspath(sys.argv[1]), "CRPD_*", "*", "labels", "*.txt"))
    labels = {path: parse_label(path) for path in paths}
    plates = [plate for found in labels.values() for plate in found]
    print("全部标注：%d 张图，车牌" % len(labels), dict(collections.Counter(plate.category for plate in plates)))
    os.makedirs(sys.argv[4], exist_ok=True)
    for name, chosen in choose(labels, int(sys.argv[2]), int(sys.argv[3])).items():
        with open(os.path.join(sys.argv[4], name + ".txt"), "w", encoding="utf-8") as file:
            file.write("".join(image_path(path) + "\n" for path in chosen))
        print(name, len(chosen), "张图，车牌", dict(collections.Counter(plate.category for path in chosen for plate in labels[path])))


if __name__ == "__main__":
    main()
