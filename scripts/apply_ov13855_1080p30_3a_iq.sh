#!/usr/bin/env bash
# 设置 OV13855 的 3A 参数：固定帧率并限制最长曝光时间，避免暗光下自动曝光把帧率拉低。
#
# 参数写进系统后一直有效，设一次就够：install_autostart.sh install 会调用它，也可以用 root 手动运行。
# 已经是要求的值时什么都不做；要修改时先备份原文件。
set -euo pipefail

IQ_FILE="${IQ_FILE:-/etc/iqfiles/ov13855_CMK-OT2016-FV1_default.json}"
MAX_EXPOSURE_SEC="${MAX_EXPOSURE_SEC:-0.025}"
FPS_VALUE="${FPS_VALUE:-30}"
RESTART_RKAIQ="${RESTART_RKAIQ:-1}"
RKAIQ_SERVICE="${RKAIQ_SERVICE:-rkaiq_3A.service}"

if [[ ! -f "$IQ_FILE" ]]; then
  echo "apply_ov13855_1080p30_3a_iq: IQ file not found: $IQ_FILE" >&2
  exit 1
fi

tmp="$(mktemp)"
trap 'rm -f "$tmp"' EXIT

# 不需要修改时不写 tmp
python3 - "$IQ_FILE" "$tmp" "$FPS_VALUE" "$MAX_EXPOSURE_SEC" <<'PY'
import copy
import json
import sys

src, dst, fps_value, max_exp = sys.argv[1], sys.argv[2], int(sys.argv[3]), float(sys.argv[4])

with open(src, "r", encoding="utf-8") as f:
    data = json.load(f)
original = copy.deepcopy(data)

scene = data["main_scene"][0]["sub_scene"][0]["scene_isp30"]["ae_calib"]
comm = scene["CommCtrl"]
route = scene["LinearAeCtrl"]["Route"]

comm["AecFrameRateMode"]["isFpsFix"] = 1
comm["AecFrameRateMode"]["FpsValue"] = fps_value

old_time_dot = route["TimeDot"]
new_time_dot = [0.0] + [max_exp for _ in old_time_dot[1:]]
route["TimeDot"] = new_time_dot
route["TimeDot_len"] = len(new_time_dot)

if data != original:
    with open(dst, "w", encoding="utf-8") as f:
        json.dump(data, f, indent="\t", ensure_ascii=False)
        f.write("\n")

    print("AecFrameRateMode.isFpsFix=1")
    print(f"AecFrameRateMode.FpsValue={fps_value}")
    print(f"LinearAeCtrl.Route.TimeDot: {old_time_dot} -> {new_time_dot}")
PY

if [[ ! -s "$tmp" ]]; then
  echo "apply_ov13855_1080p30_3a_iq: already set: $IQ_FILE"
  exit 0
fi

backup="${IQ_FILE}.bak.$(date +%Y%m%d_%H%M%S)"
cp "$IQ_FILE" "$backup"
install -m 0644 "$tmp" "$IQ_FILE"

echo "apply_ov13855_1080p30_3a_iq: backup: $backup"
echo "apply_ov13855_1080p30_3a_iq: updated: $IQ_FILE"

if [[ "$RESTART_RKAIQ" = "1" ]]; then
  systemctl restart "$RKAIQ_SERVICE"
  systemctl is-active "$RKAIQ_SERVICE"
fi
