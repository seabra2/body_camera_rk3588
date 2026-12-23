# 车牌模型：下载、导出、量化和对比

这里的脚本在 PC（x86 Linux）上运行，把开源的车牌检测和识别模型转成 RK3588 用的 RKNN 模型，并比较量化前后的精度。模型、数据集和转换结果都不放在仓库里。

目前的进度：模型转换已完成，C++ 程序已接入；正在用更多图片对比量化精度，**还没有在开发板上实测**。

| 脚本 | 作用 |
|---|---|
| `plate_model.py` | 安全地读取 PyTorch 权重，定义网络结构 |
| `export_onnx.py` | 导出 ONNX，核对输出与 PyTorch 一致 |
| `ccpd.py` | 解析 CCPD 标注，抽取校准图片和测试图片 |
| `fetch_crpd.py` | 只下载 CRPD 中需要的图片，不用下载整个数据集 |
| `crpd.py` | 解析 CRPD 标注，抽取含黄牌和双层车牌的图片 |
| `prepare_calibration.py` | 把校准图片处理成模型的输入尺寸 |
| `convert_rknn.py` | ONNX 转 RKNN：FP16、INT8、混合量化 |
| `plate_pipeline.py` | 前后处理的参考实现，C++ 以它为准 |
| `evaluate.py` | 评测检出率、角点误差、整牌正确率 |
| `make_test_data.py` | 用参考实现生成 C++ 单元测试 `test_plate` 的对照数据 |
| `test_plate_tools.py` | 单元测试，不需要模型和数据集 |

## 1. 准备环境

Python 3.8，安装 [RKNN-Toolkit2](https://github.com/airockchip/rknn-toolkit2) 2.5.0（会同时装好 PyTorch、ONNX、OpenCV）。工具版本要和板子上的 `librknnrt.so` 接近，否则模型可能无法加载。

先用官方 [rknn_model_zoo](https://github.com/airockchip/rknn_model_zoo) 里的 `examples/LPRNet` 转一次并识别自带的图片，确认环境没有问题，再转自己的模型。

## 2. 下载模型

来源：<https://github.com/we0091234/Chinese_license_plate_detection_recognition> 的 `weights/` 目录，许可证是 GPL-3.0，所以不放进本仓库。

| 文件 | 用途 | 大小（字节） |
|---|---|---|
| `plate_detect.pt` | 检测：框、4 个角点、单层或双层 | 1172729 |
| `plate_rec_color.pth` | 识别：车牌号和颜色 | 750453 |

找模型时按这个顺序看：有没有瑞芯微官方例程；许可证能不能用；有没有直接给出权重；能不能导出 ONNX；字符表是否包含需要的字符（官方例程的 LPRNet 没有警、学、挂、港、澳）。

`.pt` 文件是 Python 的 pickle 格式，加载时可以执行文件里指定的任意代码。`plate_detect.pt` 保存的是整个模型对象，不能用 `weights_only=True` 读取，所以 `plate_model.py` 只允许加载列出的类，遇到其他的直接报错。

## 3. 导出 ONNX

```bash
python export_onnx.py plate_detect.pt plate_rec_color.pth out
```

检测模型去掉了最后的坐标计算，留给 CPU 做：这部分在 NPU 上不划算，量化后误差也大。预设框、步长写到 `out/plate_detect.json`。

| 模型 | 输入 | 输出 |
|---|---|---|
| `plate_detect_split.onnx` | 1×3×640×640，RGB，除以 255 | 3 个尺度，每个尺度 2 个：框、得分、类别（21 通道，已过 sigmoid）和角点（24 通道） |
| `plate_detect.onnx` | 同上 | 3 个尺度，每个 45 通道，只用来对比 |
| `plate_rec.onnx` | 1×3×48×168，**BGR**，`(像素/255 - 0.588) / 0.193` | 1×21×78 的字符得分、1×5 的颜色得分 |

## 4. 准备图片

**蓝牌和绿牌**用 [CCPD](https://github.com/detectRecog/CCPD)（MIT 许可），车牌号和 4 个角点写在文件名里，不用自己标注。`CCPD2020.zip`（866 MB）是新能源绿牌，`CCPD2019.tar.xz`（12 GB）以蓝牌为主，下载链接在它的 README 里。

```bash
find CCPD2020 CCPD2019 -name '*.jpg' > all.txt
python ccpd.py all.txt 每类校准张数 每类测试张数 data
```

**黄牌和双层车牌**用 [CRPD](https://github.com/yxgong0/CRPD)，监控拍的真实道路画面，标注了 4 个角点、类型和车牌号。它没有写许可证，图片只在本地使用，不要公开。完整的包有 19 GB，这里只取测试集和验证集中需要的图片：

```bash
python fetch_crpd.py labels crpd                    # 先下载标注
python crpd.py crpd 20 100 crpd/lists               # 每类最多 20 张校准、100 张测试
cat crpd/lists/calibrate.txt crpd/lists/test.txt > crpd/lists/all.txt
python fetch_crpd.py images crpd crpd/lists/all.txt # 再下载图片，约 100 MB
```

测试集和验证集一共只有 41 块双层黄牌，所以这一类的结果只能看大致趋势。

把两份校准列表合在一起，处理成模型的输入：

```bash
cat data/calibrate.txt crpd/lists/calibrate.txt > calibrate.txt
python prepare_calibration.py calibrate.txt data/calibration
```

- 校准图片决定每层的数值范围，要接近真实画面，不需要标注。
- 同一辆车有多张照片，所以按车牌号分组再分配，校准和测试之间没有相同的车牌。
- 挑选量化方案用过的图片也不能再用来测试，用 `ccpd.py` 的最后一个参数排除。

## 5. 转换和对比

```bash
python convert_rknn.py detect out/plate_detect_split.onnx i8 plate_detect.rknn data/calibration/detect.txt
python convert_rknn.py recognize out/plate_rec.onnx i8 plate_rec.rknn data/calibration/recognize.txt

# 评测原模型
python evaluate.py out/plate_detect.onnx out/plate_rec.onnx out/plate_detect.json data/test.txt
# 在模拟器上评测量化后的模型
JOBS=1 python evaluate.py i8:out/plate_detect_split.onnx:data/calibration/detect.txt \
    i8:out/plate_rec.onnx:data/calibration/recognize.txt out/plate_detect.json data/test.txt
```

### 黄牌和双层车牌的结果

测试条件：PC 模拟器，RKNN-Toolkit2 2.5.0；测试图片来自 CRPD，131 张图、172 块车牌（单层黄牌 103、双层黄牌 31、蓝牌 38）；校准图片 67 张（CRPD 27 张、CCPD2020 40 张），与测试图片没有相同的车牌。识别模型在 FP16 一行为 FP16，在 INT8 和混合量化各行都是 INT8。

| 检测模型 | 检出率 | 角点误差 | 整牌正确率 | 单层黄牌 | 双层黄牌 | 蓝牌 |
|---|---|---|---|---|---|---|
| 原模型 | 96.5% | 3.2% | 84.3% | 90.3% | 48.4% | 97.4% |
| FP16 | 96.5% | 3.2% | 83.7% | 90.3% | 51.6% | 92.1% |
| INT8，角点不拆分 | 96.5% | 5.0% | 77.9% | 86.4% | 41.9% | 84.2% |
| **INT8，角点单独输出** | 96.5% | 3.6% | 86.6% | 95.1% | 45.2% | 97.4% |
| INT8，角点单独输出，KL | 94.2% | 3.7% | 82.6% | 92.2% | 41.9% | 89.5% |
| 混合量化，角点单独输出 | 95.9% | 3.4% | 84.9% | 94.2% | 41.9% | 94.7% |

后三列是各类车牌的整牌正确率。双层黄牌和蓝牌只有三十多块，差一两块就有几个百分点，不要只看这几列下结论。

- 角点单独输出后，INT8 与原模型基本持平；高出的 2.3 个百分点是 4 块车牌，不能说明 INT8 更准。
- 双层黄牌用原模型也只有 48.4%：有的太小或太斜，没有检出；检出的又常因为角点不准认错第一个汉字。用标注的角点裁剪时是 74.2%。这是模型本身的问题，不是量化造成的。

## 6. 核对 C++ 程序

`plate_pipeline.py` 改动后，重新生成对照数据，再运行 `test_plate`：

```bash
python make_test_data.py ../../tests/fixtures/plate_reference.txt
```

另外在 PC 上把 NPU 推理换成 onnxruntime（原模型，未量化），用 `ai_offline_detect` 和参考实现处理同一批图片，统计车牌号读对的数量：

| 测试图片 | 车牌数 | C++ | Python |
|---|---|---|---|
| CCPD2020 绿牌 300 张 | 300 | 260 | 259 |
| CRPD 131 张 | 172 | 145 | 149 |

CRPD 上少的 4 块来自缩小画面的方法：C++ 用双线性插值，Python 用面积平均。绿牌上没有这个差别，数量也少，还不能断定有实际影响。

## 踩过的坑

1. **角点和得分放在同一个输出里，INT8 误差大。** INT8 的每个张量只有一个缩放系数，数值范围大的一项会挤掉其他项的精度。把角点单独作为输出后明显好转。
2. **检测输入是 RGB，识别输入是 BGR。** 量化工具按 RGB 读校准图片，所以识别模型转换时要设 `quant_img_RGB2BGR=True`，否则校准用的颜色是反的。
3. **识别要从原图裁剪**，不能从缩小到 640×640 的图里裁，否则远处的车牌会丢失细节。
4. **识别模型的输出不是 4 维**，C++ 里读输出时不能假定是 NCHW。
5. **量化算法 `mmse` 很占内存**，在 16 GB 的虚拟机上报内存不足。
6. **不要用少量图片挑方案。** KL 校准在 100 张绿牌上比默认算法好，换成黄牌后检出率反而下降。
7. **数据集里有坏图。** 有一张 CRPD 图片的车牌处是一片灰色，文件校验却是对的。评测前要看一眼认错的图片。

## 这些数字能说明什么

- 只用来比较量化前后的差别。这个模型训练时可能用过 CCPD 和 CRPD，正确率会偏高，不能当作实际识别率。
- CRPD 是监控从高处拍的，和执法记录仪的角度不同，最好再用记录仪实拍的画面测一次。
- 模拟器的速度和板子无关；INT8 精度也只能参考，要在板子上用同一批图片重测。
