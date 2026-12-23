#!/usr/bin/env bash
# 边录像边检测，确认 AI 在板子上能正常工作：任何一帧推理失败都算不通过。
#
# 用法：scripts/check_ai_detection_smoke.sh [录像模式] [秒数]
# 要先启用 AI 编译：USE_RKNN_DETECTOR=1 bash scripts/build.sh record_app
# 画面里最好有人，否则只能说明程序能运行，不能说明检测正确。
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

MODE="${1:-base}"
DURATION="${2:-10}"
STAMP="$(date +%Y%m%d_%H%M%S)"
OUT_DIR="$PWD/media/test_output"

export RECORD_APP_AI_ENABLE=1
export RECORD_APP_AI_STRICT=1
export RECORD_APP_AI_INTERVAL="${RECORD_APP_AI_INTERVAL:-5}"
export RECORD_APP_AI_RESULT_PATH="$OUT_DIR/ai_smoke_$STAMP.jsonl"
export RECORD_APP_LIVE_MUX_OUTPUT="$OUT_DIR/ai_smoke_$STAMP.mp4"
export RECORD_APP_STATUS_PATH="$OUT_DIR/ai_smoke_$STAMP.status.json"

bash scripts/run_record_app_live_mux.sh "$MODE" "$DURATION"

python3 - "$RECORD_APP_AI_RESULT_PATH" <<'PY'
import collections
import json
import sys

with open(sys.argv[1], encoding="utf-8") as file:
    frames = [json.loads(line) for line in file]
labels = collections.Counter(item["label"] for frame in frames for item in frame["detections"])
print(f"检测了 {len(frames)} 帧，其中 {sum(bool(frame['detections']) for frame in frames)} 帧有目标")
for label, count in labels.most_common():
    print(f"  {label}: {count}")
sys.exit(0 if frames else "没有检测结果")
PY
