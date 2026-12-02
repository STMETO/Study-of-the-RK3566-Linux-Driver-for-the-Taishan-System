/* SPDX-License-Identifier: GPL-2.0 */
/*
 * wdt_sim_uapi.h - 用户态与驱动共享的常量（虚拟看门狗 wdt_sim）
 *
 * 注意：本工程**没有**自定义 ioctl。
 *   看门狗子系统的用户态接口是标准的 WDIOC_*（linux/watchdog.h）：
 *     WDIOC_GETSUPPORT  读 watchdog_info（identity / options）
 *     WDIOC_GETSTATUS   读 ops->status() 返回的 WDIOF_* 位
 *     WDIOC_SETTIMEOUT / WDIOC_GETTIMEOUT
 *     WDIOC_KEEPALIVE   喂狗（等价于 write 一个字节）
 *     WDIOC_GETTIMELEFT 读剩余秒数
 *   这些都由 watchdog 核心在 /dev/watchdogN 的 ioctl 里分发到驱动 ops，
 *   驱动不注册任何 file_operations，所以这里只放"两边都要用"的名字和数值。
 */
#ifndef _WDT_SIM_UAPI_H
#define _WDT_SIM_UAPI_H

/* 驱动名字：与 platform_driver.driver.name、模块名保持一致 */
#define WDT_SIM_DRIVER_NAME	"wdt_sim"

/* watchdog_info.identity 里的字符串，CLI 用它确认"这是我们自己的设备" */
#define WDT_SIM_IDENTITY	"wdt_sim virtual watchdog"

/* 核心创建的 class 目录：/sys/class/watchdog/watchdogN/ */
#define WDT_SIM_CLASS_DIR	"/sys/class/watchdog"

/* 核心创建的字符设备节点前缀：/dev/watchdogN（id 0 另外还有 /dev/watchdog） */
#define WDT_SIM_DEV_PREFIX	"/dev/watchdog"

/*
 * 自定义 sysfs 属性名（挂在 /sys/class/watchdog/watchdogN/ 下）。
 * 内核这次编译没有开 CONFIG_WATCHDOG_SYSFS，所以核心自己不会创建
 * timeout/state/timeleft 这些属性；我们通过 wdd.groups 额外挂一组，
 * 其中 sim_identity 是 CLI 用来"免打开"识别设备的探针。
 */
#define WDT_SIM_ATTR_IDENTITY	"sim_identity"
#define WDT_SIM_ATTR_PINGS	"pings"
#define WDT_SIM_ATTR_TIMEOUTS	"timeouts"
#define WDT_SIM_ATTR_LAST_PING	"last_ping_ms"
#define WDT_SIM_ATTR_EXPIRED	"expired"
#define WDT_SIM_ATTR_RUNNING	"running"

/* 超时范围与默认值（秒），与驱动里的 min_timeout/max_timeout 对应 */
#define WDT_SIM_DEFAULT_TIMEOUT	10
#define WDT_SIM_MIN_TIMEOUT	1
#define WDT_SIM_MAX_TIMEOUT	60

/* CLI 在没找到设备时的兜底节点：dw_wdt 通常占 id 0，我们一般是 id 1 */
#define WDT_SIM_FALLBACK_DEV	"/dev/watchdog1"

#endif /* _WDT_SIM_UAPI_H */
