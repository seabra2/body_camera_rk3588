"""车牌识别的 Python 参考实现：缩放补边、解码、去重、拉正、识别。C++ 实现以它为准做对照。

图片一律是 OpenCV 的 BGR。检测模型的输入是 RGB，识别模型的输入是 BGR，与训练时一致。
"""
import cv2
import numpy as np

CHARACTERS = "#京沪津渝冀晋蒙辽吉黑苏浙皖闽赣鲁豫鄂湘粤桂琼川贵云藏陕甘青宁新学警港澳挂使领民航危0123456789ABCDEFGHJKLMNPQRSTUVWXYZ险品"
COLORS = ("黑色", "蓝色", "绿色", "白色", "黄色")
DETECT_SIZE = 640
RECOGNIZE_SIZE = (168, 48)
MIN_SCORE = 0.3
MAX_OVERLAP = 0.5


def sigmoid(x):
    return 1.0 / (1.0 + np.exp(-x))


def letterbox(image, size=DETECT_SIZE):
    """等比缩放，四周补灰边。返回 RGB 图像和换算关系：原坐标 = (输入坐标 - 偏移) / 比例。"""
    height, width = image.shape[:2]
    scale = size / max(height, width)
    new_width, new_height = round(width * scale), round(height * scale)
    left, top = (size - new_width) // 2, (size - new_height) // 2
    canvas = np.full((size, size, 3), 114, np.uint8)
    canvas[top:top + new_height, left:left + new_width] = cv2.resize(
        image, (new_width, new_height), interpolation=cv2.INTER_AREA if scale < 1 else cv2.INTER_LINEAR)
    return canvas[:, :, ::-1], scale, left, top


def separate(output, count):
    """把没有拆分的输出整理成拆分后的样子：框、得分、类别（经过 sigmoid），以及角点。"""
    values = output.reshape(count, -1, *output.shape[2:])
    return sigmoid(np.concatenate((values[:, :5], values[:, 13:]), 1)), values[:, 5:13]


def decode(outputs, info, scale=1.0, left=0, top=0):
    """outputs 为检测模型的 3 个或 6 个输出。返回按得分排列的 [得分, 类别, 框, 4 个角点]，坐标在原图中。"""
    count = len(info["anchors"][0])
    pairs = [separate(output, count) for output in outputs] if len(outputs) == 3 else zip(outputs[::2], outputs[1::2])
    found = []
    for (boxes, all_corners), stride, anchors in zip(pairs, info["strides"], info["anchors"]):
        rows, columns = boxes.shape[2:]
        boxes = boxes.reshape(count, -1, rows, columns)
        all_corners = all_corners.reshape(count, 4, 2, rows, columns)
        for a, anchor in enumerate(np.array(anchors)):
            objectness = boxes[a, 4]
            for row, column in zip(*np.nonzero(objectness > MIN_SCORE)):
                box = boxes[a, :, row, column]
                classes = box[5:]
                score = float(objectness[row, column] * classes.max())
                if score <= MIN_SCORE:
                    continue
                cell = np.array([column, row])
                offset = np.array([left, top])
                center = (box[0:2] * 2 - 0.5 + cell) * stride
                size = (box[2:4] * 2) ** 2 * anchor
                corners = all_corners[a, :, :, row, column] * anchor + cell * stride  # 左上、右上、右下、左下
                found.append((score, int(classes.argmax()), (np.concatenate((center - size / 2, center + size / 2)).reshape(2, 2)
                                                             - offset).reshape(4) / scale, (corners - offset) / scale))
    found.sort(key=lambda item: -item[0])
    kept = []
    for item in found:
        if all(overlap(item[2], other[2]) <= MAX_OVERLAP for other in kept):
            kept.append(item)
    return kept


def overlap(a, b):
    width = min(a[2], b[2]) - max(a[0], b[0])
    height = min(a[3], b[3]) - max(a[1], b[1])
    if width <= 0 or height <= 0:
        return 0.0
    shared = width * height
    return shared / ((a[2] - a[0]) * (a[3] - a[1]) + (b[2] - b[0]) * (b[3] - b[1]) - shared)


def crop_plate(image, corners, double):
    """从原图中按 4 个角点拉正车牌。双层车牌把上下两行左右拼成一行。返回识别模型的输入。"""
    corners = corners.astype(np.float32)
    width = int(max(np.linalg.norm(corners[1] - corners[0]), np.linalg.norm(corners[2] - corners[3])))
    height = int(max(np.linalg.norm(corners[3] - corners[0]), np.linalg.norm(corners[2] - corners[1])))
    if width < 2 or height < 2:
        return None
    target = np.array([[0, 0], [width - 1, 0], [width - 1, height - 1], [0, height - 1]], np.float32)
    plate = cv2.warpPerspective(image, cv2.getPerspectiveTransform(corners, target), (width, height),
                                borderMode=cv2.BORDER_REPLICATE)
    if double:
        lower = plate[height // 3:]
        upper = cv2.resize(plate[:max(1, height * 5 // 12)], (lower.shape[1], lower.shape[0]))
        plate = np.hstack((upper, lower))
    return cv2.resize(plate, RECOGNIZE_SIZE)


def read_plate(characters, color):
    """characters 为 1x21x78 的得分。去掉连续重复的字符和空白（第 0 个），返回车牌号、各字符的最低概率、颜色。"""
    scores = characters.reshape(-1, len(CHARACTERS))
    scores = np.exp(scores - scores.max(1, keepdims=True))
    scores /= scores.sum(1, keepdims=True)
    text, lowest, previous = "", 1.0, 0
    for index, probability in zip(scores.argmax(1), scores.max(1)):
        if index not in (0, previous):
            text += CHARACTERS[index]
            lowest = min(lowest, float(probability))
        previous = index
    return text, lowest if text else 0.0, COLORS[int(color.argmax())]


def recognize(image, detect, read, info):
    """detect 和 read 接收 uint8 的 HWC 图像，返回模型的全部输出。"""
    model_input, scale, left, top = letterbox(image)
    results = []
    for score, kind, box, corners in decode(detect(model_input), info, scale, left, top):
        plate = crop_plate(image, corners, kind == 1)
        if plate is not None:
            text, confidence, color = read_plate(*read(plate))
            results.append({"text": text, "confidence": confidence, "color": color, "double": kind == 1, "score": score,
                            "box": box, "corners": corners})
    return results
