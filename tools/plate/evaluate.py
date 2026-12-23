"""在 CCPD 或 CRPD 的测试图片上评测车牌检测和识别。

用法：python evaluate.py 检测模型 识别模型 plate_detect.json test.txt [结果.csv]
模型是 .onnx 时用 onnxruntime 运行。.rknn 文件只能在板子上运行，模拟器需要从 ONNX 现场转换，写成：
  精度:模型.onnx[:校准图片列表.txt]，例如 fp:plate_detect.onnx。精度的取值见 convert_rknn.py

每个标注的车牌与重叠最多的检测结果比较。统计（分母都是标注的车牌数，没检出算错）：
  检出率      检测框与标注的外接框重叠度超过 0.7
  角点误差    检出的车牌中，4 个角点的平均误差除以车牌宽度
  整牌正确率  车牌号完全一致
  单独识别    用标注的角点裁剪后的整牌正确率，不受检测影响

环境变量 JOBS 指定同时使用几个进程，默认 4。
"""
import collections
import csv
import json
import multiprocessing
import os
import sys

import cv2
import numpy as np

import plate_pipeline as pipeline
from ccpd import read_list
from crpd import read_plates

NORMALIZE = {"detect": (0.0, 255.0), "recognize": (0.588 * 255, 0.193 * 255)}


def open_model(kind, spec):
    if ":" in spec:
        from convert_rknn import build
        precision, onnx, *dataset = spec.split(":")
        rknn = build(kind, onnx, precision, *dataset)
        if rknn.init_runtime() != 0:
            sys.exit("模拟器启动失败")
        return lambda image: rknn.inference(inputs=[np.ascontiguousarray(image)[None]], data_format=["nhwc"])
    import onnxruntime
    options = onnxruntime.SessionOptions()
    options.intra_op_num_threads = 1  # 多个进程同时评测时，不互相抢 CPU
    session = onnxruntime.InferenceSession(spec, options, providers=["CPUExecutionProvider"])
    mean, std = NORMALIZE[kind]
    return lambda image: session.run(None, {"image": ((image.astype(np.float32) - mean) / std).transpose(2, 0, 1)[None]})


models = ()  # 每个进程各自打开一份


def open_models(detect_spec, read_spec, info):
    global models
    models = open_model("detect", detect_spec), open_model("recognize", read_spec), info


def evaluate(path):
    detect, read, info = models
    image = cv2.imdecode(np.fromfile(path, np.uint8), cv2.IMREAD_COLOR)
    found = pipeline.recognize(image, detect, read, info)
    rows = []
    for plate in read_plates(path):
        corners = plate.corners
        given = pipeline.read_plate(*read(pipeline.crop_plate(image, corners, plate.double)))[0]
        row = {"path": path, "category": plate.category, "truth": plate.text, "given": given, "text": "", "color": "",
               "double": "", "score": 0.0, "overlap": 0.0, "corner_error": ""}
        box = np.concatenate((corners.min(0), corners.max(0)))
        best = max(found, key=lambda result: pipeline.overlap(result["box"], box), default=None)
        if best and pipeline.overlap(best["box"], box) > 0:
            error = np.linalg.norm(best["corners"] - corners, axis=1).mean() / np.linalg.norm(corners[1] - corners[0])
            row.update(text=best["text"], color=best["color"], double=int(best["double"]), score=round(best["score"], 3),
                       overlap=round(pipeline.overlap(best["box"], box), 3), corner_error=round(float(error), 4))
        rows.append(row)
    return rows


def report(rows):
    groups = collections.defaultdict(list)
    for row in rows:
        groups[row["category"]].append(row)
        groups["全部"].append(row)
    lines = ["| 类别 | 车牌数 | 检出率 | 角点误差 | 整牌正确率 | 单独识别 |", "|---|---|---|---|---|---|"]
    for name, items in sorted(groups.items(), key=lambda pair: (pair[0] == "全部", pair[0])):
        detected = [row for row in items if row["overlap"] > 0.7]
        error = "%.1f%%" % (100 * np.mean([row["corner_error"] for row in detected])) if detected else "-"
        rate = [100.0 * count / len(items) for count in (len(detected), sum(row["text"] == row["truth"] for row in items),
                                                         sum(row["given"] == row["truth"] for row in items))]
        lines.append("| %s | %d | %.1f%% | %s | %.1f%% | %.1f%% |" % (name, len(items), rate[0], error, rate[1], rate[2]))
    return "\n".join(lines)


def main():
    if len(sys.argv) not in (5, 6):
        sys.exit(__doc__)
    with open(sys.argv[3], encoding="utf-8") as file:
        info = json.load(file)
    paths = read_list(sys.argv[4])
    with multiprocessing.Pool(int(os.environ.get("JOBS", 4)), open_models, (sys.argv[1], sys.argv[2], info)) as pool:
        rows = [row for rows in pool.map(evaluate, paths, chunksize=8) for row in rows]
    print(report(rows))
    if len(sys.argv) == 6:
        with open(sys.argv[5], "w", encoding="utf-8", newline="") as file:
            writer = csv.DictWriter(file, rows[0])
            writer.writeheader()
            writer.writerows(rows)


if __name__ == "__main__":
    main()
