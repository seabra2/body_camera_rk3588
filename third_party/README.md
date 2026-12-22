# 第三方文件

这里的文件来自瑞芯微的公开仓库，内容与下表所列版本完全一致，没有修改。它们各自遵循原来的许可证。

| 文件 | 来源 | 版本 | 许可证 |
|---|---|---|---|
| `rknn_detector/include/rknn_api.h`、`rknn_detector/lib/rknn/librknnrt.so` | [rockchip-linux/rknpu2](https://github.com/rockchip-linux/rknpu2/tree/v1.5.2) | v1.5.2 | BSD-3-Clause，见 [LICENSE](rknn_detector/LICENSE) |
| `rknn_detector/model/RK3588/yolov5s-640-640.rknn` | 同上，`examples/rknn_yolov5_demo` | v1.5.2 | 随 rknpu2 发布；模型源自 YOLOv5，见下文 |
| `rga/*.h` | [airockchip/librga](https://github.com/airockchip/librga/tree/97bff5e9c4) | 1.9.1_[4]（提交 `97bff5e9c4`） | [Apache-2.0](https://www.apache.org/licenses/LICENSE-2.0) |

## 说明

- **YOLOv5 模型**：原项目 [ultralytics/yolov5](https://github.com/ultralytics/yolov5) 使用 AGPL-3.0，瑞芯微修改的版本 [airockchip/yolov5](https://github.com/airockchip/yolov5) 使用 GPL-3.0。这里的模型只用于学习和验证，商用前需要重新确认授权。
- **升级 RKNN**：新版 SDK 在 [airockchip/rknn-toolkit2](https://github.com/airockchip/rknn-toolkit2)，使用瑞芯微自己的许可协议，条款与 BSD-3-Clause 不同。升级前先确认能否再分发；也可以不放进仓库，编译时用 `RKNN_RT_LIB=<路径>` 指定板子上的运行库。
- **MPP**：不在这个目录中，由 `scripts/build_mpp.sh` 下载编译。
