// 目标检测的单元测试，链接 fake_rknn.cpp 代替真实的 RKNN 运行库。
// 覆盖缩放补边、颜色、解码、去重、坐标换算和各步骤失败时的处理；模型的准确率和速度只能在板子上验证。

#include "fake_rknn.hpp"
#include "nodes/AiInferNode.hpp"
#include "nodes/AiResultSink.hpp"
#include "nodes/YoloDecoder.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <linux/videodev2.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

using nodes::AiDetection;
using nodes::AiInferNode;
using nodes::AiResult;
using nodes::Letterbox;
using nodes::RknnModel;

int g_checks = 0;
int g_failures = 0;
std::string g_model;  // 假模型文件，内容不重要

#define CHECK(condition)                                                     \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(condition)) {                                                  \
            ++g_failures;                                                    \
            std::printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition); \
        }                                                                    \
    } while (0)

bool near(double value, double expected, double tolerance)
{
    return std::fabs(value - expected) <= tolerance;
}

// 单色 NV12 画面。padding 为每行多出的字节，填入明显不同的颜色。
struct Frame {
    std::vector<std::uint8_t> data;
    media::MediaFrame info;

    Frame(std::uint32_t width, std::uint32_t height, std::uint32_t padding = 0, int y = 126, int u = 128, int v = 128)
    {
        info.width = width;
        info.height = height;
        info.stride_y = width + padding;
        info.stride_uv = width + padding;
        info.format = V4L2_PIX_FMT_NV12;
        info.size = static_cast<std::size_t>(info.stride_y) * height * 3U / 2U;
        data.assign(info.size, 255);
        for (std::uint32_t row = 0; row < height * 3U / 2U; ++row) {
            for (std::uint32_t x = 0; x < width; ++x) {
                data[static_cast<std::size_t>(row) * info.stride_y + x] =
                    static_cast<std::uint8_t>(row < height ? y : x % 2U == 0U ? u : v);
            }
        }
        info.data = data.data();
    }
};

bool isColor(const std::uint8_t *rgb, std::size_t x, std::size_t y, int r, int g, int b)
{
    const std::uint8_t *const p = rgb + (y * 640U + x) * 3U;
    return near(p[0], r, 3) && near(p[1], g, 3) && near(p[2], b, 3);
}

void testLetterbox()
{
    // 16:9：左右占满，上下各补 140 行；红色，带行填充
    Frame red(1920, 1080, 64, 81, 90, 240);
    Letterbox letterbox;
    CHECK(letterbox.open(red.info, 640, 640));
    CHECK(letterbox.map().left == 0.0F && letterbox.map().top == 140.0F);
    CHECK(near(letterbox.map().scale_x, 3.0, 1e-6) && near(letterbox.map().scale_y, 3.0, 1e-6));
    const std::uint8_t *rgb = letterbox.convert(red.info);
    CHECK(rgb != nullptr);
    if (rgb) {
        CHECK(isColor(rgb, 0, 139, 114, 114, 114) && isColor(rgb, 639, 500, 114, 114, 114));
        CHECK(isColor(rgb, 0, 140, 255, 0, 0) && isColor(rgb, 639, 499, 255, 0, 0));
        CHECK(isColor(rgb, 320, 320, 255, 0, 0));
    }

    const struct {
        int y, u, v, r, g, b;
    } colors[] = {{16, 128, 128, 0, 0, 0}, {235, 128, 128, 255, 255, 255}, {145, 54, 34, 0, 255, 0}, {41, 240, 110, 0, 0, 255}};
    for (const auto &c : colors) {
        Frame frame(1920, 1080, 0, c.y, c.u, c.v);
        rgb = letterbox.convert(frame.info);
        CHECK(rgb && isColor(rgb, 100, 300, c.r, c.g, c.b));
    }

    // 竖屏：左右补边
    Frame tall(1080, 1920);
    CHECK(letterbox.open(tall.info, 640, 640));
    CHECK(letterbox.map().left == 140.0F && letterbox.map().top == 0.0F);
    rgb = letterbox.convert(tall.info);
    CHECK(rgb && isColor(rgb, 139, 0, 114, 114, 114) && isColor(rgb, 140, 0, 128, 128, 128) &&
          isColor(rgb, 499, 639, 128, 128, 128) && isColor(rgb, 500, 639, 114, 114, 114));

    // 尺寸正好相同时不补边；放大也可以
    Frame same(640, 640);
    CHECK(letterbox.open(same.info, 640, 640) && letterbox.map().left == 0.0F && letterbox.map().top == 0.0F);
    CHECK(letterbox.convert(same.info) != nullptr);
    Frame small(320, 180);
    CHECK(letterbox.open(small.info, 640, 640) && near(letterbox.map().scale_x, 0.5, 1e-6));
    CHECK(letterbox.convert(small.info) != nullptr);

    // 细节位置不变：左半黑、右半白
    Frame split(1280, 720, 0, 16);
    for (std::size_t row = 0; row < 720; ++row) {
        std::fill_n(split.data.begin() + static_cast<std::ptrdiff_t>(row * 1280U + 640U), 640, std::uint8_t{235});
    }
    CHECK(letterbox.open(split.info, 640, 640));
    rgb = letterbox.convert(split.info);
    CHECK(rgb && isColor(rgb, 316, 300, 0, 0, 0) && isColor(rgb, 323, 300, 255, 255, 255));

    // 不符合要求的画面
    media::MediaFrame wrong = split.info;
    wrong.size -= 1U;
    CHECK(!letterbox.convert(wrong) && errno == EINVAL);
    wrong = split.info;
    wrong.width = 640;
    CHECK(!letterbox.convert(wrong));
    wrong = split.info;
    wrong.data = nullptr;
    CHECK(!letterbox.convert(wrong));
    wrong = split.info;
    wrong.stride_uv = 100;
    CHECK(!letterbox.convert(wrong));
    wrong = split.info;
    wrong.format = V4L2_PIX_FMT_YUYV;
    CHECK(!letterbox.open(wrong, 640, 640) && errno == ENOTSUP);
    CHECK(!letterbox.open(split.info, 641, 640) && errno == EINVAL);
    CHECK(!Letterbox{}.convert(split.info));
}

// 打开节点、推理一帧 1920x1080 的画面
std::vector<AiDetection> detect(std::uint32_t width = 1920, std::uint32_t height = 1080)
{
    Frame frame(width, height);
    AiInferNode node;
    AiResult result;
    CHECK(node.open(g_model, frame.info));
    CHECK(node.infer(frame.info, result));
    return result.detections;
}

void testDecode()
{
    g_fake_rknn.reset();
    CHECK(detect().empty());

    // 步长 32、第 0 个预设框（116x90）、第 10 行 10 列，偏移 0.5：
    // 中心 = (0.5*2-0.5+10)*32 = 336，宽高 = 预设框本身。上方补了 140 行，再放大 3 倍。
    g_fake_rknn.put(2, 0, 10, 10, 0.5F, 0.5F, 0.5F, 0.5F, 0.9F, 0, 0.9F);
    std::vector<AiDetection> found = detect();
    CHECK(found.size() == 1U);
    if (found.size() == 1U) {
        const AiDetection &item = found[0];
        CHECK(item.class_id == 0 && std::string(item.label) == "person" && near(item.score, 0.81, 0.01));
        CHECK(near(item.x, (336 - 58) * 3, 5) && near(item.y, (336 - 45 - 140) * 3, 5));
        CHECK(near(item.width, 116 * 3, 6) && near(item.height, 90 * 3, 6));
    }

    // 三种步长都能解出来，行列不会弄反
    g_fake_rknn.reset();
    g_fake_rknn.put(0, 1, 40, 5, 0.5F, 0.5F, 0.5F, 0.5F, 0.9F, 2, 0.9F);
    g_fake_rknn.put(1, 2, 20, 30, 0.5F, 0.5F, 0.5F, 0.5F, 0.8F, 79, 0.9F);
    found = detect();
    CHECK(found.size() == 2U);
    if (found.size() == 2U) {
        CHECK(found[0].class_id == 2 && near(found[0].x, (44 - 8) * 3, 3) && near(found[0].width, 16 * 3, 3) &&
              near(found[0].y, (324 - 15 - 140) * 3, 3) && near(found[0].height, 30 * 3, 3));
        CHECK(std::string(found[1].label) == "toothbrush" && near(found[1].x, (488 - 29.5) * 3, 4) &&
              near(found[1].height, 119 * 3, 5));
    }

    // 得分是两个概率的乘积，低于 0.25 的不要
    g_fake_rknn.reset();
    g_fake_rknn.put(2, 0, 10, 10, 0.5F, 0.5F, 0.5F, 0.5F, 0.9F, 0, 0.24F);
    g_fake_rknn.put(2, 0, 5, 5, 0.5F, 0.5F, 0.5F, 0.5F, 0.2F, 0, 0.9F);
    g_fake_rknn.put(2, 0, 15, 15, 0.5F, 0.5F, 0.5F, 0.5F, 0.45F, 0, 0.45F);
    CHECK(detect().empty());

    // 超出画面的部分裁掉；完全落在灰边里的框去掉
    g_fake_rknn.reset();
    g_fake_rknn.put(2, 0, 5, 0, 0.0F, 0.5F, 0.5F, 0.5F, 0.9F, 0, 0.9F);
    g_fake_rknn.put(0, 0, 2, 40, 0.5F, 0.5F, 0.5F, 0.5F, 0.9F, 1, 0.9F);
    found = detect();
    CHECK(found.size() == 1U && found[0].x == 0 && found[0].width > 0 && found[0].width < 116 * 3);

    for (int i = 0; i < 80; ++i) {
        CHECK(std::string(nodes::cocoLabel(i)) != "unknown");
    }
    CHECK(std::string(nodes::cocoLabel(-1)) == "unknown" && std::string(nodes::cocoLabel(80)) == "unknown");
}

void testDuplicates()
{
    // 相邻格子检测到同一个目标：只留得分最高的
    g_fake_rknn.reset();
    g_fake_rknn.put(2, 0, 10, 10, 0.5F, 0.5F, 0.5F, 0.5F, 0.7F, 0, 0.9F);
    g_fake_rknn.put(2, 0, 10, 11, 0.1F, 0.5F, 0.5F, 0.5F, 0.95F, 0, 0.9F);
    std::vector<AiDetection> found = detect();
    CHECK(found.size() == 1U && near(found[0].score, 0.855, 0.01));

    // 位置相同但类别不同：都保留。得分次序和出现次序相反，旧代码在这里会用错类别。
    g_fake_rknn.reset();
    g_fake_rknn.put(2, 0, 10, 10, 0.5F, 0.5F, 0.5F, 0.5F, 0.6F, 0, 0.9F);
    g_fake_rknn.put(2, 0, 10, 11, 0.1F, 0.5F, 0.5F, 0.5F, 0.7F, 1, 0.9F);
    g_fake_rknn.put(2, 0, 11, 10, 0.5F, 0.1F, 0.5F, 0.5F, 0.8F, 0, 0.9F);
    g_fake_rknn.put(2, 0, 11, 11, 0.1F, 0.1F, 0.5F, 0.5F, 0.9F, 1, 0.9F);
    found = detect();
    CHECK(found.size() == 2U && found[0].class_id == 1 && found[1].class_id == 0);
    CHECK(found.size() == 2U && near(found[0].score, 0.81, 0.01) && near(found[1].score, 0.72, 0.01));

    // 同类但离得远：都保留，按得分排列
    g_fake_rknn.reset();
    g_fake_rknn.put(2, 0, 8, 3, 0.5F, 0.5F, 0.5F, 0.5F, 0.6F, 0, 0.9F);
    g_fake_rknn.put(2, 0, 8, 15, 0.5F, 0.5F, 0.5F, 0.5F, 0.9F, 0, 0.9F);
    found = detect();
    CHECK(found.size() == 2U && found[0].score > found[1].score && found[0].x > found[1].x);

    // 目标很多时有上限
    g_fake_rknn.reset();
    for (int column = 0; column < 80; column += 4) {
        for (int row = 20; row < 60; row += 5) {
            g_fake_rknn.put(0, 0, row, column, 0.5F, 0.5F, 0.5F, 0.5F, 0.9F, 0, 0.9F);
        }
    }
    CHECK(detect().size() == 64U);
}

void testFailures()
{
    Frame frame(1920, 1080);
    AiInferNode node;
    AiResult result;

    // 打不开：说明原因，不泄漏
    g_fake_rknn.reset();
    CHECK(!node.open("/nonexistent.rknn", frame.info) && node.error().find("/nonexistent.rknn") != std::string::npos);
    CHECK(!node.infer(frame.info, result));
    for (const char *name : {"rknn_init", "IN_OUT_NUM", "INPUT_ATTR", "OUTPUT_ATTR"}) {
        g_fake_rknn.reset();
        g_fake_rknn.fail = name;
        CHECK(!node.open(g_model, frame.info) && node.error().find(name) != std::string::npos);
        CHECK(g_fake_rknn.contexts == 0);
    }

    // 不是我们支持的模型
    g_fake_rknn.reset();
    g_fake_rknn.input_count = 2;
    CHECK(!node.open(g_model, frame.info) && g_fake_rknn.contexts == 0);
    g_fake_rknn.reset();
    g_fake_rknn.input_channels = 1;
    CHECK(!node.open(g_model, frame.info) && g_fake_rknn.contexts == 0);
    g_fake_rknn.reset();
    g_fake_rknn.float_output = true;
    CHECK(!node.open(g_model, frame.info) && g_fake_rknn.contexts == 0);
    g_fake_rknn.reset();
    g_fake_rknn.output_count = 2;
    CHECK(!node.open(g_model, frame.info) && g_fake_rknn.contexts == 0);
    g_fake_rknn.reset();
    g_fake_rknn.output_channels = 21;
    CHECK(!node.open(g_model, frame.info) && node.error().find("YOLOv5") != std::string::npos);
    CHECK(g_fake_rknn.contexts == 0);
    media::MediaFrame yuyv = frame.info;
    yuyv.format = V4L2_PIX_FMT_YUYV;
    g_fake_rknn.reset();
    CHECK(!node.open(g_model, yuyv) && g_fake_rknn.contexts == 0);

    // 运行中失败：返回错误而不是“没有目标”，下一帧仍可继续
    for (const char *name : {"rknn_inputs_set", "rknn_run", "rknn_outputs_get"}) {
        g_fake_rknn.reset();
        g_fake_rknn.put(2, 0, 10, 10, 0.5F, 0.5F, 0.5F, 0.5F, 0.9F, 0, 0.9F);
        CHECK(node.open(g_model, frame.info) && node.infer(frame.info, result) && result.detections.size() == 1U);
        g_fake_rknn.fail = name;
        CHECK(!node.infer(frame.info, result) && node.error().find(name) != std::string::npos);
        CHECK(result.detections.empty());
        g_fake_rknn.fail.clear();
        CHECK(node.infer(frame.info, result) && result.detections.size() == 1U);
        CHECK(node.stats().frames == 2U);
        node.close();
        CHECK(g_fake_rknn.contexts == 0 && g_fake_rknn.outputs_held == 0);
    }

    g_fake_rknn.reset();
    CHECK(node.open(g_model, frame.info));
    g_fake_rknn.short_output = true;
    CHECK(!node.infer(frame.info, result) && g_fake_rknn.outputs_held == 0);
    g_fake_rknn.short_output = false;
    media::MediaFrame wrong = frame.info;
    wrong.width = 1280;
    const int runs = g_fake_rknn.runs;
    CHECK(!node.infer(wrong, result) && g_fake_rknn.runs == runs);

    // 重复打开不泄漏；析构时释放
    CHECK(node.open(g_model, frame.info) && g_fake_rknn.contexts == 1);
    {
        RknnModel model;
        CHECK(model.open(g_model) && g_fake_rknn.contexts == 2);
        const std::vector<std::uint8_t> rgb(640U * 640U * 3U);
        CHECK(model.run(rgb.data()) && model.outputs()[0].quantized && g_fake_rknn.outputs_held == 1);
    }
    CHECK(g_fake_rknn.contexts == 1 && g_fake_rknn.outputs_held == 0);
    CHECK(!RknnModel{}.run(nullptr));
}

void testInputAndResult(const std::string &dir)
{
    // 送给 NPU 的是补好边的 RGB
    g_fake_rknn.reset();
    g_fake_rknn.put(2, 0, 10, 10, 0.5F, 0.5F, 0.5F, 0.5F, 0.9F, 63, 0.9F);
    Frame red(1280, 720, 0, 81, 90, 240);
    red.info.seq = 7;
    red.info.pts_ms = 233;
    AiInferNode node;
    AiResult result;
    CHECK(node.open(g_model, red.info) && node.infer(red.info, result));
    CHECK(g_fake_rknn.input.size() == 640U * 640U * 3U);
    CHECK(isColor(g_fake_rknn.input.data(), 10, 10, 114, 114, 114) && isColor(g_fake_rknn.input.data(), 10, 300, 255, 0, 0));
    CHECK(result.frame_seq == 7U && result.pts_ms == 233);

    // 每帧一行，没有目标也写
    const std::string path = dir + "/sub/result.jsonl";
    nodes::AiResultSink sink;
    CHECK(sink.open(path) && sink.path() == path && sink.write(result));
    result.detections.clear();
    result.frame_seq = 8;
    CHECK(sink.write(result));
    std::ifstream file(path);
    std::string first;
    std::string second;
    CHECK(std::getline(file, first) && std::getline(file, second));
    CHECK(first.find("\"frame_seq\":7,\"pts_ms\":233,\"detection_count\":1") != std::string::npos);
    CHECK(first.find("\"class_id\":63,\"label\":\"laptop\"") != std::string::npos);
    CHECK(second.find("\"frame_seq\":8") != std::string::npos && second.find("\"detections\":[]") != std::string::npos);
    CHECK(!nodes::AiResultSink{}.open(g_model + "/x.jsonl"));
}

}  // namespace

int main()
{
    char dir[] = "/tmp/test_ai.XXXXXX";
    if (!mkdtemp(dir)) {
        std::perror("mkdtemp");
        return 1;
    }
    g_model = std::string(dir) + "/fake.rknn";
    std::ofstream(g_model) << "model";

    testLetterbox();
    testDecode();
    testDuplicates();
    testFailures();
    testInputAndResult(dir);

    std::printf("test_ai: checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
