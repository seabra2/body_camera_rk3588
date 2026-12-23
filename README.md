# body_camera_rk3588

基于 RK3588 的执法记录仪原型，运行嵌入式 Linux：从 MIPI 摄像头（OV13855）或 USB 摄像头采集视频，经 RGA 预处理和 MPP 硬件编码，与板载麦克风音频一起封装为 MP4，并提供本机屏幕上的 Qt 界面、RTSP 推流和可选的 AI 检测旁路。

> 当前是第一版，**尚未在开发板上验证**。后续计划见 [TODO.md](TODO.md)。

## 架构

```mermaid
flowchart LR
    CAM["OV13855 / RKISP<br/>或 USB 摄像头"] --> SRC["VideoSourceNode<br/>V4L2 MMAP"]
    SRC --> PRE["VideoPreprocessNode<br/>RGA / OSD"]
    PRE --> RQ["录像队列<br/>满则阻塞"]
    PRE --> PQ["预览队列<br/>丢最旧帧"]
    PRE --> AQ["AI 队列<br/>丢最旧帧"]
    RQ --> ENC["VideoEncoderNode<br/>MPP H.264"]
    ENC --> LQ["录像输出队列<br/>不丢数据"]
    ENC --> SQ["推流输出队列<br/>积压则重连"]
    LQ --> MP4["ffmpeg<br/>本地 MP4"]
    SQ --> RTSP["ffmpeg<br/>RTSP"]
    MIC["ES8388 麦克风"] --> AAC["arecord + ffmpeg AAC"]
    AAC --> MP4
    AAC --> RTSP
    PQ --> MJPEG["PreviewNode<br/>HTTP MJPEG，只监听本机"]
    AQ --> AI["AiInferNode<br/>RKNN 目标检测或车牌识别"]
    AI --> JSONL["检测结果 JSONL"]
    AI --> PM["PlateMonitor<br/>车牌去重、比对名单"]
    PM --> REC["车牌记录 JSONL"] --> UP["plate_uploader.py<br/>独立进程，断网补传"]
    MJPEG --> QT["Qt 界面<br/>板子上的屏幕"]
    PM --> QT
```

采集和预处理在主线程串行执行；录像、预览、AI 各有一个工作线程和一条有界队列，预览或 AI 变慢时只丢自己的帧，出错或打不开时只关闭自己，录像继续。画面直接写到共用的内存，由各分支共用，不再各自复制。

编码后的数据再分发给各路输出，每路有独立的队列、写线程和 ffmpeg 进程。推流断开或卡住时自动重连，麦克风失灵时改为只录视频，都不会中断本地录像。

## 功能状态

“已实现”表示代码已完成，并在电脑上用单元测试或模拟设备验证过；**所有功能都还没有上板验证**。

| 功能 | 状态 |
|---|---|
| 1080p30 / 720p30 录像 | 已实现，待上板验证；产品配置中仅开放这两档 |
| USB 摄像头（MJPEG）720p30 | 代码已接入，只在电脑上用模拟摄像头验证过，未用真实摄像头和开发板验证；可以在界面中选择 |
| 时间水印 | 默认显示时间和设备编号，录像、预览和推流都有。单元测试通过，未上板 |
| 有声 MP4 | 已实现，按采集时间封装，掉帧或丢失声音后仍然对齐；在电脑上用假麦克风和真实 ffmpeg 验证过，未上板。麦克风和摄像头自身的延迟未测量，可用 `AUDIO_OFFSET_MS` 修正 |
| 分段录像，中断后仍可播放 | 默认 3 分钟一段，每秒写盘一次；在电脑上用真实 ffmpeg 和强制结束进程验证过，未验证真正断电，未上板 |
| 循环覆盖和重点标记 | 空间不足时删除最旧的分段，标记为重点的不删；按键、Qt 界面和 `record_app_control.sh` 开始的录像默认打开。单元测试通过，未上板 |
| 预录 | 待机时在内存中保留最近几秒，开始录像时写在开头；默认不启用。用假摄像头和真实 ffmpeg 测试通过，未上板 |
| 实时预览 | 已实现，待上板验证；通过本机的 HTTP MJPEG 传给 Qt 界面，默认只有板子自己能访问。没有网页，远程看实时画面用 RTSP |
| AI 检测旁路 | 集成现成的 YOLOv5s 模型，默认不编译；只输出 JSONL，不叠框 |
| 车牌识别 | 检测车牌、拉正后读出车牌号和颜色，支持双层车牌；逐帧输出到 JSONL。单元测试通过，用真实模型在电脑上核对过，未上板；模型要自己转换 |
| 车牌记录和名单比对 | 多帧投票，一辆车一条记录，可以查到在哪个录像的第几秒；命中名单时自动标记重点、Qt 界面显示红色提示、指示灯闪烁。用假的 NPU 和真实 ffmpeg 测试通过，未上板 |
| 车牌上传 | 独立进程，断网时留在本地，恢复后补传，后台按编号去重；自带测试后台。在电脑上测试过断网、后台卡住和强制结束，未上板。字段名参考 GA/T 1400，没有按标准编码，不能直接对接标准平台。可以和推流使用同一台服务器 |
| 4K30 | 实验性，未验证，未开放 |
| RTSP 推流 | 代码已接入，支持断线重连；在电脑上用 RTSP 服务器 MediaMTX v1.23.0 验证过正常观看、服务器重启、卡住和密码错误，未上板，也没有在真实网络中验证 |
| 实体按键和指示灯 | 驱动和应用已写完，编译和单元测试已通过，未上板 |
| 录像中断后接着录 | 录像程序中途出错退出时，保存已录到的部分，自动录到新文件；连续失败几次后停下并报错。用假的录像程序测试通过，未上板 |
| 开机自启 | 开机后启动按键程序，不自动录像；关机前停止并保存录像；填了后台地址时自动上传车牌。按键和保存录像的服务在虚拟机上用真实的 systemd 和假的录像程序验证过，未上板 |
| 60 fps | 未验证，未开放；取决于传感器驱动是否提供该模式 |

## 目录

| 路径 | 内容 |
|---|---|
| `src/app/` | 程序入口：`record_app`（后端）、`qt_frontend`（界面）、`record_panel_app`（按键和指示灯） |
| `src/frontend/` | Qt 界面：录像流程控制、预览接收、状态显示 |
| `src/nodes/` | 媒体节点与主流程 `RecordAppPipeline.cpp` |
| `src/min_demo/` | V4L2、MPP、RGA、OSD 等底层 C 模块，以及模拟摄像头程序 |
| `drivers/` | 内核驱动：[录像按键和指示灯](drivers/record_panel/README.md) |
| `config/`、`configs/` | 采集编码参数、录像档位 |
| `scripts/` | 运行、控制与验证脚本 |
| `systemd/` | 开机自启的服务文件和默认设置 |
| `tools/plate/` | [车牌模型的导出、量化和精度对比](tools/plate/README.md)，在 PC 上运行 |
| `tools/plate_server.py` | 测试用的车牌接收后台 |
| `third_party/` | RKNN 的头文件、运行库和模型，RGA 头文件（只给测试用）；MPP 由 `scripts/build_mpp.sh` 下载编译，不放在仓库里 |
| `docs/` | 架构说明、开发日志、无摄像头验证方法 |

## 快速开始

在开发板上运行，需要 `git`、`gcc`/`g++`、`make`、`cmake`（3.16 或更新）、`pkg-config`、`libjpeg` 开发包、`ffmpeg` 和 `alsa-utils`；使用 `rga720` 模式还需要 `librga`。

```bash
# 1. 检查摄像头、声卡等硬件；默认节点和声卡名不一定适合你的板子，不一致时用
#    RECORD_APP_CAPTURE_DEVICE 和 AUDIO_DEVICE 指定
bash scripts/check_record_app_hardware.sh

# 2. 编译，第一次会联网下载 MPP；改过代码后要重新运行
bash scripts/build.sh record_app

# 3. 录制 10 秒 1080p30 有声 MP4。录像脚本只运行编好的程序，不会编译
bash scripts/run_record_app_live_mux.sh base 10
```

板子不能联网时，先在别的电脑上下载 `scripts/build_mpp.sh` 中指定版本的 MPP 源码，拷到板子后用 `MPP_SOURCE_DIR=<源码目录>` 指定。

输出默认在 `media/test_output/`，脚本结束前会用 `ffprobe` 和 `ffmpeg` 校验文件。

找不到麦克风时仍然录像，只是没有声音。

使用 OV13855 时，暗光下自动曝光可能把帧率拉低。用 root 运行一次 `scripts/apply_ov13855_1080p30_3a_iq.sh` 可以避免：它修改 `/etc/iqfiles/` 中的参数（先备份）并重启 3A 服务，之后一直有效；安装开机自启时会自动设置。录像时不会修改系统的参数。

常用选项：

```bash
# 录像同时开启预览，供 Qt 界面显示画面；从界面开始录像时会自动开启
RECORD_APP_PREVIEW_ENABLE=1 RECORD_APP_PREVIEW_WIDTH=640 RECORD_APP_PREVIEW_HEIGHT=360 \
  bash scripts/run_record_app_live_mux.sh base 60

# 同时推流；record_app 只负责推送，需要先运行一个 RTSP 服务器
RECORD_APP_RTSP_URL=rtsp://<服务器>:8554/live \
  bash scripts/run_record_app_live_mux.sh base 60

# 使用 USB 摄像头录 720p30；先用 v4l2-ctl --list-devices 查看设备节点
RECORD_APP_CAPTURE_DEVICE=/dev/video<编号> bash scripts/run_record_app_live_mux.sh usb 10

# 每段 60 秒；默认 180 秒，设为 0 表示不分段
RECORD_APP_SEGMENT_SEC=60 bash scripts/run_record_app_live_mux.sh base 150

# 剩余空间不足 2 GB 时，自动删除 media/test_output/ 中最旧的分段（直接运行这个脚本时默认不删除）
RECORD_APP_LOOP_MIN_FREE_MB=2048 bash scripts/run_record_app_live_mux.sh base 60

# 查看全部模式和环境变量
bash scripts/run_record_app_live_mux.sh help
```

预览默认只监听 `127.0.0.1`，只有板子自己能访问。调试时想在电脑上看画面，可以设置 `RECORD_APP_PREVIEW_BIND=0.0.0.0`（或修改配置文件中的 `PREVIEW_BIND`），再用播放器打开 `http://<板子IP>:8080/stream.mjpg`。**改成 `0.0.0.0` 后没有密码保护**，同一网络中的人都能看到画面，用完要改回来。

后台启停使用 `scripts/record_app_control.sh start|stop|status`。录像默认分段保存为 `<名称>_part000.mp4`、`<名称>_part001.mp4`……。录像过程中执行 `record_app_control.sh mark`，会把当前分段和前一段标记为重点。录像结束后，旁边会生成 `<名称>.json`，记录实际帧率、编码和写盘耗时等信息；状态和日志分别在 `media/test_output/record_app_status.json` 和 `logs/record_app_control/`。

录像默认在左上角加水印，显示时间和设备编号，用 `RECORD_APP_OSD_ENABLE=0` 关闭。编号用 `RECORD_APP_DEVICE_ID` 设置，默认 `CAM-001`，车牌上传也用它。水印只能显示字母、数字、空格和 `- _ . : /`，其他字符显示成下划线，最多 32 个字符；上传的编号不变。

按键、Qt 界面和命令行都通过 `record_app_control.sh` 录像，使用同一个设置文件 `/etc/default/body-camera`，安装开机自启时会生成，里面有车牌识别和名单的示例。每行写一项“环境变量=值”；已有的环境变量优先，所以界面选择的分辨率和摄像头仍然有效。没有这个文件或某一行写错时，提示后按默认值录像。

这样开始的录像默认打开预览（640×360、10 帧/秒），供 Qt 界面显示，用 `RECORD_APP_PREVIEW_ENABLE=0` 关闭。监听地址见上面的说明。

**这样开始的录像默认会删除旧录像**：剩余空间不足 2048 MB 时，从录像目录（默认 `media/test_output/`）里最旧的、没有标重点的分段开始删，否则写满后录像会停止。用 `RECORD_APP_LOOP_MIN_FREE_MB` 修改，设为 0 则不删除。

需要预录时，先待机再开始。待机期间摄像头和编码器一直工作，不写文件；`start` 之后，录像开头会带上之前的几秒：

```bash
RECORD_APP_PREROLL_SEC=10 bash scripts/record_app_control.sh standby base   # 保留最近 10 秒，1 到 30
RECORD_APP_RECORD_MODE=manual bash scripts/record_app_control.sh start base # 模式要和待机时相同
bash scripts/record_app_control.sh stop                                     # 停止录像；没有开始录像时停止待机
```

图形界面在“录像配置”页可以开启预录，空闲时自动待机。待机会占用摄像头，界面正在显示空闲预览时，不要另外用命令待机。按键程序可以自动待机，见 [录像按键和指示灯](drivers/record_panel/README.md)。

录到 `stop` 为止的录像（`RECORD_APP_RECORD_MODE=manual`，按键和界面都用这种方式）中途出错退出时，会自动接着录到 `<名称>_r1`、`<名称>_r2`……。连续失败时等待时间逐次加倍，默认重试 5 次后停下并报错，用 `RECORD_APP_RESTART_MAX` 修改，设为 0 则不重试。中断期间的画面会丢失。

开机自启用 systemd 实现，先用 `bash scripts/build.sh` 编译全部程序，再安装：

```bash
sudo bash scripts/install_autostart.sh install    # 设置在 /etc/default/body-camera
systemctl status body-camera-panel                # 按键程序，日志用 journalctl -u body-camera-panel 查看
sudo bash scripts/install_autostart.sh uninstall
```

同时安装车牌上传服务 `body-camera-upload`。在 `/etc/default/body-camera` 中填写 `RECORD_APP_PLATE_UPLOAD_URL`（后台地址）和 `RECORD_APP_DEVICE_ID`，再运行 `sudo systemctl restart body-camera-upload` 就开始上传；没有填地址时不运行。它崩溃后自动重启，和按键、录像互不影响。

开机后只启动按键程序和上传服务，按键后才录像。按键程序崩溃时自动重启，正在进行的录像不受影响；正常关机时先停止并保存录像。

图形界面用 `bash scripts/build.sh qt_frontend` 编译，用 `bash scripts/run_qt_frontend_real_screen.sh` 启动，插好 USB 摄像头后在“录像配置”页选择；没有开发板时，编译后运行 `./build/qt_frontend --mock` 可以查看界面。结构说明见 [Qt 界面设计](docs/architecture/Qt界面设计.md)。

## 编译目标

用 CMake 编译（3.16 或更新），程序生成在 `build/` 下：

```bash
cmake -B build                                       # 配置，会列出因缺少依赖而跳过的程序
cmake --build build --parallel 4                     # 编译全部程序和测试
cmake --build build --parallel 4 --target record_app # 只编译一个
```

| 目标 | 内容 |
|---|---|
| `record_app` | 后端，需要 MPP（由 `scripts/build.sh` 准备，也可以单独运行 `scripts/build_mpp.sh`）和 libjpeg |
| `qt_frontend` | Qt 界面，需要 Qt5（Debian/Ubuntu 上是 `qtbase5-dev`） |
| `record_panel_app` | 按键和指示灯程序，需要先加载驱动，见 [drivers/record_panel/](drivers/record_panel/README.md) |
| `fake_producer` | 模拟摄像头 |

选项在配置时用 `-D` 指定，会一直保留，改变后受影响的文件自动重新编译。使用 `scripts/build.sh` 时，前三项用同名的环境变量指定，例如 `USE_RGA=1 bash scripts/build.sh`：

| 选项 | 作用 |
|---|---|
| `-DUSE_RGA=ON` | 启用 RGA 预处理 |
| `-DUSE_RKNN_DETECTOR=ON` | 启用 AI 检测，并编译离线检测工具 `ai_offline_detect` |
| `-DRKNN_RT_LIB=<路径>` | 使用别的 RKNN 运行库，默认用仓库自带的 |
| `-DBUILD_TESTS=OFF` | 不编译单元测试 |

在 x86 电脑上交叉编译 arm64 程序，用法见 `cmake/aarch64-linux-gnu.cmake`。内核驱动不用 CMake，仍由内核的编译系统编译。

使用 `rga720` 模式或 AI，但编译时没有启用时，仍然照常录像，只在日志中提示：缩放改用 CPU，AI 关闭。

AI 检测要在编译和运行时都启用。下面的命令每 5 帧检测一次，结果写到指定的 JSONL 文件；使用 `third_party/rknn_detector/` 中自带的模型，可以用 `RECORD_APP_AI_MODEL` 换成别的 YOLOv5 模型：

```bash
USE_RKNN_DETECTOR=1 bash scripts/build.sh record_app
RECORD_APP_AI_ENABLE=1 RECORD_APP_AI_INTERVAL=5 \
  RECORD_APP_AI_RESULT_PATH=media/test_output/ai.jsonl bash scripts/run_record_app_live_mux.sh base 10
```

识别车牌时换成两个车牌模型，转换方法见 [tools/plate/README.md](tools/plate/README.md)：

```bash
RECORD_APP_AI_ENABLE=1 RECORD_APP_AI_INTERVAL=5 \
  RECORD_APP_AI_MODEL=plate_detect.rknn RECORD_APP_AI_PLATE_MODEL=plate_rec.rknn \
  bash scripts/run_record_app_live_mux.sh base 10

# 不用摄像头，检测 NV12 文件中的每一帧
build/ai_offline_detect frames.nv12 1920 1080 result.jsonl plate_detect.rknn plate_rec.rknn
```

结果中每个车牌多出这几项：`plate` 车牌号（没认出来时为空）、`plate_score` 各个字的概率中最低的一个、`color` 颜色、`double_line` 是否双层、`corners` 原画面中的 4 个角点。每帧最多识别 8 个车牌。

### 检测频率自动调节

板子太热、AI 处理不过来或录像队列满时，程序自动加大检测间隔，恢复后再调回来，把资源留给录像。状态文件中的 `ai_interval` 是当前间隔，`ai_slow_reason` 是减慢的原因。

| 环境变量 | 默认值 | 含义 |
|---|---|---|
| `RECORD_APP_AI_INTERVAL` | 1 | 正常时每隔几帧检测一次，自动调节不会比它更快 |
| `RECORD_APP_AI_MAX_INTERVAL` | 帧率的一半 | 最慢时每隔几帧检测一次；识别车牌时，保证 5 秒内仍能认够 3 次 |
| `RECORD_APP_AI_HOT_C` | 80 | 达到这个温度（℃）就减慢 |
| `RECORD_APP_AI_COOL_C` | 72 | 低于这个温度才开始恢复 |
| `RECORD_APP_AI_ADAPTIVE` | 1 | 设为 0 时固定使用 `RECORD_APP_AI_INTERVAL`，测试性能时使用 |

温度和时间的默认值是估计的，还没有上板调整。

### 车牌记录、名单和上传

识别车牌时，录像旁边会多一个 `<名称>_plates.jsonl`，每辆车一行。同一个车牌号在 5 秒内至少识别到 3 次才记录，个别帧认错一个字不影响结果；之后 60 秒没再看到，下次出现才算新的一条。

名单是 UTF-8 编码的 CSV 文件，每行写“车牌号,原因”，在开始录像时读入，车牌号完全一致才算命中：

```csv
车牌号,原因
京A12345,模拟：套牌
```

```bash
# 通过 record_app_control.sh 启动，命中时才能自动标记重点；直接用运行脚本时只有记录和提醒
RECORD_APP_AI_ENABLE=1 RECORD_APP_AI_INTERVAL=5 \
  RECORD_APP_AI_MODEL=plate_detect.rknn RECORD_APP_AI_PLATE_MODEL=plate_rec.rknn \
  RECORD_APP_PLATE_WATCHLIST=watchlist.csv bash scripts/record_app_control.sh start
# 按键和 Qt 界面也要识别时，把这几项写进 /etc/default/body-camera，路径用绝对路径

# 查一个车牌在哪个录像的第几秒；--hits 只列出命中名单的
python3 scripts/find_plate.py 京A12345
```

上传到后台的方法见下面的“视频和车牌发到同一台服务器”。

命中时，车出现过的分段（以及第一次命中时的前一段）会标记为重点，Qt 界面在预览画面上方显示车牌、原因和时间（留到录像结束，有新的命中就换成新的），录像灯和错误灯交替闪 5 秒。

| 环境变量 | 默认值 | 含义 |
|---|---|---|
| `RECORD_APP_PLATE_MIN_SCORE` | 80 | 识别概率低于这个百分数的不参与投票 |
| `RECORD_APP_PLATE_MIN_VOTES` | 3 | 至少识别到几次才记录 |
| `RECORD_APP_PLATE_WINDOW_MS` | 5000 | 只统计最近这么久的结果 |
| `RECORD_APP_PLATE_REPEAT_SEC` | 60 | 这么久没再看到，下次出现算新的一条 |

这些默认值是估计的，还没有用实拍视频调整过。

### 视频和车牌发到同一台服务器

实时视频和车牌记录分两路发送，用同一台服务器上的两个程序接收：

| 内容 | 服务器上的程序 | 端口 | 断网时 |
|---|---|---|---|
| 实时视频和声音（RTSP） | [MediaMTX](https://github.com/bluenviron/mediamtx)，要自己下载 | 8554 | 丢掉这段时间的画面，恢复后自动重连；本地 MP4 不受影响 |
| 车牌记录（HTTP） | `tools/plate_server.py`，测试用 | 18080 | 留在板子上，恢复后补传 |

```bash
# 服务器：两个程序各开一个终端，MediaMTX 用自带的默认配置
./mediamtx
python3 tools/plate_server.py --db plates.db --bind 0.0.0.0

# 板子：两个地址填同一台服务器的 IP。先设置推流地址，再用脚本或 Qt 界面开始录像
export RECORD_APP_RTSP_URL=rtsp://<服务器IP>:8554/live
RECORD_APP_RECORD_MODE=manual bash scripts/record_app_control.sh start   # 识别车牌时加上前面的环境变量
# 另开一个终端启动上传程序，可以一直开着，不影响录像
python3 scripts/plate_uploader.py --url http://<服务器IP>:18080/VIID/MotorVehicles --device-id CAM-001

# 任意一台电脑：看实时画面，查车牌
ffplay -rtsp_transport tcp rtsp://<服务器IP>:8554/live
curl -G http://<服务器IP>:18080/plates --data-urlencode plate=京A12345
```

长期使用时，不用每次输入：把 `RECORD_APP_RTSP_URL` 和 `RECORD_APP_PLATE_UPLOAD_URL` 写进 `/etc/default/body-camera`，按键和 Qt 界面开始的录像都会推流，车牌由开机自启的 `body-camera-upload` 服务上传。

服务器默认不保存视频，事后回看用板子上的 MP4。两个程序默认都没有密码，只能在可信网络中使用。

在电脑上验证过两路同时工作：同一台虚拟机运行 MediaMTX v1.23.0（默认配置）和 `plate_server.py`，用 ffmpeg 代替录像程序推 20 秒 720p30 H.264 和 AAC，同时上传 5 条编造的车牌，中途停掉车牌后台约 6 秒。5 条全部收到，没有重复；观看端的画面没有中断。没有上板，也没有在真实网络中验证。

## 测试

以下单元测试用假的摄像头驱动、RGA 库、MPP 库、RKNN 库和 ffmpeg 代替真实环境（`test_segment_recording`、`test_ts_writer` 和 `test_record_pipeline` 使用真实的 ffmpeg），不需要开发板。它们验证程序逻辑，不能代替板端测试：

```bash
cmake -B build && cmake --build build --parallel 4
cd build
ctest -j4 --output-on-failure                  # 全部测试
ctest -R test_ai --output-on-failure           # 只运行一项
MEDIAMTX=<mediamtx 程序路径> ctest -R test_segment_recording --output-on-failure  # 可选：向真正的 RTSP 服务器推流，程序要自己下载
```

| 测试 | 内容 |
|---|---|
| `test_config` | 配置文件：默认值、写错时的提示、自带的配置都能读 |
| `test_v4l2_capture` | 取帧、坏帧、丢帧统计、超时、资源释放、MJPEG 解码 |
| `test_preprocess` | 格式转换、去行填充、缩放旋转、水印；RGA 失败时改用 CPU |
| `test_frame_worker` | 共用画面的回收和同步；分支队列：满时等待或丢最旧帧、失败隔离、停止时不丢帧、卡住时限时放弃 |
| `test_ai_rate` | AI 检测频率：温度高、处理不过来、录像队列满时减慢，恢复时不来回变化 |
| `test_preview` | JPEG 颜色、多人观看、观看者卡住时不影响其他人和停止；默认只有本机能访问，没有网页 |
| `test_ai` | 缩放补边、检测框解码和去重、NPU 各步骤失败时的处理 |
| `test_plate` | 车牌解码、拉正和 Python 参考实现一致；没有车牌、多个、倾斜、双层、没认出字、识别失败 |
| `test_plate_events` | 车牌投票和去重、读取名单、写记录、标记重点失败或卡住 |
| `test_plate_upload` | 地址和编号的来源、断网补传、后台出错或卡住、上传中途强制结束、队列满、测试后台的去重和查询 |
| `test_record_panel` | 按键控制录像和标记重点、自动待机、命中名单时闪灯、状态对应的灯、脚本失败或卡住、状态文件损坏 |
| `test_frontend` | Qt 界面：开始和停止的顺序、重点标记、待机预录、选择 USB 摄像头、命中名单的提示、脚本卡住、状态文件损坏、预览重连；需要 Qt5 |
| `test_record_output` | 推流卡住、断开或过几秒才被拒绝，以及麦克风失灵时，本地录像仍然完整；声音时间的推算 |
| `test_segment_recording` | 分段不丢帧，强制结束后仍能播放，掉帧和丢失声音后音画对齐；需要 ffmpeg 带 libx264、libx265 |
| `test_ts_writer` | MPEG-TS 打包：包结构、时间戳、掉帧和超长录像；需要 ffmpeg 带 libx264、libx265 |
| `test_record_pipeline` | 整个录像流程：普通录像、待机预录、开始失败、识别车牌并在录像中找到对应的画面、NPU 出错、过慢或卡死时录像完整；需要 ffmpeg 带 libx264 |
| `test_storage_cleaner` | 循环覆盖：从最旧的开始删，正在录的、重点的和其他文件不能删；系统时间不对时的提示 |
| `test_scripts` | 控制脚本：开始和停止、录像中途失败后接着录、断电后恢复、录像时不编译、编译脚本、读取设置文件、水印的设置、循环覆盖的默认值、安装开机自启、设置摄像头参数 |
| `test_mpp_encoder` | 行填充、直接编码和退回复制的条件、分段输出、硬件超时、资源释放；需要 MPP 头文件，先运行 `scripts/build_mpp.sh` |

没有摄像头时，可以用 `v4l2loopback` 模拟输入，见[没有摄像头时的验证方法](docs/min_demo_usage.md)。

## 已知问题

- AI 检测没有上板：YOLOv5s 只用假的 RKNN 库测试过；车牌模型只在电脑上用 ONNX 版本核对过结果。在 NPU 上的精度和耗时都未验证。
- 待机预录时不运行 AI，预录的那几秒里出现的车牌不会识别。
- 车牌只差一个字的两辆车在 5 秒内先后出现、又没有同时出现在画面里时，可能只记一条。
- 循环覆盖只删录像，不删车牌记录；录像已被删除的，`find_plate.py` 会提示。用同一个文件名重新录像时，旧的车牌记录会被覆盖，没来得及上传的会丢失。
- 开始录像时，如果系统时间早于已有录像或录像程序的修改时间 1 分钟以上，会在日志、状态文件和 Qt 界面中提示，但不阻止录像。时间不对时，水印和车牌记录的时间会错，循环覆盖按修改时间排序，可能先删掉新的录像。系统时间比实际快时发现不了；那时录的像会让改正后的时间显得偏早，一直误报到它们被删除。
- 突然断电会丢失最后几秒录像：没写完的一个分片，加上还没写到磁盘的数据。每秒写盘对存储卡速度和寿命的影响没有测量。
- 录像使用分片 MP4，少数老播放器可能拖动较慢或不显示总时长。
- 界面中的 USB 摄像头固定使用 720p30 MJPEG，不会检查摄像头是否支持；不支持时录像和预览可能启动失败。
- 码流里要标明亮度范围，标错了播放时会发灰或过黑。USB 摄像头（MJPEG）标为 16～235；其他摄像头的实际范围还没有确认，暂时标为 0～255。
- 录像路径上每帧有 1 次 CPU 整帧拷贝（从摄像头读出），之后编码器直接读取这份画面。转换格式或缩放时更多；画面宽度不是 16 的倍数、使用 RGA 或申请不到共享内存时，编码前要再复制一次。直接读取没有上板验证，画面异常时设置 `RECORD_APP_DIRECT_ENCODE=0` 改回复制。
- 麦克风和摄像头自身的延迟没有测量，可能有固定的音画偏移。声卡时钟误差只在单元测试中模拟过，长时间录像的漂移未上板测量。
- 推流时，MediaMTX 默认按收到数据的时刻重新计时，观看端的音画误差在电脑上测到最大 116 ms；在服务器配置中设置 `useAbsoluteTimestamp: yes` 后不超过 10 ms，但推流开始约 5 秒后才有画面。
- 推流地址中的用户名和密码会以明文出现在状态文件、日志和 ffmpeg 的命令行中。
- 掉帧时画面会停住，直到下一帧到来。
- 预览没有鉴权，默认只监听本机；手动改成 `0.0.0.0` 后，同一网络中的人都能看到画面。车牌上传和测试后台也没有鉴权，只能在可信网络中使用。

设计说明见[总体架构设计](docs/architecture/总体架构设计.md)，改动过程见[重构日志](docs/dev_logs/20261222_项目瘦身与重构_开发日志.md)、[AI 检测重写日志](docs/dev_logs/20261222_AI检测重写_开发日志.md)和 [USB 摄像头支持日志](docs/dev_logs/20261222_USB摄像头MJPEG支持_开发日志.md)。
