"""车牌工具的单元测试，不需要模型和数据集：python test_plate_tools.py"""
import os
import tempfile
import unittest

import numpy as np

import ccpd
import crpd
import plate_pipeline as pipeline

INFO = {"strides": [8, 16, 32], "anchors": [[[4, 5], [8, 10], [13, 16]], [[23, 29], [43, 55], [73, 105]],
                                            [[146, 217], [231, 300], [335, 433]]], "values_per_box": 15}


def logit(p):
    return np.log(p / (1 - p))


class CcpdTest(unittest.TestCase):
    def test_parse_name(self):
        text, box, corners = ccpd.parse_name(
            "ccpd_base/025-95_113-154&383_386&473-386&473_177&454_154&383_363&402-0_0_22_27_27_33_16-37-15.jpg")
        self.assertEqual(text, "皖AY339S")
        self.assertEqual(box.tolist(), [154, 383, 386, 473])
        self.assertEqual(corners.tolist(), [[154, 383], [363, 402], [386, 473], [177, 454]])  # 左上、右上、右下、左下
        self.assertIsNone(ccpd.parse_name("ccpd_np/1023.jpg"))

    def test_category(self):
        self.assertEqual(ccpd.category("CCPD2019/ccpd_blur/a.jpg"), "ccpd_blur")
        self.assertEqual(ccpd.category("CCPD2020/ccpd_green/test/a.jpg"), "ccpd_green")

    def test_split_has_no_common_plate(self):
        paths = ["d/%s/1-90_90-1&1_2&2-2&2_1&2_1&1_2&1-0_%d_%d_1_1_1_1-1-%d.jpg" % (folder, i % 24, i // 24, copy)
                 for folder in ("ccpd_a", "ccpd_b") for i in range(300) for copy in range(3)]

        def plates(chosen):
            return {ccpd.parse_name(path)[0] for path in chosen}

        used = ccpd.split(paths, 10, 10)[1]
        calibrate, test = ccpd.split(paths, 20, 30, used)
        self.assertEqual((len(calibrate), len(test)), (40, 60))
        self.assertFalse(plates(calibrate) & plates(test))
        self.assertFalse((plates(calibrate) | plates(test)) & plates(used))
        self.assertEqual((calibrate, test), ccpd.split(paths, 20, 30, used))  # 每次抽到的相同


class CrpdTest(unittest.TestCase):
    def test_read_plates(self):
        with tempfile.TemporaryDirectory() as folder:
            os.mkdir(os.path.join(folder, "labels"))
            with open(os.path.join(folder, "labels", "1.txt"), "w", encoding="utf-8") as file:
                file.write("363 402 386 473 177 454 154 383 2 川A12345\n\n1 2 9 2 9 5 1 5 0 京B1C2D3\n")
            first, second = crpd.read_plates(os.path.join(folder, "images", "1.jpg"))
        self.assertEqual((first.category, first.text, first.double), ("双层黄牌", "川A12345", True))
        self.assertEqual(first.corners.tolist(), [[154, 383], [363, 402], [386, 473], [177, 454]])
        self.assertEqual((second.category, second.double), ("蓝牌", False))

    def test_choose_has_no_common_plate(self):
        corners = np.zeros((4, 2))
        labels = {}
        for i in range(200):
            plates = [crpd.Plate(crpd.TYPES[1 + i % 2], "川A%05d" % (i // 3), corners, i % 2 == 1)]
            if i % 5 == 0:
                plates.append(crpd.Plate("蓝牌", "京B%05d" % (i // 20), corners, False))
            labels["%03d" % i] = plates
        labels["bad"] = [crpd.Plate(crpd.TYPES[1], "川A#", corners, False)]
        parts = crpd.choose(labels, 5, 15)
        self.assertEqual([len(parts["calibrate"]), len(parts["test"])], [10, 30])
        texts = [{plate.text for path in parts[name] for plate in labels[path]} for name in ("calibrate", "test")]
        self.assertFalse(texts[0] & texts[1])
        self.assertNotIn("bad", parts["calibrate"] + parts["test"])


class PipelineTest(unittest.TestCase):
    def outputs(self):
        """在步长 16 的尺度、第 1 个预设框、第 20 行第 10 列放一个双层车牌。"""
        outputs = [np.full((1, 45, size, size), -10.0, np.float32) for size in (80, 40, 20)]
        values = outputs[1].reshape(3, 15, 40, 40)
        values[1, :, 20, 10] = [logit(0.5), logit(0.5), logit(0.5), logit(0.5), logit(0.9),
                                -1, -0.5, 1, -0.5, 1, 0.5, -1, 0.5, logit(0.1), logit(0.8)]
        return outputs

    def check(self, outputs):
        (score, kind, box, corners), = pipeline.decode(outputs, INFO, scale=0.5, left=0, top=140)
        self.assertAlmostEqual(score, 0.72, places=5)
        self.assertEqual(kind, 1)
        # 中心 (168, 328)，宽高 43x55；先减去灰边，再除以缩放比例
        np.testing.assert_allclose(box, [293, 321, 379, 431], atol=1e-3)
        np.testing.assert_allclose(corners, [[234, 305], [406, 305], [406, 415], [234, 415]], atol=1e-3)

    def test_decode_joint_outputs(self):
        self.check(self.outputs())

    def test_decode_split_outputs(self):
        split = []
        for output in self.outputs():
            boxes, corners = pipeline.separate(output, 3)
            split += [boxes.reshape(1, 21, *output.shape[2:]), corners.reshape(1, 24, *output.shape[2:])]
        self.check(split)

    def test_decode_keeps_best_of_overlapping_boxes(self):
        outputs = self.outputs()
        values = outputs[1].reshape(3, 15, 40, 40)
        values[1, :, 20, 11] = values[1, :, 20, 10]
        values[1, 0, 20, 11] = logit(0.25)  # 中心往左移 8 像素，与原来的框大部分重叠
        values[1, 4, 20, 11] = logit(0.8)
        self.assertEqual(len(pipeline.decode(outputs, INFO)), 1)

    def test_letterbox(self):
        image = np.zeros((720, 1280, 3), np.uint8)
        image[:, :, 0] = 255  # BGR 的蓝色
        result, scale, left, top = pipeline.letterbox(image)
        self.assertEqual((result.shape, scale, left, top), ((640, 640, 3), 0.5, 0, 140))
        self.assertEqual(result[0, 0].tolist(), [114, 114, 114])
        self.assertEqual(result[320, 320].tolist(), [0, 0, 255])  # 已换成 RGB

    def test_read_plate_removes_blank_and_repeats(self):
        scores = np.zeros((1, 21, len(pipeline.CHARACTERS)), np.float32)
        for step, character in enumerate("京京#A11#1##"):
            scores[0, step, pipeline.CHARACTERS.index(character)] = 20
        scores[0, 10:, 0] = 20
        text, confidence, color = pipeline.read_plate(scores, np.array([[0, 5, 1, 0, 0]]))
        self.assertEqual((text, color), ("京A11", "蓝色"))
        self.assertGreater(confidence, 0.99)

    def test_crop_plate(self):
        image = np.zeros((100, 200, 3), np.uint8)
        image[20:60, 50:170] = 200
        corners = np.array([[50, 20], [169, 20], [169, 59], [50, 59]], float)
        for double in (False, True):
            plate = pipeline.crop_plate(image, corners, double)
            self.assertEqual(plate.shape, (48, 168, 3))
            self.assertGreater(plate.min(), 190)
        self.assertIsNone(pipeline.crop_plate(image, np.zeros((4, 2)), False))


if __name__ == "__main__":
    unittest.main()
