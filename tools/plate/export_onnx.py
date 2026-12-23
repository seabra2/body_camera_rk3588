"""把车牌检测和识别的权重导出为 ONNX，并核对 ONNX 的输出和 PyTorch 一致。

用法：python export_onnx.py plate_detect.pt plate_rec_color.pth 输出目录

检测模型导出两份：plate_detect.onnx 每个尺度一个输出，只用来对比；plate_detect_split.onnx 把角点单独作为输出，
量化后角点更准，板子上用这一份。
"""
import json
import os
import sys

import numpy as np
import onnxruntime
import torch

from plate_model import SplitDetect, detector_info, load_detector, load_recognizer


def export(model, shape, path, outputs):
    image = torch.rand(shape, generator=torch.Generator().manual_seed(0))
    with torch.no_grad():
        expected = model(image)
        torch.onnx.export(model, image, path, opset_version=12, input_names=["image"], output_names=outputs)
    session = onnxruntime.InferenceSession(path, providers=["CPUExecutionProvider"])
    actual = session.run(None, {"image": image.numpy()})
    for name, a, b in zip(outputs, expected, actual):
        difference = float(np.abs(a.numpy() - b).max())
        print(f"{os.path.basename(path)} {name} {list(b.shape)} 与 PyTorch 的最大误差 {difference:.2e}")
        if difference > 1e-3:
            sys.exit("ONNX 的输出和 PyTorch 不一致")


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    detect_path, recognize_path, folder = sys.argv[1:]
    os.makedirs(folder, exist_ok=True)
    detector = load_detector(detect_path)
    info = detector_info(detector)
    print(json.dumps(info))
    with open(os.path.join(folder, "plate_detect.json"), "w", encoding="utf-8") as file:
        json.dump(info, file, indent=2)
    export(detector, (1, 3, 640, 640), os.path.join(folder, "plate_detect.onnx"), ["stride8", "stride16", "stride32"])
    detector.model[-1] = SplitDetect(detector.model[-1])
    export(detector, (1, 3, 640, 640), os.path.join(folder, "plate_detect_split.onnx"),
           [kind + stride for stride in ("8", "16", "32") for kind in ("boxes", "corners")])
    export(load_recognizer(recognize_path), (1, 3, 48, 168), os.path.join(folder, "plate_rec.onnx"), ["characters", "color"])


if __name__ == "__main__":
    main()
