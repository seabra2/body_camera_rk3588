"""把校准图片（CCPD 或 CRPD）处理成两个模型的输入尺寸，供 INT8 量化使用。

用法：python prepare_calibration.py calibrate.txt 输出目录
输出 detect.txt（640x640，已补灰边）和 recognize.txt（168x48，按标注的角点拉正）。
"""
import os
import sys

import cv2
import numpy as np

import plate_pipeline as pipeline
from ccpd import read_list
from crpd import read_plates


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    folder = os.path.abspath(sys.argv[2])
    paths = read_list(sys.argv[1])
    lists = {"detect": [], "recognize": []}
    for kind in lists:
        os.makedirs(os.path.join(folder, kind), exist_ok=True)
    for i, path in enumerate(paths):
        image = cv2.imdecode(np.fromfile(path, np.uint8), cv2.IMREAD_COLOR)
        # letterbox 返回 RGB，存盘前换回 OpenCV 的 BGR，这样图片文件的颜色是正常的
        results = [("detect", pipeline.letterbox(image)[0][:, :, ::-1])]
        results += [("recognize", pipeline.crop_plate(image, plate.corners, plate.double)) for plate in read_plates(path)]
        for j, (kind, result) in enumerate(results):
            name = os.path.join(folder, kind, "%04d_%d.png" % (i, j))
            cv2.imwrite(name, result)
            lists[kind].append(name)
    for kind, names in lists.items():
        with open(os.path.join(folder, kind + ".txt"), "w", encoding="utf-8") as file:
            file.write("".join(name + "\n" for name in names))
        print(kind, len(names))


if __name__ == "__main__":
    main()
