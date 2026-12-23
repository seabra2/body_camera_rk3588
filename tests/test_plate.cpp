// 车牌识别的单元测试：解码、拉正和 Python 参考实现对照，再用假的 RKNN 库测试整个过程。
// 模型的准确率和速度只能在板子上验证。

#include "fake_rknn.hpp"
#include "nodes/AiInferNode.hpp"
#include "nodes/AiResultSink.hpp"
#include "nodes/PlateCropper.hpp"
#include "nodes/PlateDecoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <linux/videodev2.h>
#include <sstream>
#include <string>
#include <vector>

namespace {

using nodes::AiDetection;
using nodes::AiInferNode;
using nodes::AiResult;
using nodes::Corners;
using nodes::PlateBox;
using nodes::Tensor;

int g_checks = 0;
int g_failures = 0;
std::string g_dir;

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

struct Frame {
    std::vector<std::uint8_t> data;
    media::MediaFrame info;

    // padding 为每行多出的字节，填入明显不同的值
    Frame(std::uint32_t width, std::uint32_t height, std::uint32_t padding = 0)
    {
        info.width = width;
        info.height = height;
        info.stride_y = width + padding;
        info.stride_uv = width + padding;
        info.format = V4L2_PIX_FMT_NV12;
        info.size = static_cast<std::size_t>(info.stride_y) * height * 3U / 2U;
        data.assign(info.size, 255);
        info.data = data.data();
        for (std::uint32_t y = 0; y < height; ++y) {
            for (std::uint32_t x = 0; x < width; ++x) {
                luma(x, y) = 126;
                chroma(x, y) = 128;
            }
        }
    }

    std::uint8_t &luma(std::uint32_t x, std::uint32_t y) { return data[static_cast<std::size_t>(y) * info.stride_y + x]; }
    // x 为偶数时是 U，为奇数时是 V
    std::uint8_t &chroma(std::uint32_t x, std::uint32_t y)
    {
        return data[(static_cast<std::size_t>(info.height) + y / 2U) * info.stride_y + x];
    }

    void fill(std::uint32_t left, std::uint32_t top, std::uint32_t right, std::uint32_t bottom, int y, int u, int v)
    {
        for (std::uint32_t row = top; row < bottom; ++row) {
            for (std::uint32_t x = left; x < right; ++x) {
                luma(x, row) = static_cast<std::uint8_t>(y);
                chroma(x, row) = static_cast<std::uint8_t>(x % 2U == 0U ? u : v);
            }
        }
    }
};

// 与 tools/plate/make_test_data.py 中的画面相同
Frame referenceFrame()
{
    Frame frame(1920, 1080, 64);
    for (std::uint32_t y = 0; y < 1080U; ++y) {
        for (std::uint32_t x = 0; x < 1920U; ++x) {
            frame.luma(x, y) = static_cast<std::uint8_t>(std::floor(126 + 60 * std::sin(x / 9.0) + 40 * std::cos(y / 7.0) + 0.5));
            const double wave = x % 2U == 0U ? std::sin(x / 2U / 23.0) : std::cos(y / 2U / 19.0);
            frame.chroma(x, y) = static_cast<std::uint8_t>(std::floor(128 + 40 * wave + 0.5));
        }
    }
    return frame;
}

Tensor tensor(const std::vector<float> &data, std::uint32_t channels, std::uint32_t rows, std::uint32_t columns)
{
    Tensor result;
    result.is_quantized = false;
    result.real = data.data();
    result.channels = channels;
    result.rows = rows;
    result.columns = columns;
    return result;
}

struct Line {
    std::string kind;
    std::vector<double> values;
    std::string text;  // kind 之后的原文
};

void checkPlates(const std::vector<Line> &cells, const std::vector<Line> &expected)
{
    constexpr std::uint32_t kGrid[] = {80, 40, 20};
    std::vector<std::vector<float>> data;
    std::vector<Tensor> outputs;
    for (const std::uint32_t grid : kGrid) {
        data.emplace_back(std::size_t{21} * grid * grid);
        data.emplace_back(std::size_t{24} * grid * grid);
    }
    for (const Line &line : cells) {
        const auto scale = static_cast<std::size_t>(line.values[0]);
        const auto anchor = static_cast<std::size_t>(line.values[1]);
        const std::size_t grid = kGrid[scale];
        const std::size_t cell = static_cast<std::size_t>(line.values[2]) * grid + static_cast<std::size_t>(line.values[3]);
        for (std::size_t i = 0; i < 15U; ++i) {
            const std::size_t channel = i < 7U ? anchor * 7U + i : anchor * 8U + i - 7U;
            data[scale * 2U + (i < 7U ? 0U : 1U)][channel * grid * grid + cell] = static_cast<float>(line.values[4U + i]);
        }
    }
    for (std::size_t i = 0; i < data.size(); ++i) {
        outputs.push_back(tensor(data[i], i % 2U == 0U ? 21U : 24U, kGrid[i / 2U], kGrid[i / 2U]));
    }
    std::reverse(outputs.begin(), outputs.end());  // 按形状区分各路输出，不依赖顺序

    nodes::LetterboxMap map;
    map.top = 140.0F;
    map.scale_x = map.scale_y = 3.0F;
    CHECK(nodes::isPlateDetector(outputs, 640, 640));
    const std::vector<PlateBox> plates = nodes::decodePlates(outputs, 640, map);
    CHECK(plates.size() == expected.size());
    for (std::size_t i = 0; i < std::min(plates.size(), expected.size()); ++i) {
        const PlateBox &plate = plates[i];
        const std::vector<double> &want = expected[i].values;
        CHECK(near(plate.score, want[0], 1e-4) && plate.double_line == (want[1] != 0.0));
        CHECK(near(plate.left, want[2], 0.05) && near(plate.top, want[3], 0.05) && near(plate.right, want[4], 0.05) &&
              near(plate.bottom, want[5], 0.05));
        for (std::size_t c = 0; c < 4U; ++c) {
            CHECK(near(plate.corners[c].x, want[6U + c * 2U], 0.05) && near(plate.corners[c].y, want[7U + c * 2U], 0.05));
        }
    }
}

// 和 Python 参考实现的结果逐项比较
void testReference()
{
    std::ifstream file("tests/fixtures/plate_reference.txt");
    std::vector<Line> lines;
    for (std::string text; std::getline(file, text);) {
        Line line;
        std::istringstream stream(text);
        stream >> line.kind;
        std::getline(stream >> std::ws, line.text);
        std::istringstream numbers(line.text);
        for (double value; numbers >> value;) {
            line.values.push_back(value);
        }
        lines.push_back(line);
    }

    const Frame frame = referenceFrame();
    nodes::PlateCropper cropper(168, 48);
    int decoded = 0;
    int cropped = 0;
    int read = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].kind == "decode") {
            std::vector<Line> cells;
            std::vector<Line> expected;
            for (std::size_t j = i + 1U; j < lines.size() && (lines[j].kind == "cell" || lines[j].kind == "plate"); ++j) {
                (lines[j].kind == "cell" ? cells : expected).push_back(lines[j]);
            }
            checkPlates(cells, expected);
            ++decoded;
        } else if (lines[i].kind == "crop") {
            const std::vector<double> &values = lines[i].values;
            Corners corners;
            for (std::size_t c = 0; c < 4U; ++c) {
                corners[c] = {static_cast<float>(values[1U + c * 2U]), static_cast<float>(values[2U + c * 2U])};
            }
            const std::uint8_t *const bgr = cropper.crop(frame.info, corners, values[0] != 0.0);
            const std::vector<double> &want = lines[i + 1U].values;
            CHECK(bgr != nullptr && want.size() == 6U * 21U * 3U);
            double worst = 0.0;
            for (std::size_t p = 0; bgr && p < want.size(); ++p) {
                const std::size_t row = 4U + p / 63U * 8U;
                const std::size_t column = 4U + p / 3U % 21U * 8U;
                worst = std::max(worst, std::fabs(bgr[(row * 168U + column) * 3U + p % 3U] - want[p]));
            }
            if (worst > 8.0) {
                std::printf("crop %s: worst=%.0f\n", lines[i].text.c_str(), worst);
            }
            CHECK(worst <= 8.0);
            ++cropped;
        } else if (lines[i].kind == "scores") {
            const std::vector<float> scores(lines[i].values.begin(), lines[i].values.end());
            const std::vector<float> colors(lines[i + 1U].values.begin(), lines[i + 1U].values.end());
            const std::vector<Tensor> outputs = {tensor(colors, 5, 1, 1), tensor(scores, 21, 78, 1)};
            CHECK(scores.size() == 21U * 78U && nodes::isPlateReader(outputs));
            const nodes::PlateInfo plate = nodes::readPlate(outputs);
            std::istringstream want(lines[i + 2U].text);
            double confidence = 0.0;
            std::string color;
            std::string text;
            want >> confidence >> color >> text;
            CHECK(near(plate.confidence, confidence, 1e-4) && plate.color == color);
            CHECK((plate.text.empty() ? "-" : plate.text) == text);
            ++read;
        }
    }
    CHECK(decoded == 5 && cropped == 10 && read == 4);
}

void testCropLimits()
{
    Frame frame(640, 480);
    nodes::PlateCropper cropper(168, 48);
    CHECK(!cropper.crop(frame.info, {{{10, 10}, {11, 10}, {11, 11}, {10, 11}}}, false));    // 太小
    CHECK(!cropper.crop(frame.info, {{{10, 10}, {100, 10}, {200, 10}, {300, 10}}}, false));  // 一条线
    CHECK(!cropper.crop(frame.info, {{{10, 10}, {100, 60}, {100, 10}, {10, 60}}}, false));   // 交叉
    // 完全在画面外也不能越界访问
    CHECK(cropper.crop(frame.info, {{{-900, -900}, {-700, -900}, {-700, -850}, {-900, -850}}}, true));
    CHECK(cropper.crop(frame.info, {{{5000, 5000}, {5200, 5000}, {5200, 5050}, {5000, 5050}}}, false));

    // 双层车牌：上半部分在左边，下半部分在右边
    frame.fill(100, 100, 300, 140, 81, 90, 240);   // 红
    frame.fill(100, 140, 300, 200, 41, 240, 110);  // 蓝
    const std::uint8_t *const bgr = cropper.crop(frame.info, {{{100, 100}, {299, 100}, {299, 199}, {100, 199}}}, true);
    const auto at = [&](std::size_t x, std::size_t y) { return bgr + (y * 168U + x) * 3U; };
    CHECK(bgr && at(40, 20)[2] > 240 && at(40, 20)[0] < 10);
    CHECK(bgr && at(120, 30)[0] > 240 && at(120, 30)[2] < 10);
}

// 字符在识别模型中的编号
constexpr int kJing = 1;   // 京
constexpr int kLu = 16;    // 鲁
constexpr int kGua = 36;   // 挂
constexpr int kDigit = 42;
constexpr int kA = 52;

std::vector<AiDetection> detect(AiInferNode &node, const Frame &frame)
{
    AiResult result;
    CHECK(node.infer(frame.info, result));
    return result.detections;
}

void testPlates()
{
    const std::string detector = g_dir + "/detect.rknn";
    const std::string reader = g_dir + "/read.rknn";
    Frame frame(1920, 1080);

    for (const bool plate_float : {false, true}) {  // INT8 和 FP16 的模型
        g_fake_rknn.reset();
        g_fake_rknn.plate_float = plate_float;
        AiInferNode node;
        CHECK(node.open(detector, frame.info, reader) && g_fake_rknn.contexts == 2);

        // 没有车牌：不运行识别模型
        CHECK(detect(node, frame).empty() && g_fake_rknn.plate_images.empty() && g_fake_rknn.runs == 1);

        // 倾斜的单层车牌和端正的双层车牌。步长 16 的第 1 个预设框为 43x55
        g_fake_rknn.putPlate(1, 1, 20, 10, 0.6F, 0.3F, 0.9F, false, {-1.0F, -0.4F, 1.4F, 0.0F, 1.4F, 0.4F, -1.0F, 0.0F});
        g_fake_rknn.putPlate(1, 1, 20, 30, 0.6F, 0.5F, 0.7F, true, {-1.0F, -0.4F, 1.0F, -0.4F, 1.0F, 0.6F, -1.0F, 0.6F});
        g_fake_rknn.readings = {{{0, kJing, kJing, 0, kA, kDigit + 1, 0, kDigit + 1, kDigit + 2, kDigit + 3, kDigit + 4}, 1},
                                {{kLu, 0, kA + 1, kDigit + 3, kDigit + 6, kDigit + 8, kDigit + 2, kGua}, 4}};
        // 第一个车牌所在的位置涂成蓝色
        frame.fill(300, 450, 720, 620, 41, 240, 110);
        const std::vector<AiDetection> found = detect(node, frame);
        CHECK(found.size() == 2U && g_fake_rknn.plate_images.size() == 2U);
        if (found.size() == 2U && found[0].plate && found[1].plate) {
            const nodes::PlateInfo &first = *found[0].plate;
            const nodes::PlateInfo &second = *found[1].plate;
            CHECK(std::string(found[0].label) == "plate" && found[0].class_id == 0 && near(found[0].score, 0.9, 0.01));
            CHECK(first.text == "京A11234" && std::string(first.color) == "蓝色" && !first.double_line && first.confidence > 0.99F);
            CHECK(found[1].class_id == 1 && second.text == "鲁B3682挂" && std::string(second.color) == "黄色" && second.double_line);
            // 左上角 = (格子 160 - 43, 320 - 0.4*55 - 灰边 140) * 3
            CHECK(near(first.corners[0].x, 351, 1.5) && near(first.corners[0].y, 474, 1.5) && near(first.corners[1].y, 540, 1.5));
            // 中心 = 格子中心 (168, 328)，宽 = (0.6*2)^2*43
            CHECK(near(found[0].x + found[0].width / 2.0, 504, 2) && near(found[0].width, 185.8, 3));
            // 送去识别的是从原画面取的图，通道顺序为 BGR
            const std::vector<std::uint8_t> &image = g_fake_rknn.plate_images[0];
            const std::size_t middle = (24U * 168U + 84U) * 3U;
            CHECK(image[middle] > 240 && image[middle + 1U] < 10 && image[middle + 2U] < 10);
        }
        CHECK(node.stats().frames == 2U && node.stats().plates == 2U);

        // 没认出字：车牌仍然保留，车牌号为空
        g_fake_rknn.plate_images.clear();
        g_fake_rknn.readings.clear();
        const std::vector<AiDetection> unread = detect(node, frame);
        CHECK(unread.size() == 2U && unread[0].plate && unread[0].plate->text.empty() && unread[0].plate->confidence == 0.0F);

        // 识别失败：整帧算失败，不返回残缺的结果，下一帧可以继续
        AiResult result;
        for (const char *name : {"rknn_inputs_set", "rknn_run", "rknn_outputs_get"}) {
            g_fake_rknn.fail = name;
            g_fake_rknn.fail_model = FakeRknn::PlateRead;
            CHECK(!node.infer(frame.info, result) && result.detections.empty() && node.error().find(name) != std::string::npos);
            g_fake_rknn.fail.clear();
            CHECK(node.infer(frame.info, result) && result.detections.size() == 2U);
        }

        // 角点挤在一起的是误检；落在灰边里的也不要
        g_fake_rknn.reset();
        g_fake_rknn.plate_float = plate_float;
        g_fake_rknn.putPlate(1, 1, 20, 10, 0.6F, 0.3F, 0.9F, false, std::vector<float>(8, 0.0F));
        g_fake_rknn.putPlate(1, 1, 2, 30, 0.6F, 0.3F, 0.9F, false, {-1, -0.4F, 1, -0.4F, 1, 0.4F, -1, 0.4F});
        CHECK(detect(node, frame).empty() && g_fake_rknn.plate_images.empty());

        // 一帧里车牌很多时有上限，避免识别太久
        for (int column = 2; column < 40; column += 3) {
            g_fake_rknn.putPlate(1, 0, 25, column, 0.5F, 0.4F, 0.9F, false, {-1, -0.4F, 1, -0.4F, 1, 0.4F, -1, 0.4F});
        }
        CHECK(detect(node, frame).size() == 8U);
    }
}

void testOpen()
{
    const std::string detector = g_dir + "/detect.rknn";
    const std::string reader = g_dir + "/read.rknn";
    const std::string yolo = g_dir + "/yolo.rknn";
    const Frame frame(1920, 1080);
    AiInferNode node;

    // 模型搭配不对：说明原因，不泄漏
    const struct {
        std::string model, plate_model, error;
    } cases[] = {{detector, "", "also needed"},
                 {yolo, reader, "not a plate detection model"},
                 {detector, yolo, "not a plate reading model"},
                 {reader, "", "not a YOLOv5"},
                 {detector, "/nonexistent.rknn", "/nonexistent.rknn"}};
    for (const auto &c : cases) {
        g_fake_rknn.reset();
        CHECK(!node.open(c.model, frame.info, c.plate_model) && node.error().find(c.error) != std::string::npos);
        CHECK(g_fake_rknn.contexts == 0);
    }
    for (const char *name : {"rknn_init", "IN_OUT_NUM", "INPUT_ATTR", "OUTPUT_ATTR"}) {
        g_fake_rknn.reset();
        g_fake_rknn.fail = name;
        g_fake_rknn.fail_model = FakeRknn::PlateRead;
        CHECK(!node.open(detector, frame.info, reader) && node.error().find(name) != std::string::npos);
        CHECK(g_fake_rknn.contexts == 0);
    }

    // 换回普通模型后不再识别车牌
    g_fake_rknn.reset();
    CHECK(node.open(detector, frame.info, reader) && node.open(yolo, frame.info) && g_fake_rknn.contexts == 1);
    g_fake_rknn.put(2, 0, 10, 10, 0.5F, 0.5F, 0.5F, 0.5F, 0.9F, 0, 0.9F);
    const std::vector<AiDetection> found = detect(node, frame);
    CHECK(found.size() == 1U && std::string(found[0].label) == "person" && !found[0].plate);
    node.close();
    CHECK(g_fake_rknn.contexts == 0 && g_fake_rknn.outputs_held == 0);
}

void testResultFile()
{
    AiResult result;
    AiDetection item;
    item.class_id = 1;
    item.label = "plate";
    item.score = 0.9F;
    item.plate = nodes::PlateInfo{"鲁B3682挂", 0.876F, "黄色", true, {{{1.4F, 2.6F}, {-3, 4}, {5, 6}, {7, 8}}}};
    result.detections.push_back(item);
    nodes::AiResultSink sink;
    CHECK(sink.open(g_dir + "/result.jsonl") && sink.write(result));
    std::ifstream file(g_dir + "/result.jsonl");
    const std::string line((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK(line.find("\"label\":\"plate\",\"score\":0.900") != std::string::npos);
    CHECK(line.find("\"plate\":\"鲁B3682挂\",\"plate_score\":0.876,\"color\":\"黄色\",\"double_line\":true,"
                    "\"corners\":[1,3,-3,4,5,6,7,8]}]") != std::string::npos);
}

}  // namespace

int main()
{
    char dir[] = "/tmp/test_plate.XXXXXX";
    if (!mkdtemp(dir)) {
        std::perror("mkdtemp");
        return 1;
    }
    g_dir = dir;
    std::ofstream(g_dir + "/detect.rknn") << "plate_detect";
    std::ofstream(g_dir + "/read.rknn") << "plate_read";
    std::ofstream(g_dir + "/yolo.rknn") << "yolo";

    testReference();
    testCropLimits();
    testPlates();
    testOpen();
    testResultFile();

    std::printf("test_plate: checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
