#!/usr/bin/env bash
# 下载固定版本的 Rockchip MPP 并编译到 build/mpp-vendored，供 CMakeLists.txt 链接。
#
# 不直接用系统自带的 MPP：旧板子上系统版本编出的画面有错误，换成自行编译的版本后正常。
# 板子不能联网时，在别的电脑上下载好同一版本的源码，用 MPP_SOURCE_DIR 指定。
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MPP_REPO_URL="${MPP_REPO_URL:-https://github.com/rockchip-linux/mpp.git}"
# 官方 develop 分支 2026-03-10 的提交，编码部分与旧板子上验证过的版本一致；1.0.11 标签比它旧
MPP_COMMIT="6eae0e4c986bd0ed8ed78eacda0cf9f33e8d870f"
MPP_JOBS="${MPP_JOBS:-2}"
SOURCE_DIR="${MPP_SOURCE_DIR:-$ROOT_DIR/build/mpp-src}"
BUILD_DIR="$ROOT_DIR/build/mpp-vendored"

if [[ -z "${MPP_SOURCE_DIR:-}" ]]; then
  git init -q "$SOURCE_DIR"
  if [[ "$(git -C "$SOURCE_DIR" rev-parse -q --verify HEAD || true)" != "$MPP_COMMIT" ]]; then
    echo "build_mpp: download $MPP_REPO_URL $MPP_COMMIT"
    git -C "$SOURCE_DIR" fetch --depth 1 "$MPP_REPO_URL" "$MPP_COMMIT"
    git -C "$SOURCE_DIR" -c advice.detachedHead=false checkout -q FETCH_HEAD
  fi
fi

if [[ ! -f "$SOURCE_DIR/CMakeLists.txt" ]]; then
  echo "build_mpp: MPP source not found: $SOURCE_DIR" >&2
  exit 1
fi

cmake -S "$SOURCE_DIR" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release -DBUILD_TEST=ON
cmake --build "$BUILD_DIR" -j"$MPP_JOBS"

# 代码用 <rockchip/xxx.h> 引用头文件，这里保证头文件和库是同一个版本
mkdir -p "$BUILD_DIR/include/rockchip"
cp "$SOURCE_DIR"/inc/*.h "$BUILD_DIR/include/rockchip/"

echo "build_mpp: done, library in $BUILD_DIR/mpp"
