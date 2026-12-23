#ifndef RECORD_DEVICE_APP_TESTS_FAKE_RKNN_HPP
#define RECORD_DEVICE_APP_TESTS_FAKE_RKNN_HPP

#include <cstdint>
#include <string>
#include <vector>

// 假的 RKNN 运行库，输出由测试填写，并能让任意一个接口失败。
// 模型文件的内容决定是哪个模型："plate_detect" 是车牌检测，"plate_read" 是车牌识别，其他都当作 640x640 的 YOLOv5s。
struct FakeRknn {
    enum Model { AnyModel, Yolo, PlateDetect, PlateRead };

    std::string fail;         // 这个接口返回失败，例如 "rknn_run"
    Model fail_model = AnyModel;  // 只让这个模型失败
    int input_count = 1;
    int output_count = 3;
    std::uint32_t input_channels = 3;
    std::uint32_t output_channels = 255;
    bool float_output = false;
    bool short_output = false;
    bool hang = false;        // rknn_run 永远不返回

    int contexts = 0;         // 没有释放的数量
    int outputs_held = 0;
    bool held[4] = {};        // 各个模型的输出是否还没有释放
    int runs = 0;
    std::vector<std::uint8_t> input;  // 最近一次送入的图像
    std::vector<std::int8_t> outputs[3];

    // 车牌检测的 6 路输出，依次为步长 8、16、32 的框和角点
    std::vector<std::int8_t> plate_outputs[6];
    // 车牌识别：第 i 次推理时各个位置上得分最高的字符，用完后都是空白
    struct Reading {
        std::vector<int> characters;
        int color = 0;
    };
    std::vector<Reading> readings;
    std::vector<std::vector<std::uint8_t>> plate_images;  // 每次送入识别模型的图像
    bool plate_float = false;  // 两个车牌模型的输出都是 FP16

    void reset();
    // 在步长 8 << scale 的那一路放一个车牌。corners 为 8 个值，以预设框的宽高为单位，从格子左上角算起。
    void putPlate(int scale, int anchor, int row, int column, float width, float height, float score, bool double_line,
                  const std::vector<float> &corners);
    // 在第 output 路、第 anchor 个预设框、第 row 行 column 列的格子里放一个目标。
    // 数值为 0 到 1，会按模型的量化参数取整。
    void put(int output, int anchor, int row, int column, float x, float y, float width, float height, float objectness,
             int class_id, float probability);
};

extern FakeRknn g_fake_rknn;

#endif
