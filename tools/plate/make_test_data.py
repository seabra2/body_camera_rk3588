"""生成 C++ 单元测试的对照数据：python make_test_data.py ../../tests/fixtures/plate_reference.txt

输入是随机造的模型输出，结果由 plate_pipeline.py 算出。tests/test_plate.cpp 用同样的输入计算后逐项比较。
改动 plate_pipeline.py 后要重新生成。每行第一个词说明内容，其余是数值。
"""
import sys

import cv2
import numpy as np

import plate_pipeline as pipeline

INFO = {"strides": [8, 16, 32], "anchors": [[[4, 5], [8, 10], [13, 16]], [[23, 29], [43, 55], [73, 105]],
                                            [[146, 217], [231, 300], [335, 433]]], "values_per_box": 15}
SOURCE = (1920, 1080)


def numbers(values):
    return " ".join("%.6g" % value for value in np.ravel(values))


def decode_case(rng, count):
    boxes = [np.zeros((1, 21, size, size)) for size in (80, 40, 20)]
    corners = [np.zeros((1, 24, size, size)) for size in (80, 40, 20)]
    lines = ["decode"]
    for _ in range(count):
        scale, anchor = rng.randint(3), rng.randint(3)
        size = boxes[scale].shape[2]
        row, column = rng.randint(size), rng.randint(size)
        for copy in range(2):  # 旁边的格子也检测到同一个车牌，应当只留一个
            box = np.concatenate((rng.uniform(0.2, 0.8, 2), rng.uniform(0.3, 0.7, 2), rng.uniform(0.4, 1, 1), rng.uniform(0, 1, 2)))
            corner = np.array([-1, -.5, 1, -.5, 1, .5, -1, .5]) + rng.uniform(-0.3, 0.3, 8)
            x = min(column + copy, size - 1)
            boxes[scale][0, anchor * 7:anchor * 7 + 7, row, x] = box
            corners[scale][0, anchor * 8:anchor * 8 + 8, row, x] = corner
            lines.append("cell %d %d %d %d %s" % (scale, anchor, row, x, numbers(np.concatenate((box, corner)))))
    outputs = [output for pair in zip(boxes, corners) for output in pair]
    for score, kind, box, points in pipeline.decode(outputs, INFO, 640 / SOURCE[0], 0, 140)[:8]:
        lines.append("plate %s" % numbers([score, kind, *box, *np.ravel(points)]))
    return lines


def test_image():
    """与 test_plate.cpp 中的画面相同。返回 BGR。"""
    x, y = np.meshgrid(np.arange(SOURCE[0]), np.arange(SOURCE[1]))
    luma = np.floor(126 + 60 * np.sin(x / 9) + 40 * np.cos(y / 7) + 0.5)
    half_x, half_y = np.meshgrid(np.arange(SOURCE[0] // 2), np.arange(SOURCE[1] // 2))
    u = np.floor(128 + 40 * np.sin(half_x / 23) + 0.5).astype(np.float32)
    v = np.floor(128 + 40 * np.cos(half_y / 19) + 0.5).astype(np.float32)
    u, v = (cv2.resize(plane, SOURCE, interpolation=cv2.INTER_LINEAR) - 128 for plane in (u, v))
    scaled = 298 * (luma - 16)
    bgr = np.stack((scaled + 516 * u, scaled - 100 * u - 208 * v, scaled + 409 * v), 2) / 256
    return np.clip(np.round(bgr), 0, 255).astype(np.uint8)


def crop_case(image, corners, double):
    plate = pipeline.crop_plate(image, np.array(corners, float).reshape(4, 2), double)
    return ["crop %d %s" % (double, numbers(corners)), "pixels %s" % numbers(plate[4::8, 4::8])]


def read_case(rng, characters, color):
    scores = rng.uniform(-3, 3, (1, 21, len(pipeline.CHARACTERS)))
    for position in range(21):
        scores[0, position, characters[position] if position < len(characters) else 0] = rng.uniform(4, 12)
    colors = rng.uniform(-3, 3, 5)
    colors[color] = 4
    scores, colors = scores.astype(np.float32).round(3), colors.astype(np.float32).round(3)
    text, confidence, name = pipeline.read_plate(scores, colors)
    return ["scores %s" % numbers(scores), "colors %s" % numbers(colors), "text %.6f %s %s" % (confidence, name, text or "-")]


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    rng = np.random.RandomState(0)
    lines = ["# 由 tools/plate/make_test_data.py 生成，不要手工修改"]
    for count in (0, 1, 3, 6, 30):
        lines += decode_case(rng, count)
    image = test_image()
    for corners in ([600, 400, 820, 400, 820, 470, 600, 470],      # 端正
                    [300, 300, 460, 340, 455, 395, 295, 350],      # 倾斜
                    [1000, 500, 1090, 470, 1095, 510, 1004, 548],  # 较小、反方向倾斜
                    [1500, 600, 1800, 640, 1780, 760, 1510, 690],  # 侧面看，左右不一样高
                    [-20, 1000, 200, 1010, 200, 1090, -20, 1080]):  # 一部分在画面外
        for double in (False, True):
            lines += crop_case(image, corners, double)
    for characters, color in (([0, 1, 1, 0, 52, 0, 43, 43, 0, 43, 44, 0, 45, 45, 0, 46, 0], 1), ([], 0),
                              (rng.randint(0, 78, 21).tolist(), 4), (rng.randint(0, 78, 21).tolist(), 2)):
        lines += read_case(rng, characters, color)
    with open(sys.argv[1], "w", encoding="utf-8", newline="\n") as file:
        file.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
