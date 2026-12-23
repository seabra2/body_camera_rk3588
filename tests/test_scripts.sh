#!/usr/bin/env bash
# 控制脚本的测试。用假的 record_app、cmake、ffprobe 代替真实环境，每组测试使用自己的临时目录，同时运行。
set -uo pipefail

SOURCE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK_DIR="$(mktemp -d /tmp/test_scripts.XXXXXX)"
unset "${!RECORD_APP_@}" VERIFY AUDIO_DEVICE
export PATH="$WORK_DIR/bin:$PATH"

check() {
  echo x >>"$ROOT/checks"
  if ! eval "$1"; then
    echo "FAIL ${BASH_SOURCE[1]}:${BASH_LINENO[0]}: $1"
    echo x >>"$ROOT/failures"
  fi
}

field() {
  python3 -c 'import json, sys; print(json.load(open(sys.argv[1])).get(sys.argv[2]))' "${2:-$STATUS}" "$1"
}

control() {
  "$ROOT/scripts/record_app_control.sh" "$@" >"$ROOT/output" 2>&1
}

# 录像程序实际使用的配置项，写了多次时以最后一次为准
conf() {
  grep "^$1=" "$ROOT/used.conf" | tail -n 1
}

wait_until() {
  for _ in {1..100}; do
    eval "$1" && return 0
    sleep 0.1
  done
  return 1
}

# ---------- 假的外部程序 ----------

mkdir "$WORK_DIR/bin"
cat >"$WORK_DIR/bin/cmake" <<'FAKE'
#!/bin/bash
echo "$*" >>"$ROOT/cmake_calls"
FAKE
# 内容以 GOOD 开头的文件才算完整的 MP4
cat >"$WORK_DIR/bin/ffprobe" <<'FAKE'
#!/usr/bin/env python3
import sys
if open(sys.argv[-1]).read().startswith("GOOD"):
    print('{"streams": [{"codec_name": "h264", "width": 1920, "nb_frames": "300"}]}')
else:
    sys.exit("moov atom not found")
FAKE
cat >"$WORK_DIR/record_app" <<'FAKE'
#!/usr/bin/env python3
"""假的录像程序。FAKE_SEGMENTS 是分段数，0 表示不分段。FAKE_MODE：normal、crash（中途退出）、broken（文件不完整）、stubborn（收到 SIGTERM 才停）、nocapture（没有画面）、early（一开始就写出文件）、
flaky（录像中途退出 FAKE_CRASHES 次，之后恢复正常）、dead（中途退出，之后再也启动不了）"""
import json
import os
import shutil
import signal
import sys
import time

mode = os.environ.get("FAKE_MODE", "normal")
root = os.environ["ROOT"]
output = os.environ.get("RECORD_APP_LIVE_MUX_OUTPUT", "")
status_path = os.environ.get("RECORD_APP_STATUS_PATH", "")
if mode in ("flaky", "dead"):
    runs = root + "/runs"
    open(runs, "a").write(output + "\n")
    count = len(open(runs).readlines())
    if mode == "dead" and count > 1:
        mode = "unavailable"
    else:
        mode = "late_crash" if mode == "dead" or count <= int(os.environ.get("FAKE_CRASHES", "1")) else "normal"
stop = []
signal.signal(signal.SIGINT, lambda *_: mode == "stubborn" or stop.append(1))
signal.signal(signal.SIGTERM, lambda *_: stop.append(1))
shutil.copy(sys.argv[2], root + "/used.conf")
json.dump({k: v for k, v in os.environ.items() if k.startswith("RECORD_APP_")}, open(root + "/used_env.json", "w"))


def write(state, **extra):
    if not status_path:
        return
    status = {"state": state, "startup_state": "capturing", "recording_active": state == "running", "last_record_result": "running",
              "restart_count": int(os.environ.get("RECORD_APP_RESTARTS", "0")), "last_record_path": output, "temperature_c": 45.5, "record_profile": "p1", "encoder_input_frames": 300, **extra}
    if mode not in ("nocapture", "unavailable"):
        status["capture_started_at"] = "2026-01-01T00:00:00+0800"
    json.dump(status, open(status_path + ".tmp", "w"))
    os.replace(status_path + ".tmp", status_path)


preroll = "RECORD_APP_PREROLL_SEC" in os.environ
active = os.environ.get("RECORD_APP_ACTIVE_FILE", "")
if preroll:
    captured, mode = mode, "nocapture"  # 待机时还没有录像
    write("standby", last_record_result="none", error_message="")
    while not stop and not os.path.exists(active):
        if captured == "crash":
            sys.exit(1)
        time.sleep(0.02)
    if stop:
        write("stopped", last_record_result="none")
        sys.exit(0)
    mode, output = captured, open(active).read().strip()
if mode == "unavailable":
    write("error", error_code="RECORD_APP_FAILED")
    sys.exit(1)
write("running")


def save():
    count = int(os.environ.get("FAKE_SEGMENTS", "0"))
    names = [f"{output[:-4]}_part{i:03d}.mp4" for i in range(count)] or [output]
    for name in names:
        open(name, "w").write("BAD" if mode == "broken" and name == names[-1] else "GOOD video")


if mode == "early":
    save()
frames = [line for line in open(sys.argv[2]) if line.startswith("FRAME_COUNT=")][-1].strip()
endless = frames == "FRAME_COUNT=0" or "RECORD_APP_PREVIEW_ONLY" in os.environ
deadline = time.time() + (60 if endless else 0.3)
if mode in ("crash", "late_crash") or (mode == "broken" and not endless):  # 录到停止为止时，等测试来停止，不能自己先退出
    deadline = time.time() + 1.5
while not stop and time.time() < deadline:
    time.sleep(0.02)
if mode == "nocapture":
    sys.exit(1)
if output:
    save()
if mode in ("crash", "late_crash", "broken"):
    write("error", error_code="RECORD_APP_FAILED")
    sys.exit(1)
write("stopped")
FAKE
chmod +x "$WORK_DIR"/bin/* "$WORK_DIR/record_app"

# 建一个和仓库结构相同的临时目录
setup() {
  export ROOT="$WORK_DIR/$1 目录"  # 路径中有空格和中文
  mkdir -p "$ROOT/build/mpp-vendored/mpp" "$ROOT/media"
  cp -r "$SOURCE_DIR/scripts" "$SOURCE_DIR/config" "$SOURCE_DIR/configs" "$ROOT/"
  cp "$WORK_DIR/record_app" "$ROOT/build/"
  touch "$ROOT/build/mpp-vendored/mpp/librockchip_mpp.so" "$ROOT/camera" "$ROOT/checks" "$ROOT/failures"
  export RECORD_APP_CAPTURE_DEVICE="$ROOT/camera" RECORD_APP_STOP_TIMEOUT_SEC=2 RECORD_APP_SETTINGS_FILE="$ROOT/settings"
  STATUS="$ROOT/media/test_output/record_app_status.json"
}

# ---------- 测试 ----------

# 手动模式：开始、重复开始、查询、停止
test_manual() {
  local mp4="$ROOT/media/a.mp4"
  export RECORD_APP_RECORD_MODE=manual RECORD_APP_LIVE_MUX_OUTPUT="$mp4" RECORD_APP_VIDEO_BITRATE_KBPS=8000
  export RECORD_APP_VIDEO_WIDTH=1280 RECORD_APP_PREVIEW_ENABLE=1
  check 'control start'
  check 'wait_until "[[ \$(field state) == running ]]"'
  check 'grep -q "^FRAME_COUNT=0$" "$ROOT/used.conf"'
  check '[[ "$(grep ^WIDTH= "$ROOT/used.conf" | tail -n 1)" == WIDTH=1280 ]]'
  check '[[ "$(grep ^BITRATE= "$ROOT/used.conf" | tail -n 1)" == BITRATE=8000000 ]]'
  check '[[ "$(grep ^PREVIEW_ENABLE= "$ROOT/used.conf" | tail -n 1)" == PREVIEW_ENABLE=1 ]]'
  check '[[ "$(grep ^PREVIEW_BIND= "$ROOT/used.conf" | tail -n 1)" == PREVIEW_BIND=127.0.0.1 ]]'
  check '[[ "$(field RECORD_APP_STARTED_AT_MS "$ROOT/used_env.json")" =~ ^[0-9]{13}$ ]]'

  local pid
  pid="$(cat "$ROOT/logs/record_app_control/record_app.pid")"
  check 'control start && grep -q "already running pid=$pid" "$ROOT/output"'
  check '[[ "$(field state)" == running ]]'  # 重复开始不能改动正在录像的状态
  check 'control status && grep -q "running pid=$pid" "$ROOT/output"'
  check '[[ "$(field state)" == running ]]'

  check 'control stop && ! grep -q SIGTERM "$ROOT/output"'
  check '! kill -0 "$pid" 2>/dev/null'
  check '[[ "$(field state)" == stopped && "$(field last_record_result)" == stopped ]]'
  check '[[ "$(field recording_active)" == False && "$(field last_record_path)" == "$mp4" ]]'
  check '[[ "$(field last_record_size_bytes)" == 10 && "$(field error_message)" == "" ]]'
  check '[[ "$(field temperature_c)" == 45.5 && "$(field camera_status)" == ok ]]'
  check '(($(field disk_free_bytes) > 0))'
  local info="$ROOT/media/a.json"
  check '[[ "$(field result "$info")" == stopped && "$(field record_profile "$info")" == p1 ]]'
  check '[[ "$(field encoder_input_frames "$info")" == 300 && "$(field output_nb_frames "$info")" == 300 ]]'
  check '[[ "$(field video_bitrate_kbps "$info")" == 8000 ]]'

  check 'control stop && grep -q "not running" "$ROOT/output"'  # 重复停止不改变结果
  check '[[ "$(field last_record_result)" == stopped ]]'
  check 'control status && [[ "$(field last_record_result)" == stopped ]]'
}

# 定时录像：自己结束，不需要停止命令
test_duration() {
  check 'control start rga720 7'
  check 'wait_until "[[ \$(field last_record_result) == completed ]]"'
  check '[[ "$(field state)" == stopped ]]'
  check 'grep -q "^FRAME_COUNT=210$" "$ROOT/used.conf" && grep -q "^RGA_ENABLE=1$" "$ROOT/used.conf"'
  check '[[ "$(field last_record_path)" == "$ROOT/media/test_output/real_camera_video_camera0_rga_720p_7s_record_app_live_mux.mp4" ]]'
  check '[[ ! -e "$ROOT/cmake_calls" ]]'  # 录像时不编译
}

# 录像程序中途退出：能播放的部分要保留，并报告错误
test_crash() {
  export FAKE_MODE=crash
  check 'control start'
  check 'wait_until "[[ \$(field last_record_result) == failed ]]"'
  check '[[ "$(field state)" == error && "$(field last_record_message)" == *已录到的部分已保存* ]]'
  check '[[ "$(field error_code)" == RECORD_APP_FAILED && "$(field error_message)" == *"$ROOT/logs/"* ]]'
  check '[[ "$(field last_record_size_bytes)" == 10 ]]'

  export FAKE_MODE=broken
  check 'control start'
  check 'wait_until "[[ \$(field last_record_result) == failed ]]"'
  check '[[ "$(field last_record_message)" == *没有可用的录像文件* ]]'

  check 'RECORD_APP_RECORD_MODE=manual control start && wait_until "[[ \$(field state) == running ]]" && control stop'
  check '[[ "$(field state)" == error && "$(field last_record_result)" == failed ]]'  # 用户停止时文件也可能不完整

  export FAKE_MODE=normal  # 出错之后还能重新开始，错误要清掉
  check 'control start && wait_until "[[ \$(field last_record_result) == completed ]]"'
  check '[[ "$(field state)" == stopped && "$(field error_code)" == "" && "$(field error_message)" == "" ]]'
}

# 分段录像：结果包括所有分段，旧的分段要清掉，名字相近的文件不能动
test_segments() {
  local base="$ROOT/media/a" info="$ROOT/media/a.json" file
  export RECORD_APP_LIVE_MUX_OUTPUT="$base.mp4" FAKE_SEGMENTS=3
  local others=("${base}_20261222.mp4" "${base}_part000_copy.mp4" "${base}_part01.mp4" "$ROOT/media/ba_part000.mp4")
  for file in "$base.mp4" "${base}_part007.mp4" "${others[@]}"; do echo "GOOD old" >"$file"; done
  check 'control start && wait_until "[[ \$(field last_record_result) == completed ]]"'
  check '[[ "$(field RECORD_APP_SEGMENT_SEC "$ROOT/used_env.json")" == 180 ]]'
  check '[[ "$(field last_record_path)" == "${base}_part002.mp4" && "$(field last_record_size_bytes)" == 30 ]]'
  check '[[ "$(field segments "$info")" == "['"'a_part000.mp4', 'a_part001.mp4', 'a_part002.mp4'"']" ]]'
  check '[[ "$(field output_codec_name "$info")" == h264 && "$(field output_nb_frames "$info")" == None ]]'
  check '[[ "$(field segment_count)" == 3 && "$(field bad_segments "$info")" == "[]" ]]'
  check '[[ ! -e "$base.mp4" && ! -e "${base}_part007.mp4" ]]'
  for file in "${others[@]}"; do check '[[ "$(cat "$file")" == "GOOD old" ]]'; done

  # 最后一段没写完：报告错误，前面的分段仍然算数
  check 'FAKE_MODE=broken control start && wait_until "[[ \$(field last_record_result) == failed ]]"'
  check '[[ "$(field last_record_message)" == *已录到的部分已保存* && "$(field last_record_path)" == "${base}_part001.mp4" ]]'

  # 编号超过三位时按数字排序
  touch "${base}_part1000.mp4" && echo "GOOD video" >"${base}_part999.mp4"
  echo "GOOD video" >"${base}_part1000.mp4"
  check 'python3 "$ROOT/scripts/record_app_status.py" finish "$STATUS" --log "$(cat "$ROOT/logs/record_app_control/record_app.last_log")"'
  check '[[ "$(field last_record_path)" == "${base}_part1000.mp4" ]]'

  # 改成不分段后，旧的分段不能算进来
  check 'RECORD_APP_SEGMENT_SEC=0 FAKE_SEGMENTS=0 control start && wait_until "[[ \$(field last_record_result) == completed ]]"'
  check '[[ "$(field last_record_path)" == "$base.mp4" && ! -e "${base}_part000.mp4" ]]'
  check '[[ "$(field segments "$info")" == None && "$(field output_nb_frames "$info")" == 300 ]]'
  check '! RECORD_APP_SEGMENT_SEC=1m control start && ! RECORD_APP_LIVE_MUX_OUTPUT="$base.mkv" control start'
}

# 重点标记：标记最后两段，已标记的录像不能被同名录像覆盖
test_mark() {
  local base="$ROOT/media/a"
  export RECORD_APP_RECORD_MODE=manual RECORD_APP_LIVE_MUX_OUTPUT="$base.mp4" FAKE_SEGMENTS=3 FAKE_MODE=early
  check '! control mark && grep -q "not recording" "$ROOT/output"'
  check 'control start && wait_until "[[ \$(field state) == running && -e \"${base}_part002.mp4\" ]]"'
  check 'control mark && control mark'  # 重复标记没有影响
  check '[[ ! -e "${base}_part000.keep" && -e "${base}_part001.keep" && -e "${base}_part002.keep" ]]'
  check '[[ "$(field state)" == running ]]'  # 不能改动正在录像的状态
  check 'control stop && [[ "$(field last_record_result)" == stopped ]]'
  check '[[ "$(field kept_segments "$base.json")" == "['"'a_part001.mp4', 'a_part002.mp4'"']" ]]'
  check '! control mark && ! control start && grep -q "refuse to overwrite" "$ROOT/output"'
  check '[[ "$(cat "${base}_part001.mp4")" == "GOOD video" && -e "${base}_part000.mp4" ]]'
}

# 待机预录：待机、开始、停止，以及各种中断
test_standby() {
  local control_dir="$ROOT/logs/record_app_control" base="$ROOT/media/a" pid
  export RECORD_APP_RECORD_MODE=manual FAKE_SEGMENTS=2
  check '! RECORD_APP_PREROLL_SEC=0 control standby && ! RECORD_APP_PREROLL_SEC=31 control standby && ! RECORD_APP_PREROLL_SEC=5s control standby'
  check 'control standby usb && wait_until "[[ \$(field state) == standby ]]"'
  check '[[ "$(field RECORD_APP_PREROLL_SEC "$ROOT/used_env.json")" == 10 && "$(field RECORD_APP_LIVE_MUX_OUTPUT "$ROOT/used_env.json")" == None ]]'
  check 'grep -q "^FRAME_COUNT=0$" "$ROOT/used.conf"'
  pid="$(cat "$control_dir/record_app.pid")"
  check 'control standby usb && grep -q "already running pid=$pid" "$ROOT/output" && ! control mark'

  # 同名录像已经存在：拒绝，继续待机
  echo "GOOD old" >"${base}_part000.mp4"
  check '! RECORD_APP_LIVE_MUX_OUTPUT="$base.mp4" control start usb && grep -q "refuse to overwrite" "$ROOT/output"'
  check '[[ "$(field state)" == standby && "$(cat "${base}_part000.mp4")" == "GOOD old" ]]'
  rm "${base}_part000.mp4"

  check 'RECORD_APP_LIVE_MUX_OUTPUT="$base.mp4" control start usb && grep -q "started from standby pid=$pid" "$ROOT/output"'
  check '[[ "$(field state)" == running && "$(cat "$control_dir/record_app.active")" == "$base.mp4" ]]'
  check 'control start usb && grep -q "already running pid=$pid" "$ROOT/output"'
  check 'control stop && [[ "$(field state)" == stopped && "$(field last_record_result)" == stopped ]]'
  check '[[ "$(field last_record_path)" == "${base}_part001.mp4" && "$(field segment_count)" == 2 ]]'
  check '[[ "$(field result "$base.json")" == stopped && ! -e "$control_dir/record_app.active" ]]'

  # 待机后直接停止：不算失败。没有指定文件名时按时间命名
  check 'control standby && control stop && [[ "$(field state)" == stopped && "$(field last_record_result)" == none ]]'
  check 'control standby && control start && control stop && [[ "$(field last_record_path)" == */record_app_manual_*_part001.mp4 ]]'

  # 模式不同，或者是定时录像：退出待机，按普通方式录像
  check 'control standby usb && control start base && grep -q "standby does not match" "$ROOT/output"'
  check 'wait_until "[[ \$(field state) == running ]]" && [[ "$(field RECORD_APP_PREROLL_SEC "$ROOT/used_env.json")" == None ]]'
  check 'control stop && [[ "$(field last_record_result)" == stopped ]]'
  check 'control standby && RECORD_APP_RECORD_MODE=duration control start base 1 && wait_until "[[ \$(field last_record_result) == completed ]]"'

  # 待机时断电：没有录像需要恢复，之后能重新待机
  check 'control standby && wait_until "[[ -s \"$ROOT/used_env.json\" ]]"'
  kill -KILL -- "-$(cat "$control_dir/record_app.pid")"
  sleep 0.2
  check 'control status && [[ "$(field state)" == stopped && "$(field last_record_result)" == none ]]'
  # 从待机开始录像后断电
  check 'control standby && RECORD_APP_LIVE_MUX_OUTPUT="$ROOT/media/cut.mp4" FAKE_MODE=normal control start'
  echo "GOOD video" >"$ROOT/media/cut_part000.mp4"
  kill -KILL -- "-$(cat "$control_dir/record_app.pid")"
  sleep 0.2
  check 'control status && [[ "$(field last_record_result)" == failed && "$(field last_record_path)" == "$ROOT/media/cut_part000.mp4" ]]'

  check '! FAKE_MODE=crash control standby && [[ "$(field state)" == error && "$(field last_record_result)" == none ]]'
  check '[[ "$(field error_message)" == 待机预录异常中断* ]]'
  check '! RECORD_APP_PREROLL_SEC=5 "$ROOT/scripts/run_record_app_live_mux.sh" base 1 2>"$ROOT/output" && grep -q "standby" "$ROOT/output"'
}

# 录像中途崩溃：保存已录到的部分，接着录到新文件
test_resume() {
  local control_dir="$ROOT/logs/record_app_control" base="$ROOT/media/a" pid
  export RECORD_APP_RECORD_MODE=manual RECORD_APP_LIVE_MUX_OUTPUT="$base.mp4" FAKE_SEGMENTS=2 FAKE_MODE=flaky
  echo "GOOD old" >"${base}_r1_part000.mp4"  # 已有的录像不能被覆盖
  check 'FAKE_CRASHES=2 control start'
  pid="$(cat "$control_dir/record_app.pid")"
  check 'wait_until "[[ \$(field state) == starting && \$(field restart_count) == 1 ]]"'
  check '[[ "$(field last_record_message)" == *正在重新开始* && "$(field error_message)" == "" ]]'
  check 'control start && grep -q "already running pid=$pid" "$ROOT/output"'
  check 'wait_until "[[ \$(field state) == running && \$(field restart_count) == 2 ]]"'
  check '[[ "$(field result "$base.json")" == failed && "$(field result "${base}_r2.json")" == failed ]]'
  check '[[ "$(cat "$control_dir/record_app.active")" == "${base}_r3.mp4" && "$(cat "$control_dir/record_app.pid")" == "$pid" ]]'
  check 'control stop && [[ "$(field state)" == stopped && "$(field last_record_result)" == stopped ]]'
  check '[[ "$(field last_record_path)" == "${base}_r3_part001.mp4" && "$(field result "${base}_r3.json")" == stopped ]]'
  check '[[ "$(cat "${base}_r1_part000.mp4")" == "GOOD old" && "$(cat "${base}_part000.mp4")" == "GOOD video" ]]'

  # 等待重试时停止：很快停下来，不再录
  : >"$ROOT/runs"
  check 'FAKE_CRASHES=9 RECORD_APP_RESTART_DELAY_SEC=60 control start && wait_until "[[ \$(field state) == starting && \$(field restart_count) == 1 ]]"'
  check 'SECONDS=0; control stop && ((SECONDS < 3)) && [[ "$(wc -l <"$ROOT/runs")" == 1 ]]'
  check '[[ "$(field state)" == stopped && "$(field last_record_result)" == failed && "$(field error_message)" == "" ]]'
  check 'control status && [[ "$(field state)" == stopped && "$(field last_record_path)" == "${base}_part001.mp4" ]]'

  # 关掉这个功能，或者是定时录像：和以前一样报告错误
  : >"$ROOT/runs"
  check 'RECORD_APP_RESTART_MAX=0 control start && wait_until "[[ \$(field last_record_result) == failed ]]"'
  check 'wait_until "control status && grep -q \"record_app_control: stopped\" \"$ROOT/output\""'
  check '[[ "$(wc -l <"$ROOT/runs")" == 1 && "$(field state)" == error ]]'
  : >"$ROOT/runs"
  check 'RECORD_APP_RECORD_MODE=duration control start && wait_until "[[ \$(field last_record_result) == failed ]]"'
  check 'wait_until "control status && grep -q \"record_app_control: stopped\" \"$ROOT/output\""'
  check '[[ "$(wc -l <"$ROOT/runs")" == 1 && "$(field state)" == error ]]'
}

# 一直恢复不了：几次之后停下并报错，已录到的部分还在
test_resume_gives_up() {
  local base="$ROOT/media/a"
  export RECORD_APP_RECORD_MODE=manual RECORD_APP_LIVE_MUX_OUTPUT="$base.mp4" FAKE_SEGMENTS=1 FAKE_MODE=dead
  export RECORD_APP_RESTART_MAX=2
  check 'control start && wait_until "[[ \$(field error_message) == 重试多次仍不能继续录像* ]]"'
  check '[[ "$(field state)" == error && "$(field restart_count)" == 2 && "$(field last_record_result)" == failed ]]'
  check '[[ "$(field last_record_path)" == "${base}_part000.mp4" && "$(wc -l <"$ROOT/runs")" == 3 ]]'
  check 'wait_until "control status && grep -q \"record_app_control: stopped\" \"$ROOT/output\""'
  check '[[ "$(field state)" == error && ! -e "$ROOT/logs/record_app_control/record_app.active" ]]'

  # 从待机开始的录像也能接着录，重新开始时不再待机
  : >"$ROOT/runs"
  export FAKE_MODE=flaky
  unset RECORD_APP_LIVE_MUX_OUTPUT
  check 'control standby && RECORD_APP_LIVE_MUX_OUTPUT="$ROOT/media/b.mp4" control start'
  check 'wait_until "[[ \$(field state) == running && \$(field restart_count) == 1 ]]"'
  check '[[ "$(field RECORD_APP_PREROLL_SEC "$ROOT/used_env.json")" == None ]]'
  check 'control stop && [[ "$(field last_record_path)" == "$ROOT/media/b_r1_part000.mp4" ]]'
}

# 开机自启：装到临时目录，检查生成的服务文件
test_autostart() {
  local install="$ROOT/scripts/install_autostart.sh" units="$ROOT/dest/etc/systemd/system" settings="$ROOT/dest/etc/default/body-camera"
  export DESTDIR="$ROOT/dest"
  cp -r "$SOURCE_DIR/systemd" "$ROOT/"
  check '! bash "$install" 2>/dev/null && ! bash "$install" install 2>"$ROOT/output" && grep -q "record_panel_app not found" "$ROOT/output"'
  printf '#!/bin/sh\n' >"$ROOT/build/record_panel_app" && chmod +x "$ROOT/build/record_panel_app"
  check '"$install" install >"$ROOT/output"'
  check 'grep -qxF "ExecStart=\"$ROOT/build/record_panel_app\"" "$units/body-camera-panel.service"'
  check 'grep -qxF "ExecStop=/bin/bash \"$ROOT/scripts/record_app_control.sh\" stop" "$units/body-camera-save.service"'
  check '[[ "$(grep -cxF "RequiresMountsFor=\"$ROOT\"" "$units"/*.service | grep -c ":1$")" == 3 ]]'  # 路径里有空格，要加引号
  check 'grep -qx KillMode=process "$units/body-camera-panel.service" && ! grep -r @ROOT@ "$units"'
  check 'grep -qxF "ExecStart=/usr/bin/python3 \"$ROOT/scripts/plate_uploader.py\"" "$units/body-camera-upload.service"'
  # 上传服务和录像、按键程序没有依赖关系，读同一个设置文件
  check '! grep -E "^(After|Before|Requires|Wants|BindsTo|PartOf|Conflicts)=" "$units/body-camera-upload.service" && ! grep -q upload "$units"/body-camera-{panel,save}.service'
  check '[[ "$(grep -lxF "EnvironmentFile=-/etc/default/body-camera" "$units"/*.service | wc -l)" == 3 ]]'
  check '! grep -v "^#" "$settings" | grep .'  # 默认没有任何设置
  echo RECORD_PANEL_MODE=usb >"$settings"
  check '"$install" install >/dev/null && [[ "$(cat "$settings")" == RECORD_PANEL_MODE=usb ]]'
  check '"$install" uninstall >/dev/null && [[ -z "$(ls "$units")" && -e "$settings" ]]'
  check '((EUID == 0)) || ! DESTDIR= "$install" install 2>/dev/null'
}

# OV13855 的参数：安装时设一次，录像时不碰；设不成也不影响安装和录像
test_camera_params() {
  local install="$ROOT/scripts/install_autostart.sh" iq="$ROOT/dest/etc/iqfiles/ov13855_CMK-OT2016-FV1_default.json"
  export DESTDIR="$ROOT/dest"
  cp -r "$SOURCE_DIR/systemd" "$ROOT/"
  printf '#!/bin/sh\n' >"$ROOT/build/record_panel_app" && chmod +x "$ROOT/build/record_panel_app"
  printf '#!/bin/sh\necho "$*" >>"$ROOT/systemctl_calls"\n' >"$ROOT/systemctl" && chmod +x "$ROOT/systemctl"
  export PATH="$ROOT:$PATH"
  mkdir -p "$(dirname "$iq")"
  cat >"$iq" <<'IQ'
{"main_scene": [{"sub_scene": [{"scene_isp30": {"ae_calib": {
  "CommCtrl": {"AecFrameRateMode": {"isFpsFix": 0, "FpsValue": 0}},
  "LinearAeCtrl": {"Route": {"TimeDot": [0, 0.01, 0.06], "TimeDot_len": 3}}}}}]}]}
IQ
  check '"$install" install >"$ROOT/output" 2>&1 && grep -q "\"FpsValue\": 30" "$iq" && grep -q 0.025 "$iq"'
  check '[[ "$(ls "$iq".bak.* | wc -l)" == 1 && "$(cat "$iq".bak.*)" == *0.06* ]]'
  sleep 1.1  # 备份的名字精确到秒
  check '"$install" install >"$ROOT/output" 2>&1 && [[ "$(ls "$iq".bak.* | wc -l)" == 1 ]]'  # 重复运行不再备份
  check '[[ ! -e "$ROOT/systemctl_calls" ]]'  # 装到别的目录时不能重启本机的服务

  echo '{}' >"$iq"  # 格式不认识
  check '"$install" install >"$ROOT/output" 2>&1 && grep -q "warning: cannot set OV13855" "$ROOT/output" && [[ "$(cat "$iq")" == "{}" ]]'
  rm "$iq"
  check '"$install" install >"$ROOT/output" 2>&1 && ! grep -q OV13855 "$ROOT/output"'
  check 'IQ_FILE="$iq" control start && wait_until "[[ \$(field last_record_result) == completed ]]" && [[ ! -e "$ROOT/systemctl_calls" ]]'
}

# 设置文件：所有途径开始的录像都读它；已有的环境变量优先；不执行其中的命令；写错了也能录像
test_settings() {
  used() { field "$1" "$ROOT/used_env.json"; }
  export RECORD_APP_RECORD_MODE=manual
  # 没有文件：提示后用默认值，打开预览但只监听本机
  check 'control start && grep -q "settings: No such file" "$ROOT/output" && wait_until "[[ \$(field state) == running ]]"'
  check '[[ "$(conf PREVIEW_ENABLE) $(conf PREVIEW_BIND)" == "PREVIEW_ENABLE=1 PREVIEW_BIND=127.0.0.1" ]]'
  check '[[ "$(conf PREVIEW_WIDTH) $(conf PREVIEW_HEIGHT) $(conf PREVIEW_FPS)" == "PREVIEW_WIDTH=640 PREVIEW_HEIGHT=360 PREVIEW_FPS=10" ]]'
  check 'control stop && ! grep -q "No such file" "$ROOT/output"'

  cat >"$ROOT/settings" <<'SETTINGS'
# 注释
; 也是注释
RECORD_APP_AI_ENABLE=1
  RECORD_APP_AI_MODEL = "/opt/模型 1/a\"b\$c.rknn"  
RECORD_APP_AI_PLATE_MODEL='/opt/$HOME/\x.rknn'
RECORD_APP_AI_RESULT_PATH=$(touch "$ROOT/executed")`touch "$ROOT/executed"`
RECORD_APP_PLATE_WATCHLIST=/a\ b.csv # 不是注释
RECORD_APP_VIDEO_WIDTH=640
RECORD_APP_VIDEO_HEIGHT=1
RECORD_APP_VIDEO_HEIGHT=480
RECORD_APP_AI_HOT_C="70
touch "$ROOT/executed"
export RECORD_APP_AI_COOL_C=60
UID=5
RECORD_APP_AI_INTERVAL=\
7
RECORD_APP_PREVIEW_ENABLE=0
SETTINGS
  printf 'RECORD_APP_PLATE_MIN_VOTES=4\r\nRECORD_APP_CONTROL_DIR=%s' "$ROOT/control" >>"$ROOT/settings"  # Windows 换行，末尾没有换行
  check 'RECORD_APP_VIDEO_WIDTH=1280 control start && wait_until "[[ \$(field state) == running ]]"'
  check '[[ "$(grep -c "line .* ignored" "$ROOT/output")" == 3 && ! -e "$ROOT/executed" ]]'
  check '[[ "$(used RECORD_APP_AI_ENABLE) $(used RECORD_APP_AI_INTERVAL) $(used RECORD_APP_PLATE_MIN_VOTES)" == "1 7 4" ]]'
  check '[[ "$(used RECORD_APP_AI_MODEL)" == "/opt/模型 1/a\"b\\\$c.rknn" ]]'
  check '[[ "$(used RECORD_APP_AI_PLATE_MODEL)" == "/opt/\$HOME/\\x.rknn" ]]'
  check '[[ "$(used RECORD_APP_PLATE_WATCHLIST)" == "/a b.csv # 不是注释" && "$(used RECORD_APP_AI_HOT_C)" == None ]]'
  check '[[ "$(conf WIDTH) $(conf HEIGHT) $(conf PREVIEW_ENABLE)" == "WIDTH=1280 HEIGHT=480 PREVIEW_ENABLE=0" ]]'
  check 'control stop && grep -q "record_app_control: stopped" "$ROOT/output" && [[ "$(field last_record_result)" == stopped ]]'

  # 自带的示例去掉注释就能用；待机也读
  sed 's/^#\([A-Z_]*=\)/\1/' "$SOURCE_DIR/systemd/body-camera.default" >"$ROOT/settings"
  check 'control standby && ! grep -q ignored "$ROOT/output" && wait_until "[[ \$(field state) == standby ]]"'
  check '[[ "$(used RECORD_APP_AI_ENABLE) $(used RECORD_APP_PLATE_WATCHLIST)" == "1 /opt/body-camera/watchlist.csv" ]]'
  check 'control start && control stop && [[ "$(field last_record_result)" == stopped ]]'

  # 文件中的摄像头只用于同一类模式
  printf 'RECORD_PANEL_MODE=usb\nRECORD_APP_CAPTURE_DEVICE=%s\n' "$ROOT/camera" >"$ROOT/settings"
  unset RECORD_APP_CAPTURE_DEVICE
  check 'control start usb && wait_until "[[ \$(field state) == running ]]" && [[ "$(conf DEVICE)" == "DEVICE=$ROOT/camera" ]] && control stop'
  check '! control start base && grep -q "not found: /dev/video-camera0" "$ROOT/output"'
}

# 水印：默认打开；设备编号可以改，字库没有的字符和写错的开关不能影响录像；空闲预览的编号和录像相同
test_osd() {
  local run="$ROOT/scripts/run_record_app_live_mux.sh" mode
  export VERIFY=0
  for mode in base rga720 usb; do
    check '"$run" "$mode" 1 >"$ROOT/output" 2>&1'
    check '[[ "$(conf OSD_ENABLE) $(conf OSD_SHOW_REC) $(conf OSD_DEVICE_ID)" == "OSD_ENABLE=1 OSD_SHOW_REC=0 OSD_DEVICE_ID=CAM-001" ]]'
  done
  check 'RECORD_APP_OSD_ENABLE=0 RECORD_APP_DEVICE_ID="JJ-0457 a" "$run" base 1 >"$ROOT/output" 2>&1 && ! grep -q "shown as" "$ROOT/output"'
  check '[[ "$(conf OSD_ENABLE) $(conf OSD_DEVICE_ID)" == "OSD_ENABLE=0 OSD_DEVICE_ID=JJ-0457 a" ]]'
  check 'RECORD_APP_OSD_ENABLE=off RECORD_APP_DEVICE_ID="巡逻车#7 $(printf %0300d 0)" "$run" base 1 >"$ROOT/output" 2>&1'
  check '[[ "$(conf OSD_ENABLE) $(conf OSD_DEVICE_ID)" == "OSD_ENABLE=1 OSD_DEVICE_ID=_7 00000000000000000000000000000" ]]'
  check 'grep -q "RECORD_APP_OSD_ENABLE must be 0 or 1" "$ROOT/output" && grep -q "shown as" "$ROOT/output"'
  check '! "$run" osd 1 2>/dev/null && ! "$run" rga720-osd 1 2>/dev/null'

  echo RECORD_APP_DEVICE_ID=JJ-9 >"$ROOT/settings"
  check 'control start && wait_until "[[ \$(field last_record_result) == completed ]]" && [[ "$(conf OSD_DEVICE_ID)" == OSD_DEVICE_ID=JJ-9 ]]'
  rm "$ROOT/used.conf"
  check '"$ROOT/scripts/preview_only_control.sh" start >/dev/null && wait_until "[[ -s \"$ROOT/used.conf\" ]]"'
  check '[[ "$(conf OSD_DEVICE_ID) $(conf OSD_ENABLE)" == "OSD_DEVICE_ID=JJ-9 OSD_ENABLE=1" ]]'
  check '"$ROOT/scripts/preview_only_control.sh" stop >/dev/null'
}

# 循环覆盖：通过控制脚本录像和待机时默认打开，可以关闭；直接运行录像脚本时不打开
test_loop() {
  local command
  loop() { field RECORD_APP_LOOP_MIN_FREE_MB "$ROOT/used_env.json"; }
  export RECORD_APP_RECORD_MODE=manual
  for command in start standby; do
    check 'control $command && wait_until "[[ \$(field state) =~ running|standby ]]" && [[ "$(loop)" == 2048 ]] && control stop'
    check 'RECORD_APP_LOOP_MIN_FREE_MB=0 control $command && wait_until "[[ \$(field state) =~ running|standby ]]" && [[ "$(loop)" == 0 ]] && control stop'
  done
  check 'RECORD_APP_LOOP_MIN_FREE_MB=4G control start && grep -q "using 2048: 4G" "$ROOT/output"'
  check 'wait_until "[[ \$(field state) == running ]]" && [[ "$(loop)" == 2048 ]] && control stop'
  check 'RECORD_APP_RECORD_MODE=duration VERIFY=0 "$ROOT/scripts/run_record_app_live_mux.sh" base 1 >"$ROOT/output" 2>&1 && [[ "$(loop)" == None ]]'
}

# 启动时就能发现的错误要直接报告，不能把旧文件当成这次的结果
test_start_failure() {
  local old="$ROOT/media/old.mp4"
  echo "GOOD old" >"$old"
  export RECORD_APP_LIVE_MUX_OUTPUT="$old"
  check '! RECORD_APP_CAPTURE_DEVICE=/dev/nonexistent control start'
  check 'grep -q "capture device not found: /dev/nonexistent" "$ROOT/output"'
  check '[[ "$(field state)" == error && "$(field last_record_result)" == failed && "$(field last_record_size_bytes)" == 0 ]]'
  mv "$ROOT/build/record_app" "$ROOT/build/moved"
  check '! control start && grep -q "bash scripts/build.sh" "$ROOT/output" && [[ "$(field state)" == error && "$(field last_record_size_bytes)" == 0 ]]'
  mv "$ROOT/build/moved" "$ROOT/build/record_app"
  check '[[ "$(cat "$old")" == "GOOD old" ]]'  # 没有开始录，旧文件还在
  check '! RECORD_APP_RECORD_MODE=forever control start && ! control start base 0 && ! control start 4k 10'
  check '! control unknown'
}

# 不响应第一次停止时再发 SIGTERM，仍然保存文件
test_stubborn() {
  export FAKE_MODE=stubborn RECORD_APP_RECORD_MODE=manual
  check 'control start && wait_until "[[ \$(field state) == running ]]"'
  check 'control stop && grep -q "sending SIGTERM" "$ROOT/output"'
  check '[[ "$(field last_record_result)" == stopped && "$(field last_record_size_bytes)" == 10 ]]'
}

# 还在等画面时停止：不算录像失败
test_stop_before_capture() {
  export RECORD_APP_RECORD_MODE=manual
  check 'FAKE_MODE=nocapture control start && control stop'
  check '[[ "$(field state)" == stopped && "$(field last_record_result)" == none ]]'
}

# 监护进程没来得及收尾，例如断电：下一次查询时改正状态
test_recover() {
  export RECORD_APP_RECORD_MODE=manual
  local control_dir="$ROOT/logs/record_app_control" pid
  check 'control start && wait_until "[[ \$(field state) == running ]]"'
  pid="$(cat "$control_dir/record_app.pid")"
  kill -KILL -- "-$pid"
  sleep 0.2
  check '[[ "$(field state)" == running ]]'
  check 'control status && [[ "$(field state)" == error && "$(field last_record_result)" == failed ]]'

  # 断电：状态文件损坏，其中一段也坏了。凭标记文件找到录像，逐段检查
  local base="$ROOT/media/cut" active="$control_dir/record_app.active"
  export RECORD_APP_LIVE_MUX_OUTPUT="$base.mp4" FAKE_SEGMENTS=3
  cut_power() {
    check 'FAKE_MODE=early control start && wait_until "[[ \$(field state) == running && -e \"${base}_part002.mp4\" ]]"'
    check '[[ "$(cat "$active")" == "$base.mp4" ]]'
    kill -KILL -- "-$(cat "$control_dir/record_app.pid")"
    sleep 0.2
    rm -f "$base.json"
  }
  cut_power
  echo BAD >"${base}_part001.mp4"
  : >"$STATUS"
  check 'control status && [[ "$(field state)" == error && "$(field last_record_result)" == failed ]]'
  check '[[ "$(field last_record_message)" == *已录到的部分已保存* && "$(field segment_count)" == 3 ]]'
  check '[[ "$(field last_record_path)" == "${base}_part002.mp4" && ! -e "$active" ]]'
  check '[[ "$(field bad_segments "$base.json")" == "['"'cut_part001.mp4'"']" ]]'
  check 'control status && [[ "$(field last_record_result)" == failed ]]'  # 只恢复一次，结果不变

  # 断电后直接开始新的录像：先给上一次补写结果
  cut_power
  check 'RECORD_APP_LIVE_MUX_OUTPUT="$ROOT/media/next.mp4" control start && grep -q "recovering .*cut.mp4" "$ROOT/output"'
  check '[[ "$(field result "$base.json")" == failed && "$(field bad_segments "$base.json")" == "[]" ]]'
  check 'control stop && [[ "$(field last_record_result)" == stopped && ! -e "$active" ]]'

  # 录像已经正常保存，只差最后的检查：不能算失败
  echo "$base.mp4" >"$active"
  echo '{"state": "stopped", "last_record_result": "stopped"}' >"$STATUS"
  check 'control status && [[ "$(field state)" == stopped && "$(field last_record_result)" == stopped ]]'
  check '[[ "$(field last_record_size_bytes)" == 30 && ! -e "$active" ]]'
  unset RECORD_APP_LIVE_MUX_OUTPUT FAKE_SEGMENTS

  # 重启后进程号被别的程序占用：不能当成正在录像，更不能去停它
  setsid sleep 60 &
  pid="$!"
  echo "$pid" >"$control_dir/record_app.pid"
  check 'control stop && grep -q "not running" "$ROOT/output" && kill -0 "$pid"'
  kill "$pid"

  echo '{"state": "runn' >"$STATUS"  # 状态文件损坏
  check 'control status && [[ "$(field state)" == stopped ]]'
  rm "$STATUS"
  check 'control status && [[ "$(field state)" == stopped && "$(field last_record_result)" == none ]]'
}

# 直接运行脚本：只运行编好的程序，校验录像文件
test_run_script() {
  local run="$ROOT/scripts/run_record_app_live_mux.sh"
  rm -r "$ROOT/build/mpp-vendored"  # 录像时不能再去下载 MPP
  printf '#!/bin/sh\necho "$*" >"$ROOT/ffmpeg_call"\n' >"$ROOT/ffmpeg" && chmod +x "$ROOT/ffmpeg"
  check 'PATH="$ROOT:$PATH" VERIFY=1 "$run" base 1 >"$ROOT/output" 2>&1'
  check 'grep -q "\.mp4 -f null -" "$ROOT/ffmpeg_call"'
  check 'grep -q "final_mp4=$ROOT/media/test_output/real_camera_video_camera0_1s_record_app_live_mux.mp4" "$ROOT/output"'
  check 'USE_RKNN_DETECTOR=1 USE_RGA=1 VERIFY=0 "$run" rga720 1 >"$ROOT/output" 2>&1 && [[ ! -e "$ROOT/cmake_calls" ]]'

  # USB 摄像头：使用 MJPEG
  check 'VERIFY=0 "$run" usb 1 >"$ROOT/output" 2>&1'
  check '[[ "$(grep ^PIXEL_FORMAT= "$ROOT/used.conf" | tail -n 1)" == PIXEL_FORMAT=MJPEG ]]'
  check '[[ "$(grep ^WIDTH= "$ROOT/used.conf" | tail -n 1)" == WIDTH=1280 ]]'
  check '! ls /tmp/record_app_live_mux.*.conf 2>/dev/null | xargs -r grep -l "$ROOT/camera" | grep .'  # 临时配置已删除
}

# 编译脚本：需要时准备 MPP，按环境变量设置选项。界面脚本只运行编好的程序
test_build() {
  local build="$ROOT/scripts/build.sh" configure="-S $ROOT -B $ROOT/build" compile="--build $ROOT/build"
  printf 'echo mpp >>"$ROOT/cmake_calls"\n' >"$ROOT/scripts/build_mpp.sh"
  built() {
    rm -f "$ROOT/cmake_calls"
    bash "$build" "$@" >"$ROOT/output" 2>&1 && cat "$ROOT/cmake_calls"
  }
  check '[[ "$(built)" == "$configure"$'"'\n'"'"$compile --parallel 4" ]]'
  check '[[ "$(USE_RGA=1 USE_RKNN_DETECTOR=0 RKNN_RT_LIB=/x/a.so built record_app qt_frontend)" == "$configure -DUSE_RGA=1 -DUSE_RKNN_DETECTOR=0 -DRKNN_RT_LIB=/x/a.so"$'"'\n'"'"$compile --target record_app qt_frontend --parallel 4" ]]'
  rm -r "$ROOT/build/mpp-vendored"
  check '[[ "$(built qt_frontend)" == "$configure"* && "$(built record_app)" == "mpp"$'"'\n'"'"$configure"* && "$(built)" == mpp* ]]'
  printf 'exit 1\n' >"$ROOT/scripts/build_mpp.sh"
  check '! built >/dev/null && [[ ! -e "$ROOT/cmake_calls" ]]'

  local screen="$ROOT/scripts/run_qt_frontend_real_screen.sh"
  export QT_QPA_PLATFORM=offscreen
  check '! "$screen" 2>"$ROOT/output" && grep -q "bash scripts/build.sh" "$ROOT/output"'
  printf '#!/bin/sh\necho "$RECORD_APP_ROOT $*" >"$ROOT/qt_call"\n' >"$ROOT/build/qt_frontend" && chmod +x "$ROOT/build/qt_frontend"
  check '"$screen" --fullscreen >/dev/null && [[ "$(cat "$ROOT/qt_call")" == "$ROOT --fullscreen" && ! -e "$ROOT/cmake_calls" ]]'
}

# 空闲预览
test_preview() {
  local preview="$ROOT/scripts/preview_only_control.sh" pid
  check '"$preview" start >"$ROOT/output"'
  pid="$(cat "$ROOT/runtime/preview_only.pid")"
  check 'wait_until "[[ -s \"$ROOT/used_env.json\" ]]" && [[ "$(field RECORD_APP_PREVIEW_ONLY "$ROOT/used_env.json")" == 1 ]]'
  check '[[ "$(grep ^WIDTH= "$ROOT/used.conf" | tail -n 1)" == WIDTH=1920 ]]'
  check '[[ "$(grep ^PREVIEW_PORT= "$ROOT/used.conf" | tail -n 1)" == PREVIEW_PORT=8081 ]]'
  check '[[ "$(grep ^PREVIEW_BIND= "$ROOT/used.conf" | tail -n 1)" == PREVIEW_BIND=127.0.0.1 ]]'
  check 'grep -q "url=http://127.0.0.1:8081/stream.mjpg" "$ROOT/output"'
  check '"$preview" start | grep -q "already running pid=$pid"'
  check '"$preview" stop && wait_until "! kill -0 $pid 2>/dev/null" && "$preview" stop'  # 结束后要等系统回收才会消失
  check '"$preview" status | grep -q stopped'

  echo '{"id": "x", "video_width": 1280, "video_height": 720, "preview_width": 320, "preview_height": "bad"}' \
    >"$ROOT/runtime/selected_record_profile.json"
  check 'RECORD_APP_IDLE_PREVIEW_PORT=9000 "$preview" start >/dev/null && "$preview" stop >/dev/null'
  check '[[ "$(grep ^WIDTH= "$ROOT/used.conf" | tail -n 1)" == WIDTH=1280 ]]'
  check '[[ "$(grep ^PREVIEW_WIDTH= "$ROOT/used.conf" | tail -n 1)" == PREVIEW_WIDTH=320 ]]'
  check '[[ "$(grep ^PREVIEW_HEIGHT= "$ROOT/used.conf" | tail -n 1)" == PREVIEW_HEIGHT=360 ]]'
  check 'grep -q "^PREVIEW_PORT=9000$" "$ROOT/used.conf"'
  check '[[ "$(grep ^DEVICE= "$ROOT/used.conf" | tail -n 1)" == "DEVICE=$ROOT/camera" ]]'

  # 界面中选择了 USB 摄像头
  echo '{"id": "usb720p30", "mode": "usb", "device": "/dev/v4l/by-id/usb-cam-video-index0", "pixfmt": "MJPEG", "video_width": 1280}' \
    >"$ROOT/runtime/selected_record_profile.json"
  check '"$preview" start >/dev/null && wait_until "grep -q MJPEG \"$ROOT/used.conf\"" && "$preview" stop >/dev/null'
  check '[[ "$(grep ^DEVICE= "$ROOT/used.conf" | tail -n 1)" == DEVICE=/dev/v4l/by-id/usb-cam-video-index0 ]]'
  check '[[ "$(grep ^PIXEL_FORMAT= "$ROOT/used.conf" | tail -n 1)" == PIXEL_FORMAT=MJPEG ]]'
  echo '{"id": "x", "device": "/dev/a\nWIDTH=1", "pixfmt": "bad"}' >"$ROOT/runtime/selected_record_profile.json"
  check '"$preview" start >/dev/null && wait_until "! grep -q MJPEG \"$ROOT/used.conf\"" && "$preview" stop >/dev/null'
  check '! grep -qE "^WIDTH=1$|=bad$|^DEVICE=/dev/a" "$ROOT/used.conf"'
  rm "$ROOT/build/record_app"
  check '! "$preview" start 2>/dev/null'
}

tests=(resume resume_gives_up autostart camera_params settings osd loop manual duration crash segments mark standby start_failure stubborn stop_before_capture recover run_script build preview)
for name in "${tests[@]}"; do
  (setup "$name" && "test_$name") &
done
wait

checks="$(cat "$WORK_DIR"/*/checks | wc -l)"
failures="$(cat "$WORK_DIR"/*/failures | wc -l)"
echo "test_scripts: checks=$checks failures=$failures"
if ((failures > 0)); then
  echo "result=fail，现场保留在 $WORK_DIR"
  exit 1
fi
rm -r "$WORK_DIR"
echo "result=pass"
