# 录像面板驱动

一个录像按键和两个指示灯，对应用提供 `/dev/record_panel`。目标内核是 5.10。

> 状态：驱动和设备树片段已用 5.10.226 内核源码交叉编译通过，应用编译和单元测试已通过；**都未上板**。

## 硬件

| 功能 | 引脚 | 接法 |
|---|---|---|
| 录像键 | GPIO4_A0（DHT11 接口） | 外接按键，接在引脚和 GND 之间，按下为低电平 |
| 录像灯 | GPIO1_B4（板载 work1） | 高电平亮 |
| 错误灯 | GPIO1_B5（板载 work2） | 高电平亮 |

引脚来自迅为 iTOP-RK3588 的 SDK 设备树，上板前要对照原理图确认。更换引脚只需要改 `record-panel.dtsi`。

板载按键是 ADC 按键，由驱动定时读电压，没有中断，所以这里外接一个 GPIO 按键。

## 接口

接口定义在 `record_panel.h`，同一时间只允许一个程序打开设备。

| 操作 | 作用 |
|---|---|
| `poll` | 等待按键事件；设备被移除时返回 `POLLERR` 和 `POLLHUP` |
| `read` | 取一个事件：按下或松开，以及消抖完成的时间 |
| `ioctl(RECORD_PANEL_SET_STATE)` | 设置灯：空闲（全灭）、录像中（录像灯亮）、出错（错误灯亮） |

打开设备时会丢掉之前的按键；关闭设备时两个灯都熄灭。

## 设计要点

- **消抖**：按下和松开都会触发中断。中断里只启动 20 ms 的延时任务，抖动会让它重新计时，电平稳定后才读取按键。读电平放在任务里，中断处理就很短。
- **等待按键**：事件放在 16 个元素的队列里，`read` 和 `poll` 在等待队列上休眠，不占用 CPU。
- **并发**：自旋锁保护事件队列，互斥锁保护灯和打开状态。
- **卸载**：先释放中断，再取消延时任务，否则任务可能又被中断启动。通过 sysfs 解绑时应用可能还开着设备，所以用引用计数推迟释放内存，之后的操作返回 `ENODEV`。

## 为什么不用 gpio-keys 和 gpio-leds

内核自带的这两个驱动能完成同样的功能，按键走 input 子系统，灯走 LED 子系统，产品中应该优先使用。自己写是为了练习中断、消抖、等待队列、`poll` 和并发保护。另一个区别是，这里把按键和灯合成了一个录像专用的设备，应用只需要打开一个节点。

## 编译

内核目录必须已经配置并编译过，版本与板子一致：

```bash
make -C drivers/record_panel KDIR=<内核目录> CROSS_COMPILE=aarch64-none-linux-gnu-
```

## 设备树

1. 把 `record-panel.dtsi` 复制到内核的 `arch/arm64/boot/dts/rockchip/`。
2. 在 `topeet-rk3588-linux.dts` 末尾加一行 `#include "record-panel.dtsi"`。它会关闭原来占用这些引脚的 `leds` 和 `dht11` 节点。
3. 重新编译设备树并烧写到板子。

## 应用

`record_panel_app`（`src/app/record_panel_main.cpp`，判断逻辑在 `src/nodes/RecordPanel.cpp`）在项目目录中用 root 运行：

```bash
cmake -B build && cmake --build build --target record_panel_app
./build/record_panel_app                          # 默认用 base 模式录像
RECORD_PANEL_MODE=usb ./build/record_panel_app    # 用 USB 摄像头录像
RECORD_PANEL_PREROLL_SEC=10 ./build/record_panel_app   # 预录：录像开头带上按键之前的 10 秒
```

开机自动启动用 `sudo bash scripts/install_autostart.sh install`，见 [README](../../README.md)。

- 短按在松开时生效：空闲或出错时开始录像，录像时停止。
- 按住 1 秒以上再松开算长按：录像时把当前分段和前一段标记为重点，循环覆盖时不会删除。标记成功后录像灯灭一下，失败则错误灯亮一下。
- 开始或停止还没执行完、正在保存时，按键无效。
- 录像时识别到名单中的车牌，两个灯交替闪 5 秒，录像不受影响。
- 录像灯在保存期间继续亮，熄灭才表示文件已经写完。错误灯亮时再按一次会重新开始录像。
- 退出这个程序不会停止录像，但两个灯会熄灭。
- 启用预录后，空闲时自动待机，录完再回到待机，退出程序时停止待机。待机时灯是灭的，但摄像头和编码器一直工作，耗电更多。出错后不自动待机，下一次按键会按普通方式录像，没有预录。待机会占用摄像头，和界面同时使用时，要在界面的“录像配置”页也启用预录，否则两者会争用摄像头。
- 按键录像用的是 `RECORD_PANEL_MODE` 对应的配置，不是界面里选择的配置。其他设置（AI、名单、预览等）写在 `/etc/default/body-camera`，和界面共用。启动本程序时设置的 `RECORD_APP_*` 环境变量会传给录像脚本，优先于文件。默认打开预览，界面可以看到按键开始的录像。
- 开始录像前会停掉界面的空闲预览，录像结束后由界面重新启动。和界面同时使用还没有测试过。

## 上板检查

```bash
insmod record_panel.ko
dmesg | grep record_panel          # 应该出现 ready
ls -l /dev/record_panel
grep record-panel /proc/interrupts # 按键时计数增加
rmmod record_panel
```
