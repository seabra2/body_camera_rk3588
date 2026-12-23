#!/usr/bin/env bash
# 空闲预览：不录像，只让 record_app 提供 HTTP 预览。Qt 界面在没有录像时使用。
# 摄像头和分辨率取自界面中选择的录像配置，水印和录像时相同。
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RUNTIME_DIR="$ROOT_DIR/runtime"
LOG_DIR="$ROOT_DIR/logs/preview_only"
PID_FILE="$RUNTIME_DIR/preview_only.pid"
CONFIG="$RUNTIME_DIR/preview_only.conf"
PORT="${RECORD_APP_IDLE_PREVIEW_PORT:-8081}"
URL="http://127.0.0.1:$PORT/stream.mjpg"
# shellcheck source=scripts/settings.sh
source "$ROOT_DIR/scripts/settings.sh"

# 以 root 运行时，把文件交还给项目目录的所有者，之后普通用户还能继续使用
hand_over() {
  if [[ "$EUID" == 0 ]]; then
    chown --reference="$ROOT_DIR" -- "$@" 2>/dev/null || true
  fi
}

# 除了进程存在，还要确认它是预览进程：重启之后，同一个进程号可能属于别的程序
is_running() {
  local pid
  pid="$(cat "$PID_FILE" 2>/dev/null || true)"
  [[ "$pid" =~ ^[0-9]+$ ]] && [[ "$(tr '\0' ' ' 2>/dev/null <"/proc/$pid/cmdline")" == *preview_only* ]]
}

# 打印录像配置中的摄像头、像素格式、分辨率和帧率。没有选择过时使用默认配置。
profile_config() {
  python3 - "$RUNTIME_DIR/selected_record_profile.json" "$ROOT_DIR/configs/record_profiles/record_profiles.json" <<'PY'
import json
import sys


def read(path):
    try:
        with open(path, encoding="utf-8") as file:
            data = json.load(file)
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


profile = read(sys.argv[1])
if not profile:
    data = read(sys.argv[2])
    profile = next((item for item in data.get("profiles", []) if item.get("id") == data.get("default_profile")), {})
for key in ("video_width", "video_height", "video_fps", "preview_width", "preview_height", "preview_fps"):
    value = profile.get(key)
    if isinstance(value, int) and value > 0:
        print(f"{key.replace('video_', '').upper()}={value}")
if profile.get("pixfmt") in ("NV12", "YUYV", "MJPEG"):
    print("PIXEL_FORMAT=" + profile["pixfmt"])
device = profile.get("device")
if isinstance(device, str) and device.startswith("/dev/") and device.isprintable():
    print("DEVICE=" + device)
PY
}

# 同一项以最后一次为准，所以追加在末尾就能覆盖
write_config() {
  cat "$ROOT_DIR/config/real_camera_video_camera0.conf"
  echo "DEVICE=${RECORD_APP_CAPTURE_DEVICE:-/dev/video-camera0}"
  echo "PREVIEW_ENABLE=1"
  echo "PREVIEW_PORT=$PORT"
  echo "PREVIEW_WIDTH=640"
  echo "PREVIEW_HEIGHT=360"
  osd_config
  profile_config
}

start() {
  local log
  if is_running; then
    echo "preview_only_control: already running pid=$(cat "$PID_FILE") url=$URL"
    return 0
  fi
  if [[ ! -x "$ROOT_DIR/build/record_app" ]]; then
    echo "preview_only_control: build/record_app not found, build it first: bash scripts/build.sh record_app" >&2
    return 1
  fi

  load_settings base # 选择了 USB 摄像头时，profile_config 会换成它的设备
  mkdir -p "$RUNTIME_DIR" "$LOG_DIR"
  write_config >"$CONFIG"
  log="$LOG_DIR/preview_only_$(date +%Y%m%d_%H%M%S).log"
  RECORD_APP_PREVIEW_ONLY=1 RECORD_APP_STATUS_PATH= "$ROOT_DIR/build/record_app" -c "$CONFIG" >"$log" 2>&1 </dev/null &
  echo "$!" >"$PID_FILE"
  hand_over "$RUNTIME_DIR" "$PID_FILE" "$CONFIG" "$LOG_DIR" "$log"

  sleep 0.25
  if ! is_running; then
    tail -n 80 "$log" >&2
    echo "preview_only_control: start failed, log=$log" >&2
    return 1
  fi
  echo "preview_only_control: started pid=$(cat "$PID_FILE") url=$URL log=$log"
}

stop() {
  if is_running; then
    kill -TERM "$(cat "$PID_FILE")" 2>/dev/null || true
    for _ in {1..40}; do
      is_running || break
      sleep 0.2
    done
    if is_running; then
      echo "preview_only_control: failed to stop pid=$(cat "$PID_FILE")" >&2
      return 1
    fi
  fi
  rm -f "$PID_FILE"
  echo "preview_only_control: stopped"
}

status() {
  if is_running; then
    echo "preview_only_control: running pid=$(cat "$PID_FILE") url=$URL"
  else
    echo "preview_only_control: stopped"
  fi
}

case "${1:-status}" in
  start | stop | status) "$1" ;;
  *)
    echo "usage: $0 {start|stop|status}" >&2
    exit 1
    ;;
esac
