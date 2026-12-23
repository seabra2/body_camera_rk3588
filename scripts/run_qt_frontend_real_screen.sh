#!/usr/bin/env bash
# 在开发板的屏幕上显示 Qt 界面，要先用 scripts/build.sh 编译。参数原样传给 qt_frontend，例如 --fullscreen。
#
# 有桌面时使用 X11（xcb）；没有桌面时直接输出到屏幕（eglfs），这时总是全屏。
# 自动选择不合适时，用环境变量 QT_QPA_PLATFORM 指定。
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export RECORD_APP_ROOT="$ROOT_DIR"

if [[ ! -x "$ROOT_DIR/build/qt_frontend" ]]; then
  echo "run_qt_frontend_real_screen: build/qt_frontend not found, build it first: bash scripts/build.sh" >&2
  exit 1
fi

# 从 SSH 或 root 终端启动时没有这两个变量，要自己找到桌面会话
if [[ -z "${DISPLAY:-}" && -e /tmp/.X11-unix/X0 ]]; then
  export DISPLAY=:0
fi
if [[ -z "${XAUTHORITY:-}" && -r /var/run/lightdm/root/:0 ]]; then
  export XAUTHORITY=/var/run/lightdm/root/:0
fi

if [[ -z "${QT_QPA_PLATFORM:-}" ]]; then
  if [[ -z "${DISPLAY:-}" && -e /dev/dri/card0 ]]; then
    export QT_QPA_PLATFORM=eglfs QT_QPA_EGLFS_INTEGRATION=eglfs_kms
  else
    export QT_QPA_PLATFORM=xcb
  fi
fi
export QT_X11_NO_MITSHM=1  # root 使用普通用户的桌面时，共享内存会失败，表现为窗口空白

echo "run_qt_frontend_real_screen: platform=$QT_QPA_PLATFORM display=${DISPLAY:-<none>}"
exec "$ROOT_DIR/build/qt_frontend" "$@"
