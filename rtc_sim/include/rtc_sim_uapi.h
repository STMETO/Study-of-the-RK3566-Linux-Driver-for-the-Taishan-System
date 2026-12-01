/* SPDX-License-Identifier: GPL-2.0 */
/*
 * rtc_sim_uapi.h - 虚拟 RTC 驱动的公共常量（驱动与用户态 CLI 共用）
 *
 * 和前面几个工程不同，本工程**没有自定义 ioctl**：
 * RTC 子系统的用户态接口是内核统一规定的，定义在
 *   /build/sdk/kernel/include/uapi/linux/rtc.h
 * 里，包括：
 *   - /dev/rtcN 的 ioctl：RTC_RD_TIME / RTC_SET_TIME / RTC_ALM_READ /
 *     RTC_ALM_SET / RTC_WKALM_RD / RTC_WKALM_SET / RTC_AIE_ON / RTC_AIE_OFF /
 *     RTC_UIE_ON / RTC_UIE_OFF / RTC_EPOCH_READ ...
 *   - /sys/class/rtc/rtcN/ 下的 name、date、time、since_epoch、wakealarm、
 *     max_user_freq、range 等属性
 *   - /proc/driver/rtc
 *
 * 所以这个头文件只放三类东西：
 *   1. 设备名/驱动名（DT compatible 与 platform driver 都要用同一份字符串）
 *   2. 本驱动自己实现的 sysfs 调试属性名字
 *   3. CLI 用的默认值
 *
 * 这样驱动和 CLI 不会出现"两边各写一份字符串，改一个忘一个"的情况。
 */

#ifndef _RTC_SIM_UAPI_H
#define _RTC_SIM_UAPI_H

/* 驱动名，同时也是 DT 节点名（platform 设备名 = 节点名） */
#define RTC_SIM_DRIVER_NAME	"rtc-sim"

/* /sys/class/rtc 目录，CLI 靠扫描它并按 name 匹配来找设备 */
#define RTC_SIM_CLASS_DIR	"/sys/class/rtc"

/* 设备节点前缀：RTC 核心会自动分配 rtc0、rtc1……，我们拿到的是 rtc1 */
#define RTC_SIM_DEV_PREFIX	"/dev/rtc"

/* 本驱动在 /sys/devices/platform/rtc-sim/ 下额外导出的调试属性 */
#define RTC_SIM_ATTR_BASE_EPOCH	"base_epoch"	/* ro：模块加载/设时时的基准时刻 */
#define RTC_SIM_ATTR_DRIFT_PPM	"drift_ppm"	/* rw：人为引入的走时误差（ppm） */

/* 走时误差的默认值与上限：0 表示"走时精准" */
#define RTC_SIM_DEFAULT_DRIFT_PPM	0
#define RTC_SIM_MAX_DRIFT_PPM		100000	/* 10% */

/* 合法时间范围（与驱动里 rtc->range_min/range_max 保持一致） */
#define RTC_SIM_RANGE_MIN_YEAR	2000
#define RTC_SIM_RANGE_MAX_YEAR	2099

/* CLI 的默认设备节点：没指定 --dev 时先按 name 匹配，匹配不到才回退到这里 */
#define RTC_SIM_DEFAULT_DEV	"/dev/rtc1"

/* /dev/rtcN 的 read() 每次返回 4 个字节的事件掩码（unsigned long 截断） */
#define RTC_SIM_EVENT_BYTES	4

/* 事件掩码里的位（与 uapi/linux/rtc.h 里的 RTC_IRQF/RTC_AF/RTC_UF 一致） */
#define RTC_SIM_IRQF		0x80	/* 任何事件都会带这一位 */
#define RTC_SIM_AF		0x20	/* 闹钟事件 */
#define RTC_SIM_UF		0x10	/* 1Hz 更新事件 */

#endif /* _RTC_SIM_UAPI_H */
