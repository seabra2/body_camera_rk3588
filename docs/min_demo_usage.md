# 没有摄像头时的验证方法

用虚拟摄像头代替真实摄像头，验证这条链路：

`fake_producer -> v4l2loopback (/dev/video20) -> record_app: V4L2 采集 -> MPP 编码 -> H.264/MP4`

模拟输入跑通不等于真实摄像头链路通过。

## 运行

在开发板上运行，需要 `v4l2loopback` 内核模块和 `ffmpeg`。

```bash
# 1. 创建虚拟摄像头，参数与 config/fake_camera.conf 一致
sudo modprobe v4l2loopback video_nr=20 card_label=fake-record-cam exclusive_caps=0

# 2. 编译 MPP 和程序
bash scripts/build_mpp.sh
cmake -B build
cmake --build build --parallel 4 --target fake_producer record_app

# 3. 终端 A：持续写入模拟画面
./build/fake_producer -c config/fake_camera.conf

# 4. 终端 B：采集并编码 120 帧
./build/record_app -c config/min_demo.conf
```

输出为 `media/test_output/min_demo.h264` 和 `min_demo.mp4`，没有声音。

## 常用配置

在 `config/min_demo.conf` 中修改：

| 配置项 | 作用 |
|---|---|
| `PIXEL_FORMAT` | 输入格式，支持 `YUYV`、`NV12` 和 `MJPEG`；`fake_producer` 只能生成 `YUYV` |
| `RGA_ENABLE`、`RGA_OUTPUT_WIDTH/HEIGHT` | 缩放。用 RGA 硬件需在配置时加 `-DUSE_RGA=ON`；RGA 不可用或连续失败时改用 CPU，输出尺寸不变 |
| `RGA_CROP_ENABLE`、`RGA_CROP_X/Y/W/H` | 裁剪，再缩放到输出尺寸；数值必须是偶数 |
| `RGA_ROTATE` | 顺时针旋转 90、180、270 度，不能和裁剪、缩放同时使用 |
| `OSD_ENABLE` | 叠加时间、设备编号等水印，这个配置默认关闭 |
| `PREVIEW_ENABLE`、`PREVIEW_PORT` | HTTP MJPEG 预览，地址是 `http://127.0.0.1:<端口>/stream.mjpg`，默认只有本机能访问 |
