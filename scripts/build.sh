#!/usr/bin/env bash
# 编译程序，结果在 build/ 中。录像脚本只运行编好的程序，所以第一次使用前和改过代码后都要运行它。
#
# 用法：scripts/build.sh [目标...]    不写目标时编译全部程序和测试，目标见 README“编译目标”
#
# 环境变量（没有设置的保持上一次的选择）：
#   USE_RGA=1                  用 RGA 硬件缩放，需要 librga
#   USE_RKNN_DETECTOR=1        启用 AI 检测和车牌识别
#   RKNN_RT_LIB=<文件.so>      使用别的 RKNN 运行库
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# 只有 record_app 需要 MPP，第一次要联网下载源码
if (($# == 0)) || [[ " $* " == *" record_app "* ]]; then
  compgen -G "$ROOT_DIR/build/mpp-vendored/mpp/librockchip_mpp.so*" >/dev/null || bash "$ROOT_DIR/scripts/build_mpp.sh"
fi

options=()
for name in USE_RGA USE_RKNN_DETECTOR RKNN_RT_LIB; do
  [[ -z "${!name:-}" ]] || options+=("-D$name=${!name}")
done
cmake -S "$ROOT_DIR" -B "$ROOT_DIR/build" "${options[@]}"

targets=()
(($# == 0)) || targets=(--target "$@")
cmake --build "$ROOT_DIR/build" "${targets[@]}" --parallel 4
echo "build: done"
