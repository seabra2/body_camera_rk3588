"""把 ONNX 转成 RK3588 的 RKNN 模型。

用法：python convert_rknn.py detect|recognize 模型.onnx 精度 输出.rknn [校准图片列表.txt]

精度：
  fp      FP16，不需要校准图片
  i8      INT8，按最小值和最大值确定数值范围
  i8kl    INT8，用 KL 散度确定数值范围
  hybrid  混合量化：误差大的层自动改用 FP16，其余 INT8
mmse 算法在内存 16 GB 的虚拟机上报内存不足，没有使用。

校准图片必须已经处理成模型的输入尺寸：检测 640x640（已补灰边），识别 168x48（已拉正）。
"""
import sys

from rknn.api import RKNN

# 归一化参数与训练时一致；识别模型的输入是 BGR，而校准图片按 RGB 读入，所以要交换通道
CONFIGS = {
    "detect": {"mean_values": [[0, 0, 0]], "std_values": [[255, 255, 255]], "quant_img_RGB2BGR": False},
    "recognize": {"mean_values": [[0.588 * 255] * 3], "std_values": [[0.193 * 255] * 3], "quant_img_RGB2BGR": True},
}
PRECISIONS = {
    "fp": {},
    "i8": {},
    "i8kl": {"quantized_algorithm": "kl_divergence"},
    "hybrid": {"auto_hybrid_cos_thresh": 0.995},  # 与原模型的余弦相似度低于它的层改用 FP16
}


def build(kind, onnx, precision, dataset=None):
    """返回已经转换好的 RKNN 对象，用完要 release。"""
    if precision != "fp" and not dataset:
        sys.exit("量化需要校准图片列表")
    rknn = RKNN(verbose=False)
    rknn.config(target_platform="rk3588", **CONFIGS[kind], **PRECISIONS[precision])
    if rknn.load_onnx(model=onnx) != 0 or rknn.build(do_quantization=precision != "fp", dataset=dataset,
                                                     auto_hybrid=precision == "hybrid") != 0:
        sys.exit("转换失败")
    return rknn


def main():
    if len(sys.argv) not in (5, 6) or sys.argv[1] not in CONFIGS or sys.argv[3] not in PRECISIONS:
        sys.exit(__doc__)
    kind, onnx, precision, output = sys.argv[1:5]
    rknn = build(kind, onnx, precision, sys.argv[5] if len(sys.argv) == 6 else None)
    if rknn.export_rknn(output) != 0:
        sys.exit("导出失败")
    rknn.release()


if __name__ == "__main__":
    main()
