# AGENTS

本文件是给 AI 编码助手和协作者的仓库约定，项目介绍见 [README.md](README.md)。

## 编译与测试

- 目标平台是 RK3588 上的 Linux。`record_app` 可以在普通 Linux 上编译，真实录像需要开发板；不支持在 Windows 上编译。
- 用 CMake 编译：`cmake -B build && cmake --build build --target record_app`；`USE_RGA`、`USE_RKNN_DETECTOR` 在配置时用 `-D` 指定。新增源文件要写进 `CMakeLists.txt`。
- 项目默认开启 `-Wall -Wextra -Werror`，不要通过关闭告警来通过编译。
- 不依赖硬件的逻辑要有可在普通 Linux 上运行的单元测试。
- 改动代码后，重新编译，并用 `ctest -R <测试名>` 运行 README“测试”一节中对应的测试；修复缺陷时，先补一个能复现它的测试。
- 改动脚本后运行 `bash -n <脚本>` 和 `bash tests/test_scripts.sh`。

## 修改约定

- 本地录像优先：预览、AI、推流的失败不应影响本地录像。
- `src/min_demo/` 用 C，封装 V4L2、MPP、RGA 等底层接口；`src/nodes/` 和 `src/frontend/` 用 C++17；`drivers/` 用 C，遵循内核代码风格。
- 不修改 `third_party/` 中的代码，确有必要时单独提交并说明原因。
- 功能、配置项或命令有变化时，同时更新 README。
- 源码和脚本统一使用 LF 换行。

## 验证结论

- 区分“编译通过”“单元测试通过”和“板端实测通过”，没有实测的要写明未验证。
- 性能数据要写明测试条件、时长、统计位置和对比版本。

## Git 提交

- 提交信息用中文，格式为 `<类型>:<简短描述>`，例如 `fix:修复停止录像时丢失最后一段`。
- 改动较大时可以加正文说明，不超过 300 字符。
- 不加 `Co-Authored-By`、`Generated with` 等署名行。
- 一次提交只做一件事。
- 不提交编译产物、录像文件、运行日志、密码、令牌和服务器地址。
