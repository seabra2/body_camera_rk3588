# 设置文件和水印的公共函数，由其他脚本 source，需要先定义 ROOT_DIR。
# shellcheck shell=bash

# 读取设置文件，这样按键、界面和命令行使用同样的设置。已有的环境变量优先，所以界面选择的分辨率
# 和摄像头仍然有效。不用 source，免得执行文件中的命令。读不出来时按默认值录像。
#
# load_settings <录像模式>    开始录像、待机或预览时使用
# load_settings               停止和查询时使用：文件中可能改了状态文件的位置。不显示提示
load_settings() {
  local item options=(--quiet) mode="${1:-}" device_given="${RECORD_APP_CAPTURE_DEVICE+1}"
  [[ -z "$mode" ]] || options=()
  while IFS= read -r -d '' item; do
    [[ -v "${item%%=*}" ]] || export "${item?}" || true
  done < <(python3 "$ROOT_DIR/scripts/read_settings.py" "${options[@]}" "${RECORD_APP_SETTINGS_FILE:-/etc/default/body-camera}")

  # 文件中的摄像头是给 RECORD_PANEL_MODE 用的。界面选了另一类摄像头时，不能拿来用
  if [[ -n "$mode" && -z "$device_given" && -n "${RECORD_APP_CAPTURE_DEVICE:-}" ]]; then
    if [[ "$mode" == usb && "${RECORD_PANEL_MODE:-base}" != usb || "$mode" != usb && "${RECORD_PANEL_MODE:-base}" == usb ]]; then
      echo "settings: mode=$mode, ignored the camera for mode=${RECORD_PANEL_MODE:-base}"
      unset RECORD_APP_CAPTURE_DEVICE
    fi
  fi
}

# 按环境变量打印水印的配置，追加到配置文件末尾。写错时只提示：水印的问题不能让录像开始不了
osd_config() {
  local id
  case "${RECORD_APP_OSD_ENABLE:-}" in
    "") ;;
    0 | 1) echo "OSD_ENABLE=$RECORD_APP_OSD_ENABLE" ;;
    *) echo "settings: RECORD_APP_OSD_ENABLE must be 0 or 1, ignored: $RECORD_APP_OSD_ENABLE" >&2 ;;
  esac
  if [[ -n "${RECORD_APP_DEVICE_ID:-}" ]]; then
    # 水印的字库只有字母、数字、空格和 - _ . : /，其他字符换成下划线
    id="$(printf %s "$RECORD_APP_DEVICE_ID" | tr '\n' ' ' | LC_ALL=C sed -E 's/[^A-Za-z0-9 ._:\/-]+/_/g')"
    id="${id:0:32}"
    [[ "$id" == "$RECORD_APP_DEVICE_ID" ]] || echo "settings: device id is shown as \"$id\" in the video" >&2
    echo "OSD_DEVICE_ID=$id"
  fi
}
