"""从 CCPD 数据集中抽取校准图片和测试图片，并解析文件名中的标注。

用法：python ccpd.py 图片列表.txt 每类校准张数 每类测试张数 输出目录 [排除列表.txt]
图片列表每行一个路径，按所在目录（ccpd_base、ccpd_blur……）分类。输出 calibrate.txt 和 test.txt。
同一辆车会拍多张，按车牌号分组后再分配，保证两份列表里没有相同的车牌。
排除列表中出现过的车牌都不会被选中，例如挑选量化方案时已经用过的图片。
"""
import collections
import os
import random
import sys

import numpy as np

PROVINCES = "皖沪津渝冀晋蒙辽吉黑苏浙京闽赣鲁豫鄂湘粤桂琼川贵云藏陕甘青宁新警学O"
LETTERS = "ABCDEFGHJKLMNPQRSTUVWXYZO"
OTHERS = "ABCDEFGHJKLMNPQRSTUVWXYZ0123456789O"


def parse_name(path):
    """返回车牌号、框 [左, 上, 右, 下]、4 个角点（左上、右上、右下、左下）。没有车牌时返回 None。"""
    fields = os.path.splitext(os.path.basename(path))[0].split("-")
    if len(fields) < 5:
        return None
    box = [int(value) for point in fields[2].split("_") for value in point.split("&")]
    corners = [[int(value) for value in point.split("&")] for point in fields[3].split("_")]  # 从右下角开始，顺时针
    index = [int(value) for value in fields[4].split("_")]
    text = PROVINCES[index[0]] + LETTERS[index[1]] + "".join(OTHERS[i] for i in index[2:])
    return text, np.array(box, float), np.array([corners[2], corners[3], corners[0], corners[1]], float)


def category(path):
    """路径中最后一个以 ccpd_ 开头的目录，例如 ccpd_blur；新能源数据是 ccpd_green/test 这样的两层。"""
    folders = os.path.dirname(path).replace("\\", "/").split("/")
    return next((name for name in reversed(folders) if name.startswith("ccpd_")), folders[-1])


def split(paths, calibrate_count, test_count, excluded=(), seed=0):
    groups = collections.defaultdict(lambda: collections.defaultdict(list))
    for path in sorted(paths):
        label = parse_name(path)
        if label:
            groups[category(path)][label[0]].append(path)
    rng = random.Random(seed)
    calibrate, test = [], []
    used = {parse_name(path)[0]: "excluded" for path in excluded}  # 车牌号 -> 已经分给哪一份
    for name in sorted(groups):
        plates = sorted(groups[name])
        rng.shuffle(plates)
        chosen = {"calibrate": [], "test": []}
        for plate in plates:
            for part, count in (("calibrate", calibrate_count), ("test", test_count)):
                if len(chosen[part]) < count and used.get(plate, part) == part:
                    used[plate] = part
                    chosen[part].append(rng.choice(groups[name][plate]))  # 每个车牌只取一张
                    break
        calibrate += chosen["calibrate"]
        test += chosen["test"]
    return calibrate, test


def read_list(path):
    with open(path, encoding="utf-8") as file:
        return [line for line in file.read().split("\n") if line]


def main():
    if len(sys.argv) not in (5, 6):
        sys.exit(__doc__)
    excluded = read_list(sys.argv[5]) if len(sys.argv) == 6 else []
    parts = split(read_list(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3]), excluded)
    os.makedirs(sys.argv[4], exist_ok=True)
    for name, chosen in zip(("calibrate", "test"), parts):
        with open(os.path.join(sys.argv[4], name + ".txt"), "w", encoding="utf-8") as file:
            file.write("".join(path + "\n" for path in chosen))
        print(name, len(chosen), dict(collections.Counter(map(category, chosen))))


if __name__ == "__main__":
    main()
