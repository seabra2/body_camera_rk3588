/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/* 录像面板（一个按键、两个指示灯）的用户态接口，驱动和应用共用 */
#ifndef RECORD_PANEL_H
#define RECORD_PANEL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define RECORD_PANEL_DEVICE "/dev/record_panel"

/* read() 每次返回一个事件。长按、短按由应用根据两次事件的时间差判断 */
struct record_panel_event {
	__u64 time_ns;	/* CLOCK_MONOTONIC，消抖完成的时刻 */
	__u32 pressed;	/* 1 按下，0 松开 */
	__u32 reserved;	/* 固定为 0 */
};

enum record_panel_state {
	RECORD_PANEL_IDLE = 0,		/* 两个灯都灭 */
	RECORD_PANEL_RECORDING = 1,	/* 录像灯亮 */
	RECORD_PANEL_ERROR = 2,		/* 错误灯亮 */
};

/* 参数是指向 __u32 的指针，取值见 enum record_panel_state */
#define RECORD_PANEL_SET_STATE _IOW('B', 0x01, __u32)

#endif
