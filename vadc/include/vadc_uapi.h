/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vadc_uapi.h - 虚拟 ADC/DAC（IIO）工程的公共常量
 *
 * 这个头文件同时被内核驱动和用户态 CLI 包含，所以只放"两边都要用"的
 * 常量，不放任何内核独有的类型或函数声明。
 *
 * 为什么这个工程没有 ioctl：
 *   IIO 子系统的用户态接口不是自定义 ioctl，而是 sysfs + 字符设备：
 *     /sys/bus/iio/devices/iio:deviceN/            单次读取（in_voltage0_raw 等）
 *     /sys/bus/iio/devices/iio:deviceN/scan_elements/  选择要进缓冲的通道
 *     /sys/bus/iio/devices/iio:deviceN/buffer/enable   打开缓冲
 *     /dev/iio:deviceN                             读缓冲（定长记录流）
 *   所以 UAPI 部分只剩"设备名、通道数、满量程"这类约定。
 */

#ifndef _VADC_UAPI_H
#define _VADC_UAPI_H

/* IIO 设备名：内核里 indio_dev->name，用户态在每个 iio:deviceN 目录的 name 文件里匹配 */
#define VADC_DEVICE_NAME		"vadc"

/* 模拟的 ADC 通道数（AIN0 ~ AIN3） */
#define VADC_NUM_CHANNELS		4

/*
 * 满量程：12 位 ADC，raw 取值范围 0 ~ 4095，对应 0 ~ Vref。
 * 这里刻意和 RK3566 片内 SARADC 对齐：10 bit、1.8V 基准。
 * 虚拟器件做成 12 bit，是为了让 scale 的小数位更明显（1.8V/4096）。
 */
#define VADC_FULL_SCALE			4096

/* 默认参考电压（mV），可由设备树 vref-mv 覆盖 */
#define VADC_VREF_MV_DEFAULT		1800

/* 采样率（缓冲模式下的 hrtimer 触发频率）范围 */
#define VADC_MIN_RATE_HZ		1
#define VADC_MAX_RATE_HZ		10000

/* 模拟波形频率范围（毫赫兹），1000 mHz = 1 Hz */
#define VADC_MIN_WAVE_FREQ_MHZ		1
#define VADC_MAX_WAVE_FREQ_MHZ		1000000

/* 波形编号：写进设备树 waveform 属性时用字符串，这里是内部编号 */
#define VADC_WAVE_CONST			0
#define VADC_WAVE_SINE			1
#define VADC_WAVE_TRIANGLE		2
#define VADC_WAVE_SAWTOOTH		3
#define VADC_WAVE_SQUARE		4
#define VADC_WAVE_NOISE			5

/*
 * 缓冲模式下每条记录的布局（CLI 按这个解析 /dev/iio:deviceN）：
 *
 *   offset 0 : s16 ch0   (in_voltage0)
 *   offset 2 : s16 ch1   (in_voltage1)
 *   offset 4 : s16 ch2   (in_voltage2)
 *   offset 6 : s16 ch3   (in_voltage3)
 *   offset 8 : s64 timestamp_ns（IIO 在数据末尾补齐到 8 字节对齐后追加）
 *   ---------------------------------------------------------------
 *   每条记录 16 字节
 *
 * 注意：timestamp 的偏移是 ALIGN(通道数据总字节数, 8)，本工程 4 个 s16 正好
 * 是 8 字节，所以时间戳紧跟在后面。如果通道数变成 5 个（10 字节），
 * 时间戳会从 offset 16 开始，中间留 6 字节 padding。
 */
#define VADC_BUF_CH_BYTES		(VADC_NUM_CHANNELS * 2)
#define VADC_BUF_TIMESTAMP_OFFSET	8
#define VADC_BUF_RECORD_BYTES		16

#endif /* _VADC_UAPI_H */
