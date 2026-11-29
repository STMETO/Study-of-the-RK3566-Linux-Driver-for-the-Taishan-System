/* SPDX-License-Identifier: GPL-2.0 */
/*
 * gpio_key_uapi.h - 驱动与用户态程序共享的定义
 *
 * 这个工程和前几个工程（led8 / at24c02 / w25q64 / pwm_servo）最大的不同：
 *   - 前几个工程对外暴露的是自己注册的字符设备 /dev/xxx，读写、ioctl 的
 *     ABI 都由自己定义，所以需要一个 uapi 头文件描述 ioctl 命令号。
 *   - 这个工程对外暴露的是 **input 子系统**的 evdev 节点（/dev/input/eventX），
 *     读写格式由内核的 struct input_event 规定，我们不需要自己定义 ABI。
 *
 * 那这个头文件还放什么？放"两边都要用到、但又不属于内核 ABI"的常量：
 *   - input 设备的名字（驱动用它来 input_allocate_device，
 *     用户态用它来在 /dev/input/event* 里认出我们自己的设备）
 *   - sysfs 调试目录（用户态 CLI 读统计信息用）
 *   - 消抖时间的默认值/上限
 * 这样驱动和 CLI 就不会各写一份字符串、改一处忘一处。
 *
 * 注意：这个头文件会被用户态 gcc 直接 include，所以只能包含 <linux/...>
 * 里那些能独立编译的 uapi 头，不能包含内核内部的 <linux/device.h> 之类。
 */
#ifndef _GPIO_KEY_UAPI_H
#define _GPIO_KEY_UAPI_H

/* input 设备名：出现在 /proc/bus/input/devices 的 N: Name="..." 里，
 * 也会作为 /sys/class/input/inputX/name 的内容。CLI 靠它认设备。 */
#define GPIO_KEY_NAME			"gpio-key"

/* sysfs 调试属性所在的目录。
 * 节点挂在设备树根节点下、没有 reg 属性，所以 of_platform 会给它生成
 * 一个"没有地址"的 platform_device，名字就是设备树节点名 gpio-key，
 * 最终路径固定为 /sys/devices/platform/gpio-key/。 */
#define GPIO_KEY_SYSFS_DIR		"/sys/devices/platform/" GPIO_KEY_NAME

/* 软件消抖时间：默认 20ms，上限 1s。
 * 机械按键的抖动通常在 5~20ms，20ms 是个通用值。改成 0 表示不消抖
 * （只适合用 pwm 方波当"电子按键"做实验，因为方波没有抖动）。 */
#define GPIO_KEY_DEFAULT_DEBOUNCE_MS	20
#define GPIO_KEY_MAX_DEBOUNCE_MS	1000

#endif /* _GPIO_KEY_UAPI_H */
