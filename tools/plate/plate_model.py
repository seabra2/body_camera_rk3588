"""读取车牌检测和识别的 PyTorch 权重。

权重来自 https://github.com/we0091234/Chinese_license_plate_detection_recognition （GPL-3.0），不放在本仓库里。
plate_detect.pt 保存的是整个模型对象，直接用 torch.load 会执行文件中指定的任意代码。这里只允许下面列出的类，
模型自己的类用本文件中只含前向计算的版本代替，所以不需要那个仓库的代码。
"""
import collections
import pickle
import types

import numpy as np
import torch
from torch import nn


class Conv(nn.Module):
    def forward(self, x):
        return self.act(self.bn(self.conv(x)))


class StemBlock(nn.Module):
    def forward(self, x):
        x = self.stem_1(x)
        return self.stem_3(torch.cat((self.stem_2b(self.stem_2a(x)), self.stem_2p(x)), 1))


class Bottleneck(nn.Module):
    def forward(self, x):
        y = self.cv2(self.cv1(x))
        return x + y if self.add else y


class C3(nn.Module):
    def forward(self, x):
        return self.cv3(torch.cat((self.m(self.cv1(x)), self.cv2(x)), 1))


class ShuffleV2Block(nn.Module):
    def forward(self, x):
        if self.stride == 1:
            left, right = x.chunk(2, 1)
            y = torch.cat((left, self.branch2(right)), 1)
        else:
            y = torch.cat((self.branch1(x), self.branch2(x)), 1)
        # 两组通道交错排列。导出时尺寸要是常数
        n, c, h, w = (int(size) for size in y.shape)
        return y.view(n, 2, c // 2, h, w).transpose(1, 2).reshape(n, c, h, w)


class Concat(nn.Module):
    def forward(self, x):
        return torch.cat(x, self.d)


class Detect(nn.Module):
    """只做最后一层卷积，坐标计算留给 CPU。"""

    def forward(self, x):
        return [conv(y) for conv, y in zip(self.m, x)]


def pick(conv, channels):
    """只保留卷积的一部分输出通道。"""
    part = nn.Conv2d(conv.in_channels, len(channels), conv.kernel_size, conv.stride, conv.padding)
    part.weight.data = conv.weight.data[channels]
    part.bias.data = conv.bias.data[channels]
    return part


class SplitDetect(nn.Module):
    """每个尺度输出两个张量：框、得分、类别（已经过 sigmoid），以及角点。

    INT8 的每个张量只有一个缩放系数。角点和其他值混在一起时精度不够，所以分开输出。
    """

    def __init__(self, detect):
        super().__init__()
        self.f, self.i = detect.f, detect.i
        count = int(detect.no)
        channels = range(int(detect.na) * count)
        self.boxes = nn.ModuleList(pick(conv, [c for c in channels if not 5 <= c % count < 13]) for conv in detect.m)
        self.corners = nn.ModuleList(pick(conv, [c for c in channels if 5 <= c % count < 13]) for conv in detect.m)

    def forward(self, x):
        outputs = []
        for boxes, corners, y in zip(self.boxes, self.corners, x):
            outputs += [torch.sigmoid(boxes(y)), corners(y)]
        return outputs


class DetectModel(nn.Module):
    def forward(self, x):
        saved = []
        for layer in self.model:
            if layer.f != -1:  # 输入不是上一层
                x = saved[layer.f] if isinstance(layer.f, int) else [x if i == -1 else saved[i] for i in layer.f]
            x = layer(x)
            saved.append(x if layer.i in self.save else None)
        return x


OWN_CLASSES = {
    ("models.common", "Conv"): Conv,
    ("models.common", "StemBlock"): StemBlock,
    ("models.common", "Bottleneck"): Bottleneck,
    ("models.common", "C3"): C3,
    ("models.common", "ShuffleV2Block"): ShuffleV2Block,
    ("models.common", "Concat"): Concat,
    ("models.yolo", "Detect"): Detect,
    ("models.yolo", "Model"): DetectModel,
    ("collections", "OrderedDict"): collections.OrderedDict,
    ("__builtin__", "set"): set,
    ("builtins", "set"): set,
}
ALLOWED = {
    ("_codecs", "encode"),
    ("numpy", "dtype"),
    ("numpy", "ndarray"),
    ("numpy.core.multiarray", "_reconstruct"),
    ("torch._utils", "_rebuild_parameter"),
    ("torch._utils", "_rebuild_tensor_v2"),
    ("torch.nn.modules.activation", "SiLU"),
    ("torch.nn.modules.batchnorm", "BatchNorm2d"),
    ("torch.nn.modules.container", "ModuleList"),
    ("torch.nn.modules.container", "Sequential"),
    ("torch.nn.modules.conv", "Conv2d"),
    ("torch.nn.modules.pooling", "MaxPool2d"),
    ("torch.nn.modules.upsampling", "Upsample"),
}


class SafeUnpickler(pickle.Unpickler):
    def find_class(self, module, name):
        if (module, name) in OWN_CLASSES:
            return OWN_CLASSES[(module, name)]
        if (module, name) in ALLOWED:
            return super().find_class(module, name)
        raise pickle.UnpicklingError(f"模型文件引用了不允许的 {module}.{name}")


SAFE_PICKLE = types.ModuleType("safe_pickle")
SAFE_PICKLE.Unpickler = SafeUnpickler


def load_detector(path):
    model = torch.load(path, map_location="cpu", pickle_module=SAFE_PICKLE, weights_only=False)["model"].float().eval()
    for module in model.modules():
        if isinstance(module, nn.Upsample) and not hasattr(module, "recompute_scale_factor"):
            module.recompute_scale_factor = None  # 旧版 PyTorch 保存的模型没有这一项
    return model


class PlateRecognizer(nn.Module):
    """输出 1x21x78 的字符得分和 1x5 的颜色得分，都没有经过 softmax。"""

    def __init__(self, cfg, characters, colors):
        super().__init__()
        layers, channels = [], 3
        for i, item in enumerate(cfg):
            if item == "M":
                layers.append(nn.MaxPool2d(3, 2, ceil_mode=True))
                continue
            layers += [nn.Conv2d(channels, item, 3, padding=1) if i else nn.Conv2d(channels, item, 5),
                       nn.BatchNorm2d(item), nn.ReLU()]
            channels = item
        self.feature = nn.Sequential(*layers)
        self.loc = nn.MaxPool2d((5, 2), 1, (0, 1))
        self.newCnn = nn.Conv2d(channels, characters, 1)
        self.conv1 = nn.Conv2d(channels, 12, 3, stride=2)
        self.bn1 = nn.BatchNorm2d(12)
        self.color_classifier = nn.Conv2d(12, colors, 1)
        self.color_bn = nn.BatchNorm2d(colors)

    def forward(self, x):
        x = self.feature(x)
        color = self.color_bn(self.color_classifier(torch.relu(self.bn1(self.conv1(x)))))
        return self.newCnn(self.loc(x)).squeeze(2).transpose(1, 2), color.mean((2, 3))


def load_recognizer(path):
    checkpoint = torch.load(path, map_location="cpu", weights_only=True)
    state = checkpoint["state_dict"]
    model = PlateRecognizer(checkpoint["cfg"], len(state["newCnn.bias"]), len(state["color_bn.bias"]))
    model.load_state_dict(state)  # 默认要求每一项都对得上
    return model.eval()


def detector_info(model):
    detect = model.model[-1]
    strides = [int(s) for s in detect.stride]
    # 权重里的预设框以格子为单位，乘步长得到像素
    anchors = (detect.anchors * detect.stride.view(-1, 1, 1)).numpy()
    return {"strides": strides, "anchors": np.round(anchors, 3).tolist(), "classes": int(detect.nc),
            "values_per_box": int(detect.no)}
