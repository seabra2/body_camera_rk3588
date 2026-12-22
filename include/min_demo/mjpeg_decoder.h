#ifndef RECORD_DEVICE_APP_MIN_DEMO_MJPEG_DECODER_H
#define RECORD_DEVICE_APP_MIN_DEMO_MJPEG_DECODER_H

#include <stddef.h>
#include <stdint.h>

/*
 * 把 USB 摄像头输出的一帧 JPEG 解码成紧凑的 NV12（没有行填充）。
 *
 * 直接取 JPEG 内部的 YUV 数据，不经过 RGB；同时把数值从 JPEG 的 0~255 换算到视频的
 * 16~235（亮度）和 16~240（色度）。支持 4:2:0 和 4:2:2。
 *
 * width、height 必须是偶数，并且和 JPEG 的实际尺寸一致。dst 的大小为 width * height * 3 / 2。
 * 失败返回 -1 并设置 errno：EIO 表示这一帧已损坏，ENOTSUP 表示摄像头的格式不支持。
 */
int mjpeg_decode_nv12(const uint8_t *data, size_t size, uint32_t width, uint32_t height, uint8_t *dst);

#endif
