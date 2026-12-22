#!/usr/bin/env bash
set -euo pipefail

IQ_FILE="${IQ_FILE:-/etc/iqfiles/ov13855_CMK-OT2016-FV1_default.json}"
MAX_EXPOSURE_SEC="${MAX_EXPOSURE_SEC:-0.02}"
FPS_VALUE="${FPS_VALUE:-30}"
RESTART_RKAIQ="${RESTART_RKAIQ:-1}"
RKAIQ_SERVICE="${RKAIQ_SERVICE:-rkaiq_3A.service}"

if [[ ! -f "$IQ_FILE" ]]; then
  echo "apply_ov13855_1080p30_3a_iq: IQ file not found: $IQ_FILE" >&2
  exit 1
fi

backup="${IQ_FILE}.bak.$(date +%Y%m%d_%H%M%S)"
tmp="$(mktemp)"

cp "$IQ_FILE" "$backup"

python3 - "$IQ_FILE" "$tmp" "$FPS_VALUE" "$MAX_EXPOSURE_SEC" <<'PY'
import json
import sys

src, dst, fps_value, max_exp = sys.argv[1], sys.argv[2], int(sys.argv[3]), float(sys.argv[4])

with open(src, "r", encoding="utf-8") as f:
    data = json.load(f)

scene = data["main_scene"][0]["sub_scene"][0]["scene_isp30"]["ae_calib"]
comm = scene["CommCtrl"]
route = scene["LinearAeCtrl"]["Route"]

comm["AecFrameRateMode"]["isFpsFix"] = 1
comm["AecFrameRateMode"]["FpsValue"] = fps_value

old_time_dot = route["TimeDot"]
new_time_dot = [0.0] + [max_exp for _ in old_time_dot[1:]]
route["TimeDot"] = new_time_dot
route["TimeDot_len"] = len(new_time_dot)

with open(dst, "w", encoding="utf-8") as f:
    json.dump(data, f, indent="\t", ensure_ascii=False)
    f.write("\n")

print("AecFrameRateMode.isFpsFix=1")
print(f"AecFrameRateMode.FpsValue={fps_value}")
print(f"LinearAeCtrl.Route.TimeDot: {old_time_dot} -> {new_time_dot}")
PY

install -m 0644 "$tmp" "$IQ_FILE"
rm -f "$tmp"

echo "apply_ov13855_1080p30_3a_iq: backup: $backup"
echo "apply_ov13855_1080p30_3a_iq: updated: $IQ_FILE"

if [[ "$RESTART_RKAIQ" = "1" ]]; then
  systemctl restart "$RKAIQ_SERVICE"
  systemctl is-active "$RKAIQ_SERVICE"
fi
