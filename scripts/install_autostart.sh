#!/usr/bin/env bash
# 安装或卸载开机自启：开机后启动按键程序，不自动录像；关机前停止并保存录像。填了后台地址时，还会上传车牌。
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UNITS=(body-camera-save.service body-camera-panel.service body-camera-upload.service)
DEST="${DESTDIR:-}" # 测试或制作系统镜像时，安装到这个目录下，不启动服务
UNIT_DIR="$DEST/etc/systemd/system"
SETTINGS="$DEST/etc/default/body-camera"
CAMERA_PARAMS="$DEST/etc/iqfiles/ov13855_CMK-OT2016-FV1_default.json"

fail() {
  echo "install_autostart: $*" >&2
  exit 1
}

usage() {
  cat >&2 <<EOF_USAGE
usage: sudo $0 install     安装并立即启动，设置在 /etc/default/body-camera
       sudo $0 uninstall   停止并删除服务，保留设置。正在进行的录像会停止并保存
EOF_USAGE
}

install_units() {
  local unit root program
  for program in record_app record_panel_app; do
    [[ -x "$ROOT_DIR/build/$program" ]] || fail "build/$program not found, build it first: bash scripts/build.sh"
  done
  [[ "$ROOT_DIR" != *[\"\\\'\|\&]* ]] || fail "unsupported character in path: $ROOT_DIR"
  root="${ROOT_DIR//%/%%}" # % 在服务文件中有特殊含义

  mkdir -p "$UNIT_DIR" "$(dirname "$SETTINGS")"
  for unit in "${UNITS[@]}"; do
    sed "s|@ROOT@|$root|g" "$ROOT_DIR/systemd/$unit.in" >"$UNIT_DIR/$unit"
  done
  [[ -e "$SETTINGS" ]] || cp "$ROOT_DIR/systemd/body-camera.default" "$SETTINGS" # 不覆盖已有的设置
  set_camera_params
  if [[ -z "$DEST" ]]; then
    systemctl daemon-reload
    systemctl enable --now body-camera-save.service
    systemctl enable body-camera-panel.service body-camera-upload.service
    # 之前已经在运行时，换成新的程序和设置。上传服务有问题不影响按键和录像
    systemctl restart body-camera-panel.service
    systemctl restart body-camera-upload.service || echo "install_autostart: warning: cannot start body-camera-upload" >&2
  fi
  echo "install_autostart: installed, settings=$SETTINGS"
}

# 使用 OV13855 的系统才有这个文件。设不成只是暗光下帧率可能变低，不影响安装
set_camera_params() {
  local restart=1
  [[ -f "$CAMERA_PARAMS" ]] || return 0
  [[ -z "$DEST" ]] || restart=0
  IQ_FILE="$CAMERA_PARAMS" RESTART_RKAIQ="$restart" bash "$ROOT_DIR/scripts/apply_ov13855_1080p30_3a_iq.sh" ||
    echo "install_autostart: warning: cannot set OV13855 parameters, continuing" >&2
}

uninstall_units() {
  local unit
  for unit in body-camera-upload.service body-camera-panel.service body-camera-save.service; do # 先停按键程序，再保存录像
    if [[ -z "$DEST" && -e "$UNIT_DIR/$unit" ]]; then
      systemctl disable --now "$unit"
    fi
    rm -f -- "${UNIT_DIR:?}/${unit:?}"
  done
  [[ -n "$DEST" ]] || systemctl daemon-reload
  echo "install_autostart: uninstalled"
}

case "${1:-}" in
  install | uninstall)
    [[ "$EUID" == 0 || -n "$DEST" ]] || fail "run as root"
    "$1_units"
    ;;
  -h | --help | help) usage ;;
  *)
    usage
    exit 1
    ;;
esac
