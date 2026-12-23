#!/usr/bin/env bash
# 在后台启动、停止录像并维护状态文件。Qt 界面用它控制录像，也可以手动使用。
#
# start 会启动一个监护进程（supervise），由它运行 run_record_app_live_mux.sh，等录像程序退出后
# 检查 MP4、写入结果。监护进程和录像程序在同一个进程组里，PID 文件记录的是监护进程，
# 所以“PID 文件里的进程还在”就表示录像或收尾还没有完成。
#
# 录到 stop 为止的录像中途出错退出时，监护进程保存已录到的部分，再接着录到新文件 <名称>_r1、_r2……
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SELF="$ROOT_DIR/scripts/record_app_control.sh"

# 读取设置文件，这样按键、界面和命令行开始的录像使用同样的设置。已有的环境变量优先，所以界面选择的分辨率
# 和摄像头仍然有效。不用 source，免得执行文件中的命令。读不出来时按默认值录像。
# 停止和查询也要读：文件中可能改了状态文件的位置。
load_settings() {
  local item options=(--quiet) device_given="${RECORD_APP_CAPTURE_DEVICE+1}"
  [[ "$1" != start && "$1" != standby ]] || options=()
  while IFS= read -r -d '' item; do
    [[ -v "${item%%=*}" ]] || export "${item?}" || true
  done < <(python3 "$ROOT_DIR/scripts/read_settings.py" "${options[@]}" "${RECORD_APP_SETTINGS_FILE:-/etc/default/body-camera}")

  # 文件中的摄像头是给 RECORD_PANEL_MODE 用的。界面选了另一类摄像头时，不能拿来用
  if [[ "$1" == start || "$1" == standby ]] && [[ -z "$device_given" && -n "${RECORD_APP_CAPTURE_DEVICE:-}" ]]; then
    if [[ "$2" == usb && "${RECORD_PANEL_MODE:-base}" != usb || "$2" != usb && "${RECORD_PANEL_MODE:-base}" == usb ]]; then
      echo "record_app_control: mode=$2, ignored the camera for mode=$RECORD_PANEL_MODE in settings"
      unset RECORD_APP_CAPTURE_DEVICE
    fi
  fi
}
[[ "${1:-status}" == supervise ]] || load_settings "${1:-status}" "${2:-base}" # 监护进程继承了 start 的环境变量

CONTROL_DIR="${RECORD_APP_CONTROL_DIR:-$ROOT_DIR/logs/record_app_control}"
PID_FILE="$CONTROL_DIR/record_app.pid"
STOP_FILE="$CONTROL_DIR/record_app.stop_requested"  # 存在表示用户要求停止，而不是录满时长
LAST_LOG_FILE="$CONTROL_DIR/record_app.last_log"    # 最近一次录像的日志路径
# 开始录像时写入录像路径，写完结果后删除。断电重启后它还在，说明上一次录像没有收尾
# 待机时由 start 写入，录像程序看到它出现就开始录像
export RECORD_APP_ACTIVE_FILE="$CONTROL_DIR/record_app.active"
export RECORD_APP_MARK_SCRIPT="$SELF" # 识别到名单中的车牌时，录像程序用它标记重点
STANDBY_FILE="$CONTROL_DIR/record_app.standby"      # 待机时存在，内容是录像模式
SNAPSHOT_FILE="$CONTROL_DIR/record_app.interrupted"  # 录像中断时的状态，重试期间使用
RESTART_MAX="${RECORD_APP_RESTART_MAX:-5}"
RESTART_DELAY_SEC="${RECORD_APP_RESTART_DELAY_SEC:-1}"
STOP_TIMEOUT_SEC="${RECORD_APP_STOP_TIMEOUT_SEC:-8}"
STOP_LIMIT_SEC=25  # 界面最多等停止命令 30 秒
export RECORD_APP_STATUS_PATH="${RECORD_APP_STATUS_PATH:-$ROOT_DIR/media/test_output/record_app_status.json}"

usage() {
  cat >&2 <<EOF_USAGE
usage: $0 start [base|osd|rga720|rga720-osd|usb] [seconds]
       $0 standby [base|osd|rga720|rga720-osd|usb]
                    待机：摄像头和编码器一直工作，在内存中保留最近几秒。之后用相同的模式 start，
                    录像开头会带上这几秒。这样开始的录像总是录到 stop 为止
       $0 stop      停止录像或待机
       $0 status
       $0 mark      把正在录的分段和前一段标记为重点，循环覆盖时不删除

env:
  RECORD_APP_RECORD_MODE=duration|manual   manual 表示录到 stop 为止
  RECORD_APP_PREROLL_SEC=10                待机时保留的秒数，1 到 30
  RECORD_APP_RESTART_MAX=5                 录到 stop 为止的录像中途出错时，最多连续重试几次，0 表示不重试
  RECORD_APP_RESTART_DELAY_SEC=1           第一次重试前等几秒，之后每次加倍
  RECORD_APP_STATUS_PATH=$RECORD_APP_STATUS_PATH
  RECORD_APP_CONTROL_DIR=$CONTROL_DIR
  RECORD_APP_STOP_TIMEOUT_SEC=$STOP_TIMEOUT_SEC   超过这么久没停下来就再发一次 SIGTERM
  RECORD_APP_SETTINGS_FILE=/etc/default/body-camera   设置文件，可以写这里的所有环境变量；已有的环境变量优先
  RECORD_APP_PREVIEW_ENABLE=0              关闭预览。默认打开，640x360、10 帧/秒，只监听本机
  其余与 run_record_app_live_mux.sh 相同
EOF_USAGE
}

# 以 root 运行时，把文件交还给项目目录的所有者，之后普通用户还能继续使用
hand_over() {
  if [[ "$EUID" == 0 ]]; then
    chown --reference="$ROOT_DIR" -- "$@" 2>/dev/null || true
  fi
}

update_status() {
  python3 "$ROOT_DIR/scripts/record_app_status.py" "$1" "$RECORD_APP_STATUS_PATH" "${@:2}"
}

supervisor_pid() {
  cat "$PID_FILE" 2>/dev/null || true
}

# 除了进程存在，还要确认它是监护进程：重启之后，同一个进程号可能属于别的程序
is_running() {
  local pid
  pid="$(supervisor_pid)"
  [[ "$pid" =~ ^[0-9]+$ ]] && [[ "$(tr '\0' ' ' 2>/dev/null <"/proc/$pid/cmdline")" == *"record_app_control.sh "@(start|standby|supervise)* ]]
}

stop_result() {
  if [[ -f "$STOP_FILE" ]]; then echo stopped; else echo completed; fi
}

default_output() {
  echo "$ROOT_DIR/media/test_output/record_app_manual_$(date +%Y%m%d_%H%M%S).mp4"
}

start() {
  if is_running && [[ -f "$STANDBY_FILE" ]]; then
    if [[ "${RECORD_APP_RECORD_MODE:-duration}" == manual && "$(cat "$STANDBY_FILE")" == "$1" ]]; then
      begin_from_standby
      return
    fi
    echo "record_app_control: standby does not match this recording, restarting"
    stop || return 1
  fi
  if is_running; then
    echo "record_app_control: already running pid=$(supervisor_pid)"
    return 0
  fi

  unset RECORD_APP_PREROLL_SEC
  prepare
  if [[ "${RECORD_APP_RECORD_MODE:-duration}" == manual && -z "${RECORD_APP_LIVE_MUX_OUTPUT:-}" ]]; then
    RECORD_APP_LIVE_MUX_OUTPUT="$(default_output)"
    export RECORD_APP_LIVE_MUX_OUTPUT
  fi
  update_status starting
  launch "$@"
}

standby() {
  export RECORD_APP_PREROLL_SEC="${RECORD_APP_PREROLL_SEC:-10}" RECORD_APP_RECORD_MODE=manual
  if [[ ! "$RECORD_APP_PREROLL_SEC" =~ ^[0-9]{1,2}$ ]] || ((10#$RECORD_APP_PREROLL_SEC < 1 || 10#$RECORD_APP_PREROLL_SEC > 30)); then
    echo "record_app_control: RECORD_APP_PREROLL_SEC must be 1 to 30: $RECORD_APP_PREROLL_SEC" >&2
    return 1
  fi
  if is_running; then
    echo "record_app_control: already running pid=$(supervisor_pid)"
    return 0
  fi
  unset RECORD_APP_LIVE_MUX_OUTPUT  # 开始录像时才决定
  prepare
  echo "$1" >"$STANDBY_FILE"
  update_status standby
  launch "$@"
}

# 让待机中的程序开始录像
begin_from_standby() {
  local output="${RECORD_APP_LIVE_MUX_OUTPUT:-$(default_output)}" file
  [[ "$output" == /* ]] || output="$ROOT_DIR/$output"
  if [[ "$output" != *.mp4 ]]; then
    echo "record_app_control: output must end with .mp4: $output" >&2
    return 1
  fi
  for file in "$output" "${output%.mp4}"_part*.mp4; do
    if [[ -e "$file" ]]; then
      echo "record_app_control: refuse to overwrite $file" >&2
      return 1
    fi
  done

  rm -f "$STANDBY_FILE"
  # 要写到磁盘，断电后才能找到这次录像
  echo "$output" >"$RECORD_APP_ACTIVE_FILE.tmp"
  sync "$RECORD_APP_ACTIVE_FILE.tmp"
  mv "$RECORD_APP_ACTIVE_FILE.tmp" "$RECORD_APP_ACTIVE_FILE"
  sync "$CONTROL_DIR"

  for _ in {1..100}; do
    if grep -q '"recording_active": *true' "$RECORD_APP_STATUS_PATH" 2>/dev/null; then
      echo "record_app_control: started from standby pid=$(supervisor_pid) output=$output"
      return 0
    fi
    is_running || break
    sleep 0.1
  done
  tail -n 80 "$(cat "$LAST_LOG_FILE")" >&2
  echo "record_app_control: standby did not start recording" >&2
  stop || true
  return 1
}

# 没有指定的项使用产品的默认值，与直接运行 run_record_app_live_mux.sh 不同
set_defaults() {
  # 默认开预览，界面才能看到按键开始的录像。预览没有密码，所以只监听本机
  export RECORD_APP_PREVIEW_ENABLE="${RECORD_APP_PREVIEW_ENABLE:-1}" RECORD_APP_PREVIEW_BIND="${RECORD_APP_PREVIEW_BIND:-127.0.0.1}"
  export RECORD_APP_PREVIEW_FPS="${RECORD_APP_PREVIEW_FPS:-10}"
  if [[ -z "${RECORD_APP_PREVIEW_WIDTH:-}${RECORD_APP_PREVIEW_HEIGHT:-}" ]]; then
    export RECORD_APP_PREVIEW_WIDTH=640 RECORD_APP_PREVIEW_HEIGHT=360
  fi
}

# 启动录像或待机之前：处理上一次没有收尾的录像，清掉旧的标记
prepare() {
  set_defaults
  mkdir -p "$CONTROL_DIR" "$(dirname "$RECORD_APP_STATUS_PATH")"
  if [[ -f "$RECORD_APP_ACTIVE_FILE" ]]; then
    echo "record_app_control: recovering interrupted recording $(cat "$RECORD_APP_ACTIVE_FILE")"
    refresh
  fi
  rm -f "$STOP_FILE" "$STANDBY_FILE"
}

# 在后台启动监护进程
launch() {
  local log pid
  log="$CONTROL_DIR/record_app_$(date +%Y%m%d_%H%M%S).log"
  echo "$log" >"$LAST_LOG_FILE"
  RECORD_APP_STARTED_AT_MS="$(date +%s%3N)" setsid "$SELF" supervise "$@" >"$log" 2>&1 </dev/null &
  pid="$!"
  echo "$pid" >"$PID_FILE"
  hand_over "$CONTROL_DIR" "$PID_FILE" "$LAST_LOG_FILE" "$log" "$(dirname "$RECORD_APP_STATUS_PATH")"

  # 多等一会儿，让设备不存在这类错误能直接报告给调用者
  for _ in {1..10}; do
    sleep 0.1
    if ! kill -0 "$pid" 2>/dev/null; then
      if wait "$pid"; then
        echo "record_app_control: finished, log=$log"
        return 0
      fi
      tail -n 80 "$log" >&2
      echo "record_app_control: start failed, log=$log" >&2
      return 1
    fi
  done
  echo "record_app_control: started pid=$pid log=$log"
}

# 监护进程。后台启动的程序默认忽略 SIGINT，所以停止时发给整组的 SIGINT 只有 record_app 会响应。
# 对 SIGTERM 也只是等子进程退出（见 run_record_app_live_mux.sh），这样总能执行到收尾。
supervise() {
  local code failures=0 restarts=0 base="" delay started captured
  while true; do
    code=0
    started="$SECONDS"
    trap : TERM
    VERIFY="${VERIFY:-0}" "$ROOT_DIR/scripts/run_record_app_live_mux.sh" "$@" || code=$?
    trap '' TERM
    echo "record_app_control: backend exited code=$code"

    captured=0
    if [[ -f "$RECORD_APP_ACTIVE_FILE" ]] && grep -q '"capture_started_at": *"[^"]' "$RECORD_APP_STATUS_PATH"; then
      captured=1
    fi
    if ((restarts > 0 && !captured)) && [[ -f "$STOP_FILE" ]]; then
      give_up cancelled "$restarts"
      return 0
    fi
    # 只有录像中途出错才接着录。第一次就没录上，直接报告错误
    if ((code == 0 || (captured == 0 && restarts == 0) || RESTART_MAX == 0)) || [[ -f "$STOP_FILE" ||
      "${RECORD_APP_RECORD_MODE:-duration}" != manual ]]; then
      finish "$code"
      return
    fi

    if ((captured)); then
      if [[ -z "$base" ]]; then
        base="$(cat "$RECORD_APP_ACTIVE_FILE")"
        base="${base%.mp4}"
      fi
      finish "$code" || true
      cp "$RECORD_APP_STATUS_PATH" "$SNAPSHOT_FILE"
      if ((SECONDS - started >= 60)); then # 录了一阵子才出错，不算连续失败
        failures=0
      fi
    else
      rm -f -- "${RECORD_APP_ACTIVE_FILE:?}"
    fi
    if ((failures >= RESTART_MAX)); then
      give_up gave_up "$restarts"
      return 1
    fi

    restarts=$((restarts + 1))
    delay=$((RESTART_DELAY_SEC << failures))
    failures=$((failures + 1))
    interrupted retrying "$restarts"
    echo "record_app_control: recording interrupted, restart $restarts in ${delay}s"
    trap : TERM
    for ((; delay > 0; --delay)); do
      for _ in {1..5}; do
        [[ ! -f "$STOP_FILE" ]] || break 2
        sleep 0.2 || true
      done
    done
    trap '' TERM
    if [[ -f "$STOP_FILE" ]]; then
      give_up cancelled "$restarts"
      return 0
    fi

    unset RECORD_APP_PREROLL_SEC # 从待机开始的录像，重新开始时不再待机
    RECORD_APP_LIVE_MUX_OUTPUT="$(next_output "$base")"
    RECORD_APP_STARTED_AT_MS="$(date +%s%3N)"
    export RECORD_APP_LIVE_MUX_OUTPUT RECORD_APP_STARTED_AT_MS RECORD_APP_RESTARTS="$restarts"
  done
}

# 录像程序退出后，检查文件并写入结果
finish() {
  local standby=()
  if [[ -f "$STANDBY_FILE" ]]; then # 开始录像时会删掉，还在说明一直没有录像
    standby=(--standby)
  fi
  update_status finish "${standby[@]}" --active "$RECORD_APP_ACTIVE_FILE" --log "$(cat "$LAST_LOG_FILE")" --result "$(stop_result)" --exit-code "$1"
}

# 录像中断之后的状态：retrying 正在重试，gave_up 重试多次仍不行，cancelled 重试时用户要求停止
interrupted() {
  update_status interrupted --snapshot "$SNAPSHOT_FILE" --phase "$1" --restarts "$2"
}

give_up() {
  echo "record_app_control: $1 after $2 restarts"
  rm -f -- "${RECORD_APP_ACTIVE_FILE:?}"
  interrupted "$@"
  rm -f -- "${SNAPSHOT_FILE:?}"
}

# 接着录时使用的文件名：<名称>_r1.mp4、<名称>_r2.mp4……，不和已有的录像重名
next_output() {
  local i=0 files
  while true; do
    i=$((i + 1))
    files=("$1_r$i"*.mp4)
    [[ -e "${files[0]}" ]] || break
  done
  echo "$1_r$i.mp4"
}

stop() {
  local pid deadline term_at
  if ! is_running; then
    echo "record_app_control: not running"
    refresh
    return 0
  fi

  pid="$(supervisor_pid)"
  echo "record_app_control: stopping pid=$pid"
  touch "$STOP_FILE"
  kill -INT -- "-$pid" 2>/dev/null || true
  term_at=$((SECONDS + STOP_TIMEOUT_SEC))
  deadline=$((SECONDS + STOP_LIMIT_SEC))
  while is_running; do
    if ((SECONDS >= deadline)); then
      echo "record_app_control: still saving, check status later" >&2
      return 1
    fi
    if ((term_at > 0 && SECONDS >= term_at)); then
      echo "record_app_control: not stopped after ${STOP_TIMEOUT_SEC}s, sending SIGTERM" >&2
      kill -TERM -- "-$pid" 2>/dev/null || true
      term_at=0
    fi
    sleep 0.2
  done
  echo "record_app_control: stopped"
}

mark() {
  if ! is_running || ! update_status mark --active "$RECORD_APP_ACTIVE_FILE"; then
    echo "record_app_control: nothing to mark, not recording" >&2
    return 1
  fi
}

# 录像程序没有运行时，更新或改正状态文件
refresh() {
  update_status refresh --active "$RECORD_APP_ACTIVE_FILE" --log "$(cat "$LAST_LOG_FILE" 2>/dev/null || true)" --result "$(stop_result)"
}

status() {
  if is_running; then
    echo "record_app_control: running pid=$(supervisor_pid)"
  else
    echo "record_app_control: stopped"
    refresh
  fi
  echo "record_app_control: status_path=$RECORD_APP_STATUS_PATH"
  cat "$RECORD_APP_STATUS_PATH"
}

command="${1:-status}"
shift || true
case "$command" in
  start | standby | supervise) "$command" "${1:-base}" "${2:-10}" ;;
  stop | status | mark) "$command" ;;
  -h | --help | help) usage ;;
  *)
    usage
    exit 1
    ;;
esac
