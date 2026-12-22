#!/usr/bin/env bash
# 在后台启动、停止录像并维护状态文件。Qt 界面用它控制录像，也可以手动使用。
#
# start 会启动一个监护进程（supervise），由它运行 run_record_app_live_mux.sh，等录像程序退出后
# 检查 MP4、写入结果。监护进程和录像程序在同一个进程组里，PID 文件记录的是监护进程，
# 所以“PID 文件里的进程还在”就表示录像或收尾还没有完成。
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SELF="$ROOT_DIR/scripts/record_app_control.sh"
CONTROL_DIR="${RECORD_APP_CONTROL_DIR:-$ROOT_DIR/logs/record_app_control}"
PID_FILE="$CONTROL_DIR/record_app.pid"
STOP_FILE="$CONTROL_DIR/record_app.stop_requested"  # 存在表示用户要求停止，而不是录满时长
LAST_LOG_FILE="$CONTROL_DIR/record_app.last_log"    # 最近一次录像的日志路径
# 开始录像时写入录像路径，写完结果后删除。断电重启后它还在，说明上一次录像没有收尾
export RECORD_APP_ACTIVE_FILE="$CONTROL_DIR/record_app.active"
STOP_TIMEOUT_SEC="${RECORD_APP_STOP_TIMEOUT_SEC:-8}"
STOP_LIMIT_SEC=25  # 界面最多等停止命令 30 秒
export RECORD_APP_STATUS_PATH="${RECORD_APP_STATUS_PATH:-$ROOT_DIR/media/test_output/record_app_status.json}"

usage() {
  cat >&2 <<EOF_USAGE
usage: $0 start [base|osd|rga720|rga720-osd|usb] [seconds]
       $0 stop
       $0 status
       $0 mark      把正在录的分段和前一段标记为重点，循环覆盖时不删除

env:
  RECORD_APP_RECORD_MODE=duration|manual   manual 表示录到 stop 为止
  RECORD_APP_STATUS_PATH=$RECORD_APP_STATUS_PATH
  RECORD_APP_CONTROL_DIR=$CONTROL_DIR
  RECORD_APP_STOP_TIMEOUT_SEC=$STOP_TIMEOUT_SEC   超过这么久没停下来就再发一次 SIGTERM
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
  [[ "$pid" =~ ^[0-9]+$ ]] && [[ "$(tr '\0' ' ' 2>/dev/null <"/proc/$pid/cmdline")" == *"record_app_control.sh "@(start|supervise)* ]]
}

stop_result() {
  if [[ -f "$STOP_FILE" ]]; then echo stopped; else echo completed; fi
}

start() {
  local log pid
  if is_running; then
    echo "record_app_control: already running pid=$(supervisor_pid)"
    return 0
  fi

  mkdir -p "$CONTROL_DIR" "$(dirname "$RECORD_APP_STATUS_PATH")"
  if [[ -f "$RECORD_APP_ACTIVE_FILE" ]]; then
    echo "record_app_control: recovering interrupted recording $(cat "$RECORD_APP_ACTIVE_FILE")"
    refresh
  fi
  rm -f "$STOP_FILE"
  if [[ "${RECORD_APP_RECORD_MODE:-duration}" == manual && -z "${RECORD_APP_LIVE_MUX_OUTPUT:-}" ]]; then
    export RECORD_APP_LIVE_MUX_OUTPUT="$ROOT_DIR/media/test_output/record_app_manual_$(date +%Y%m%d_%H%M%S).mp4"
  fi
  update_status starting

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
  local code=0
  trap : TERM
  VERIFY="${VERIFY:-0}" "$ROOT_DIR/scripts/run_record_app_live_mux.sh" "$@" || code=$?
  trap '' TERM
  echo "record_app_control: backend exited code=$code"
  update_status finish --active "$RECORD_APP_ACTIVE_FILE" --log "$(cat "$LAST_LOG_FILE")" --result "$(stop_result)" --exit-code "$code"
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
  start | supervise) "$command" "${1:-base}" "${2:-10}" ;;
  stop | status | mark) "$command" ;;
  -h | --help | help) usage ;;
  *)
    usage
    exit 1
    ;;
esac
