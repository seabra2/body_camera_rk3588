#!/usr/bin/env bash
# 编译并运行 record_app，录制一个有声 MP4。在前台运行，按 Ctrl+C 停止并保存。
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MODE="${1:-base}"
DURATION="${2:-10}"
RECORD_MODE="${RECORD_APP_RECORD_MODE:-duration}"
export RECORD_APP_SEGMENT_SEC="${RECORD_APP_SEGMENT_SEC:-180}"
VENDORED_LIB_DIR="$ROOT_DIR/build/mpp-vendored/mpp"

say() {
  echo "run_record_app_live_mux: $*"
}

fail() {
  say "$*" >&2
  exit 1
}

usage() {
  cat >&2 <<EOF_USAGE
usage: $0 [base|osd|rga720|rga720-osd|usb] [seconds]

  base        1080p30
  osd         加水印
  rga720      缩放到 720p
  rga720-osd  缩放到 720p 并加水印
  usb         USB 摄像头 720p30，用 RECORD_APP_CAPTURE_DEVICE 指定设备

env（没有设置的项使用 config/ 中对应的配置）:
  RECORD_APP_RECORD_MODE=duration|manual      manual 表示录到收到停止信号为止
  RECORD_APP_LIVE_MUX_OUTPUT=<文件.mp4>       分段时实际生成 文件_part000.mp4、文件_part001.mp4……
  RECORD_APP_SEGMENT_SEC=180                  每段的秒数，0 表示不分段
  RECORD_APP_SYNC_MS=1000                     每隔多少毫秒把录像写到磁盘，0 表示交给系统决定
  RECORD_APP_LOOP_MIN_FREE_MB=2048            剩余空间少于这么多 MB 时，删除同一目录中最旧的分段；默认 0，不删除
  RECORD_APP_CAPTURE_DEVICE=/dev/video11
  RECORD_APP_VIDEO_WIDTH、_HEIGHT、_FPS、_BITRATE_KBPS、_GOP、_PIXFMT
  RECORD_APP_PREVIEW_ENABLE=1                 给界面用的 MJPEG 预览，默认只有本机能访问。另有 _BIND、_PORT、_WIDTH、_HEIGHT、_FPS
  RECORD_APP_RTSP_URL=rtsp://host:8554/live   同时推流
  RECORD_APP_DISABLE_AUDIO=1                  不录声音
  RECORD_APP_PLATE_WATCHLIST=<文件.csv>       识别车牌时比对的名单，每行“车牌号,原因”。启用方法见 README
  AUDIO_DEVICE=plughw:CARD=rockchipes8388,DEV=0
  AUDIO_OFFSET_MS=0                           声音比画面早时用正数推后，晚时用负数提前，-2000 到 2000
  APPLY_REAL_CAMERA_IQ=0                      不修改系统的摄像头参数
  VERIFY=0                                    不校验录好的文件
EOF_USAGE
}

case "$MODE" in
  base) config="real_camera_video_camera0.conf" ;;
  osd) config="real_camera_video_camera0_osd.conf" ;;
  rga720) config="real_camera_video_camera0_rga_720p.conf" ;;
  rga720-osd) config="real_camera_video_camera0_rga_720p_osd.conf" ;;
  usb) config="usb_camera_720p.conf" ;;
  *)
    usage
    exit 1
    ;;
esac
config="$ROOT_DIR/config/$config"
# 大于 0 时先待机预录，录像路径由 record_app_control.sh start 写进 RECORD_APP_ACTIVE_FILE
PREROLL="${RECORD_APP_PREROLL_SEC:-0}"
[[ "$PREROLL" =~ ^[0-9]{1,2}$ ]] || fail "invalid RECORD_APP_PREROLL_SEC=$PREROLL"
PREROLL="$((10#$PREROLL))"
if ((PREROLL > 0)); then
  [[ -n "${RECORD_APP_ACTIVE_FILE:-}" ]] || fail "use record_app_control.sh standby for RECORD_APP_PREROLL_SEC"
  RECORD_MODE=manual
fi
[[ "$RECORD_MODE" == manual || "$RECORD_MODE" == duration ]] || fail "unsupported RECORD_APP_RECORD_MODE=$RECORD_MODE"
[[ "$DURATION" =~ ^[1-9][0-9]*$ ]] || fail "duration must be a positive integer: $DURATION"
[[ "$RECORD_APP_SEGMENT_SEC" =~ ^[0-9]{1,5}$ ]] || fail "invalid RECORD_APP_SEGMENT_SEC=$RECORD_APP_SEGMENT_SEC"

# ---------- 生成本次使用的配置 ----------

runtime_config="$(mktemp /tmp/record_app_live_mux.XXXXXX.conf)"
trap 'rm -f "$runtime_config"' EXIT

config_value() {
  sed -n "s/^$1=//p" "$runtime_config" | tail -n 1
}

# 环境变量有值时，在配置末尾追加一行。同一项以最后一次为准，所以会覆盖前面的值。
override() {
  if [[ -n "$2" ]]; then
    echo "$1=$2" >>"$runtime_config"
  fi
}

{ cat "$config"; echo; } >"$runtime_config"
override DEVICE "${RECORD_APP_CAPTURE_DEVICE:-}"
override WIDTH "${RECORD_APP_VIDEO_WIDTH:-}"
override HEIGHT "${RECORD_APP_VIDEO_HEIGHT:-}"
override FPS "${RECORD_APP_VIDEO_FPS:-}"
override BITRATE "${RECORD_APP_VIDEO_BITRATE_KBPS:+${RECORD_APP_VIDEO_BITRATE_KBPS}000}"
override GOP "${RECORD_APP_VIDEO_GOP:-}"
override PIXEL_FORMAT "${RECORD_APP_VIDEO_PIXFMT:-}"
override PREVIEW_ENABLE "${RECORD_APP_PREVIEW_ENABLE:-}"
override PREVIEW_BIND "${RECORD_APP_PREVIEW_BIND:-}"
override PREVIEW_PORT "${RECORD_APP_PREVIEW_PORT:-}"
override PREVIEW_WIDTH "${RECORD_APP_PREVIEW_WIDTH:-}"
override PREVIEW_HEIGHT "${RECORD_APP_PREVIEW_HEIGHT:-}"
override PREVIEW_FPS "${RECORD_APP_PREVIEW_FPS:-}"
if [[ "$RECORD_MODE" == manual ]]; then
  override FRAME_COUNT 0
else
  override FRAME_COUNT "$((DURATION * $(config_value FPS)))"
fi

if [[ -n "${RECORD_APP_LIVE_MUX_OUTPUT:-}" ]]; then
  output="$RECORD_APP_LIVE_MUX_OUTPUT"
else
  output="$(config_value MP4_OUTPUT_PATH)"
  output="${output%.mp4}_${DURATION}s_record_app_live_mux.mp4"
fi
[[ "$output" == /* ]] || output="$ROOT_DIR/$output"
[[ "$output" == *.mp4 ]] || fail "output must end with .mp4: $output"

# 把 output 对应的录像文件放进数组 files：a.mp4 本身，或者分段 a_part000.mp4、a_part001.mp4……
# 编号要严格匹配，不能把 a_part000_备份.mp4 这类文件算进来
find_files() {
  local stem="${output%.mp4}" file
  files=()
  for file in "$output" "$stem"_part*.mp4; do
    if [[ -f "$file" && "${file#"$stem"}" =~ ^(_part[0-9]{3,})?\.mp4$ ]]; then
      files+=("$file")
    fi
  done
}

# 列出录好的文件，VERIFY=1 时完整解码一遍
check_files() {
  local file
  find_files
  ((${#files[@]} > 0)) || fail "no recording found for $output"
  for file in "${files[@]}"; do
    if [[ "${VERIFY:-1}" == 1 ]]; then
      say "ffprobe $file"
      ffprobe -v error -of default=noprint_wrappers=1 \
        -show_entries stream=index,codec_type,codec_name,width,height,avg_frame_rate,nb_frames,duration,sample_rate,channels \
        "$file"
      say "ffmpeg decode check"
      ffmpeg -nostdin -v error -i "$file" -f null -
    fi
    say "final_mp4=$file"
  done
}

# ---------- 检查设备、编译 ----------

device="$(config_value DEVICE)"
if [[ ! -e "$device" ]]; then
  ls -l /dev/video* >&2 || true
  fail "capture device not found: $device"
fi

# 只有经过 ISP 的 MIPI 摄像头才需要设置，USB 摄像头自己处理画面
if [[ "$MODE" != usb && "${APPLY_REAL_CAMERA_IQ:-1}" == 1 ]]; then
  MAX_EXPOSURE_SEC="${MAX_EXPOSURE_SEC:-0.025}" "$ROOT_DIR/scripts/apply_ov13855_1080p30_3a_iq.sh"
fi

if ! compgen -G "$VENDORED_LIB_DIR/librockchip_mpp.so*" >/dev/null; then
  bash "$ROOT_DIR/scripts/build_mpp.sh"
fi
export LD_LIBRARY_PATH="$VENDORED_LIB_DIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# 重新配置要花时间，会推迟录像开始，所以只在需要时做；源码有改动时 cmake --build 会自己处理。
cache="$ROOT_DIR/build/CMakeCache.txt"
cmake_options=()
reconfigure=0
grep -qsF "MPP_LIBRARY:INTERNAL=$VENDORED_LIB_DIR/" "$cache" || reconfigure=1
# 要求某个选项为指定的值。不需要 RGA 或 AI 时不关闭它们，免得来回切换时反复编译
require_option() {
  cmake_options+=("-D$1=$3")
  grep -qsxF "$1:$2=$3" "$cache" || reconfigure=1
}
if [[ "$MODE" == rga720* ]]; then
  require_option USE_RGA BOOL ON
fi
if [[ "${USE_RKNN_DETECTOR:-0}" == 1 ]]; then
  require_option USE_RKNN_DETECTOR BOOL ON
fi
if [[ -n "${RKNN_RT_LIB:-}" ]]; then
  require_option RKNN_RT_LIB FILEPATH "$RKNN_RT_LIB"
fi
if ((reconfigure)); then
  cmake -S "$ROOT_DIR" -B "$ROOT_DIR/build" "${cmake_options[@]}"
fi
cmake --build "$ROOT_DIR/build" --target record_app --parallel 4

# ---------- 录像 ----------

# 后台停止时，SIGTERM 会发给整个进程组。这里不退出，等 record_app 保存完。
trap : TERM

if ((PREROLL > 0)); then
  say "mode=$MODE standby preroll=${PREROLL}s device=$device"
  RECORD_APP_LIVE_MUX=1 "$ROOT_DIR/build/record_app" -c "$runtime_config"
  if [[ ! -f "$RECORD_APP_ACTIVE_FILE" ]]; then
    say "standby ended without recording"
    exit 0
  fi
  output="$(cat "$RECORD_APP_ACTIVE_FILE")"
  say "output_mp4=$output"
  check_files
  exit 0
fi

mkdir -p "$(dirname "$output")"
find_files
if ((${#files[@]} > 0)); then # 同名的旧录像，包括它的所有分段
  for file in "${files[@]}"; do
    [[ ! -e "${file%.mp4}.keep" ]] || fail "refuse to overwrite marked recording: $file"
  done
  rm -f -- "${files[@]}"
fi
if [[ -n "${RECORD_APP_ACTIVE_FILE:-}" ]]; then # 由 record_app_control.sh 设置。要写到磁盘，断电后才能找到
  echo "$output" >"$RECORD_APP_ACTIVE_FILE.tmp"
  sync "$RECORD_APP_ACTIVE_FILE.tmp"
  mv "$RECORD_APP_ACTIVE_FILE.tmp" "$RECORD_APP_ACTIVE_FILE"
  sync "$(dirname "$RECORD_APP_ACTIVE_FILE")"
fi
say "mode=$MODE record_mode=$RECORD_MODE duration=${DURATION}s device=$device"
say "output_mp4=$output" # record_app_status.py 从日志中读取这一行

RECORD_APP_LIVE_MUX=1 RECORD_APP_LIVE_MUX_OUTPUT="$output" "$ROOT_DIR/build/record_app" -c "$runtime_config"
check_files
