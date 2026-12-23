#ifndef RECORD_DEVICE_APP_TESTS_FAKE_RKNN_HPP
#define RECORD_DEVICE_APP_TESTS_FAKE_RKNN_HPP

#include <cstdint>
#include <string>
#include <vector>

// 假的 RKNN 运行库：640x640 的 YOLOv5s，输出由测试填写，并能让任意一个接口失败
struct FakeRknn {
    std::string fail;         // 这个接口返回失败，例如 "rknn_run"
    int input_count = 1;
    int output_count = 3;
    std::uint32_t input_channels = 3;
    std::uint32_t output_channels = 255;
    bool float_output = false;
    bool short_output = false;
    bool hang = false;        // rknn_run 永远不返回

    int contexts = 0;         // 没有释放的数量
    int outputs_held = 0;
    int runs = 0;
    std::vector<std::uint8_t> input;  // 最近一次送入的图像
    std::vector<std::int8_t> outputs[3];

    void reset();
    // 在第 output 路、第 anchor 个预设框、第 row 行 column 列的格子里放一个目标。
    // 数值为 0 到 1，会按模型的量化参数取整。
    void put(int output, int anchor, int row, int column, float x, float y, float width, float height, float objectness,
             int class_id, float probability);
};

extern FakeRknn g_fake_rknn;

#endif
