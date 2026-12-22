#!/usr/bin/env bash
# 检查摄像头和声卡是否就绪，并保存排查问题需要的系统信息。
set -uo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LOG_DIR="$ROOT_DIR/logs/record_app_preflight/$(date +%Y%m%d_%H%M%S)"
VIDEO_DEVICE="${RECORD_APP_CAPTURE_DEVICE:-/dev/video-camera0}"

mkdir -p "$LOG_DIR"

# save <名称> <命令>：把命令和输出保存到日志目录，命令失败也继续
save() {
  { echo "\$ $2"; bash -c "$2"; } >"$LOG_DIR/$1.log" 2>&1 || true
}

save video_nodes 'ls -l /dev/video* /dev/media*; grep . /sys/class/video4linux/*/name'
save video_devices 'v4l2-ctl --list-devices'
save video_formats "v4l2-ctl -d '$VIDEO_DEVICE' --all --list-formats-ext"
save media_topology 'for d in /dev/media*; do echo "== $d"; media-ctl -d "$d" -p; done'
save sound_cards 'cat /proc/asound/cards; arecord -l; arecord -L'
save rkaiq_service 'systemctl status rkaiq_3A.service --no-pager'
save kernel_log "dmesg -T | grep -Ei 'ov13855|rkisp|rkcif|rkaiq|es8388|alsa|snd' | tail -n 260"

result=pass
if [[ -e "$VIDEO_DEVICE" ]]; then
  echo "摄像头：$VIDEO_DEVICE 存在"
else
  result=fail
  echo "摄像头：找不到 $VIDEO_DEVICE。如果有其他 /dev/video 节点，用 RECORD_APP_CAPTURE_DEVICE 指定；"
  echo "        否则查看 kernel_log.log，确认传感器驱动是否加载成功。"
fi
if arecord -l 2>/dev/null | grep '^card '; then
  echo "声卡：以上设备可以录音，用 AUDIO_DEVICE 指定，默认为 plughw:CARD=rockchipes8388,DEV=0"
else
  result=fail
  echo "声卡：没有可以录音的设备。这时录像只有画面，没有声音。"
fi
echo "详细信息：$LOG_DIR"
echo "result=$result"
[[ "$result" == pass ]]
