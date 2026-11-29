/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * pwm_servo_uapi.h - /dev/pwm_servo 的用户态接口定义
 *
 * 驱动（drivers/pwm_servo/pwm_servo.c）和命令行工具（apps/pwm_servo_cli）
 * 共用这一份头文件，保证两边的 ioctl 编号、结构体布局完全一致。
 *
 * 为什么单独放一个头文件：
 *   - 驱动编译时要 #include "pwm_servo_uapi.h"（内核态）
 *   - CLI 编译时要 #include <pwm_servo_uapi.h>（用户态，-I include）
 *   - 两边共用一份定义，改了结构体不会漏改另一边（编译期就会报错）
 *
 * 注意：这个头文件只描述"接口"，不能包含内核私有头文件，
 * 否则用户态编译不过。
 */
#ifndef _PWM_SERVO_UAPI_H
#define _PWM_SERVO_UAPI_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* /dev 下的设备名，同时也是 /sys/class 下的类名 */
#define PWM_SERVO_DEVICE_NAME "pwm_servo"

/*
 * ioctl 命令号用同一个"魔数" P（PWM 的首字母）。
 * 这样驱动收到命令时可以先检查 _IOC_TYPE(cmd) 是不是 'P'，
 * 不是就直接返回 -ENOTTY，避免把别的驱动的命令误当成自己的。
 */
#define PWM_SERVO_IOC_MAGIC 'P'

/* 频率允许范围：1 Hz ~ 100 kHz */
#define PWM_SERVO_FREQ_MIN_HZ 1u
#define PWM_SERVO_FREQ_MAX_HZ 100000u

/* SG90 的角度是 0 ~ 180 度（脉宽 0.5 ms ~ 2.5 ms @ 50 Hz） */
#define PWM_SERVO_ANGLE_MIN 0
#define PWM_SERVO_ANGLE_MAX 180

/*
 * 一次读取全部状态用的结构体。
 *
 * 字段都是 __u32/__u8 这种固定宽度类型，不用 int/unsigned int：
 * 内核和用户态的 int 宽度理论上可能不同（虽然 arm64 上都是 32 位），
 * 用固定宽度类型能保证两边结构体布局绝对一致。
 *
 * 字段说明：
 *   freq_hz       ：当前 PWM 频率（Hz）
 *   period_ns     ：当前 PWM 周期（纳秒），等于 1e9 / freq_hz
 *   duty_ns       ：当前高电平时间（纳秒）
 *   min_pulse_ns  ：0 度对应的脉宽（默认 500000 ns = 0.5 ms）
 *   max_pulse_ns  ：180 度对应的脉宽（默认 2500000 ns = 2.5 ms）
 *   enabled       ：1 = 输出中，0 = 已关闭
 */
struct pwm_servo_info {
	__u32 freq_hz;
	__u32 period_ns;
	__u32 duty_ns;
	__u32 min_pulse_ns;
	__u32 max_pulse_ns;
	__u8 enabled;
	__u8 reserved[3]; /* 显式补齐到 4 字节对齐，避免结构体尾部有"隐式填充" */
};

/*
 * ioctl 列表。
 *
 * _IOR/_IOW/_IO 的最后一个参数分别是：
 *   _IOR：读（驱动 -> 用户），参数是结构体或标量
 *   _IOW：写（用户 -> 驱动）
 *   _IO ：不传数据，纯粹的动作
 *
 * 编号从 0x01 开始，中间的宏按功能分组，方便对照 CLI 的源码。
 */
#define PWM_SERVO_IOC_GET_INFO \
	_IOR(PWM_SERVO_IOC_MAGIC, 0x01, struct pwm_servo_info)
#define PWM_SERVO_IOC_SET_FREQ \
	_IOW(PWM_SERVO_IOC_MAGIC, 0x02, __u32) /* 单位 Hz，保持占空比比例 */
#define PWM_SERVO_IOC_SET_DUTY_NS \
	_IOW(PWM_SERVO_IOC_MAGIC, 0x03, __u32) /* 直接给高电平时间（ns） */
#define PWM_SERVO_IOC_SET_DUTY_PERMILLE \
	_IOW(PWM_SERVO_IOC_MAGIC, 0x04, __u32) /* 千分比，750 = 75.0% */
#define PWM_SERVO_IOC_SET_ANGLE \
	_IOW(PWM_SERVO_IOC_MAGIC, 0x05, __s32) /* 0 ~ 180 度 */
#define PWM_SERVO_IOC_ENABLE _IO(PWM_SERVO_IOC_MAGIC, 0x06)
#define PWM_SERVO_IOC_DISABLE _IO(PWM_SERVO_IOC_MAGIC, 0x07)

#endif /* _PWM_SERVO_UAPI_H */
