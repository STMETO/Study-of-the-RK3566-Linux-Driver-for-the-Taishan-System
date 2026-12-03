// SPDX-License-Identifier: GPL-2.0
/*
 * wdt_sim.c - 虚拟看门狗驱动（platform + watchdog 子系统，Linux 6.1 / 泰山派 RK3566）
 *
 * 一、这个驱动解决什么问题
 *   板子上其实有真看门狗：RK3566 的 DesignWare watchdog，节点 watchdog@fe600000，
 *   compatible = "rockchip,rk3568-wdt","snps,dw-wdt"，内核里 CONFIG_DW_WATCHDOG=y
 *   已经内建，启动时就绑定了它并占用 /dev/watchdog（id 0）。
 *   所以想"练" watchdog 子系统，再写一个真硬件驱动没有位置；本工程用一个
 *   纯软件模拟的设备，把 watchdog 框架的每个环节都走一遍：
 *     watchdog_device / watchdog_ops / watchdog_info / nowayout /
 *     magic close / WDIOC_* ioctl / 超时与喂狗 / 重启通知
 *   板载真看门狗与我们的虚拟设备可以共存（它是 id 0，我们是 id 1）。
 *
 * 二、和前面工程的对比（子系统托管 vs 自己注册字符设备）
 *   led8 / at24c02 里我们自己 alloc_chrdev_region + cdev_add + device_create，
 *   file_operations 一行一行写；watchdog 和 input、IIO、RTC 一样是"子系统"：
 *   驱动只填 ops 和 info，cdev、/dev/watchdogN、fops、ioctl 分发、class 目录
 *   全部由 watchdog 核心（drivers/watchdog/watchdog_dev.c）创建。
 *   驱动里看不到一行 cdev 代码，这就是本工程最想讲清楚的点。
 *
 * 三、时间是怎么"走"的
 *   真实看门狗是硬件计数器，超时由硬件复位。这里用 hrtimer 模拟计数器：
 *     start -> 起一个 timeout 秒的单次定时器
 *     ping  -> 重新起定时器（喂狗）
 *     stop  -> 取消定时器
 *     到期  -> 记录统计 + dev_crit 打印；默认**不**复位
 *   模块参数 reset_on_timeout=1 时，到期会真的调 emergency_restart()，
 *   让板子重启一次，用来直观演示"真狗咬人"。默认 0，避免误伤。
 *
 * 四、并发与上下文
 *   - ops->start/stop/ping/set_timeout 由核心在进程上下文调用
 *     （WDIOC_* ioctl 或 watchdog 核心的 ping worker）。
 *   - hrtimer 回调运行在硬中断上下文（HRTIMER_MODE_REL_HARD）。
 *   - 共享数据用 spinlock 保护；hrtimer_cancel() 会在锁外调用，
 *     回调里也绝不调 hrtimer_cancel()，避免"回调等锁、取消等回调"的死锁。
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/watchdog.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/reboot.h>
#include <linux/device.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/sysfs.h>

#include "wdt_sim_uapi.h"

/* ---------------------------------------------------------------------------
 * 设备私有数据
 * ------------------------------------------------------------------------- */
struct wdt_sim_dev {
	struct device		*dev;

	/* 子系统对象：驱动填好 info/ops/timeout 后交给核心注册 */
	struct watchdog_device	wdd;

	/* 模拟硬件计数器：单次 hrtimer，到期 = 超时 */
	struct hrtimer		timer;

	/* 保护下面所有状态（包括 deadline/armed/统计） */
	spinlock_t		lock;

	/* 下次到期的绝对时间，只用于 WDIOC_GETTIMELEFT 计算剩余秒数 */
	ktime_t			deadline;

	/* 定时器是否在跑（start 之后、stop 或超时之后为 false） */
	bool			armed;

	/* 最近一次 start 之后是否已经超时过（给 status() 用） */
	bool			expired;

	/* 统计，供自定义 sysfs 与 CLI stat 使用 */
	unsigned int		pings;
	unsigned int		timeouts;
	unsigned long long	last_ping_ms;

	/* 模块参数的副本：hrtimer 回调里要用 */
	unsigned int		reset_on_timeout;
};

/* ---------------------------------------------------------------------------
 * 模块参数
 * ------------------------------------------------------------------------- */
static unsigned int timeout_param;
module_param(timeout_param, uint, 0444);
MODULE_PARM_DESC(timeout_param,
	"超时秒数，0 表示看设备树 timeout-sec 或默认 10 秒");

static bool nowayout = false;
module_param(nowayout, bool, 0444);
MODULE_PARM_DESC(nowayout,
	"nowayout=1 时 watchdog 一旦启动就不能关闭（测试 magic close 时用）");

static unsigned int reset_on_timeout;
module_param(reset_on_timeout, uint, 0444);
MODULE_PARM_DESC(reset_on_timeout,
	"1 = 超时后真的调 emergency_restart() 重启板子；默认 0 只打印日志");

/* ---------------------------------------------------------------------------
 * watchdog_info：身份与能力位
 *   options 里的位会出现在 WDIOC_GETSUPPORT 的 wdinfo->options 里，
 *   CLI 的 info 命令把它翻译成可读文字。
 *   - SETTIMEOUT   支持 WDIOC_SETTIMEOUT
 *   - KEEPALIVEPING 支持 WDIOC_KEEPALIVE 喂狗
 *   - MAGICCLOSE   支持"写 V 再 close"正常关闭（否则 close 不会停止）
 *   - CARDRESET    表示"上次重启可能是看门狗导致的"，我们用它标记"发生过超时"
 * ------------------------------------------------------------------------- */
/*
 * struct watchdog_info：看门狗设备能力描述结构体，是 Linux watchdog 子系统标准定义
 * 用户态通过 ioctl WDIOC_GETSUPPORT 拿到这个结构体，wd_identify 工具、watchdog 测试程序都会读取它
 * 内核 watchdog 核心不会仅凭这个结构体去实现功能，它是【能力声明 + 身份标识】，配合 ops 一起工作
 */
 static const struct watchdog_info wdt_sim_info = {
    /*
     * options：能力标志位集合，每一个 bit 代表一项该看门狗支持的特性
     * 这些宏定义在内核头文件 <linux/watchdog.h>
     */
    .options        = WDIOF_SETTIMEOUT |        // 支持 WDIOC_SETTIMEOUT ioctl，允许用户态修改看门狗超时时间
                      WDIOF_KEEPALIVEPING |     // 支持喂狗（keepalive），用户态可以通过 WDIOC_KEEPALIVE 或者 write 一个字节喂狗
                      WDIOF_MAGICCLOSE |        // 支持 Magic Close 机制：用户向 /dev/watchdog 写入字符 'V' 之后再 close，才会停止看门狗；
                                                // 如果没有写 V 直接 close，看门狗继续运行（防止应用异常退出导致看门狗停掉）
                      WDIOF_CARDRESET,          // 表示设备可以上报“上次复位是看门狗导致”；
                                                // 我们这个模拟驱动里用它在 status 回调标记曾经发生过超时，供用户态识别
    .firmware_version   = 1,                    // 固件版本号，纯展示用途，内核不做校验，只是给用户态识别版本
    .identity       = WDT_SIM_IDENTITY,         // 设备名称字符串，身份标识，wd_identify 等工具会打印这个名字
};


/* ---------------------------------------------------------------------------
 * 内部工具
 * ------------------------------------------------------------------------- */

/*
 * 起（或重起）定时器。调用者必须持有 priv->lock。
 * hrtimer_start() 不会等待正在执行的回调返回，所以在锁内调用是安全的；
 * 真正不能进锁的是 hrtimer_cancel()（见 wdt_sim_stop）。
 */
static void wdt_sim_arm_locked(struct wdt_sim_dev *priv, unsigned int seconds)
{
	ktime_t period = ktime_set(seconds, 0);

	priv->deadline = ktime_add(ktime_get(), period);
	priv->armed = true;
	priv->expired = false;
	hrtimer_start(&priv->timer, period, HRTIMER_MODE_REL_HARD);
}

/* ---------------------------------------------------------------------------
 * hrtimer 回调：模拟"计数器归零"
 * 本函数是高精度定时器到期回调，在 HRTIMER_MODE_REL_HARD 模式下：
 * 运行在【硬中断上下文】，有严格约束：
 *   1. 禁止任何会睡眠的函数（mutex、kmalloc(GFP_KERNEL)、wait、文件操作等）
 *   2. 不能直接调用 hrtimer_cancel()：cancel 会等待回调完成，会死锁
 *   3. 使用 spin_lock_irqsave，保护共享状态同时关闭本地中断，防止中断嵌套竞争
 *
 * 业务语义：模拟看门狗硬件计数器走到 0 → 看门狗超时
 * 默认行为：打日志、标记超时状态，不复位；
 * 模块参数 reset_on_timeout=1 时，调用 emergency_restart 触发系统紧急重启。
 * 返回值告诉 hrtimer 框架：这个定时器要不要再次自动调度。
 * ------------------------------------------------------------------------- */
static enum hrtimer_restart wdt_sim_timer_fn(struct hrtimer *timer)
{
	/* 通过 container_of，从 hrtimer 成员地址反推出整个私有设备结构体 */
	struct wdt_sim_dev *priv = container_of(timer, struct wdt_sim_dev, timer);
	unsigned long flags;
	unsigned int pings, timeouts;
	unsigned int timeout;

	/*
	* spin_lock_irqsave：
	*  1. 保存当前本地中断标志到 flags
	*  2. 关本地中断 + 获取自旋锁
	*  适合中断上下文：防止同一个 CPU 上其他中断抢占、修改这份共享数据
	*/
	spin_lock_irqsave(&priv->lock, flags);

	priv->armed = false;        // 定时器不再处于“已启动倒计时”状态
	priv->expired = true;       // 标记：本次看门狗已经超时（给 status 回调上报 WDIOF_CARDRESET）
	priv->timeouts++;           // 超时统计计数 +1
	/* 把需要打印的值拷贝到局部变量，锁内只做简单赋值，缩短锁持有时间 */
	pings = priv->pings;
	timeouts = priv->timeouts;
	timeout = priv->wdd.timeout;

	/* 释放锁，恢复之前保存的本地中断状态 */
	spin_unlock_irqrestore(&priv->lock, flags);

	/* 打印告警日志，dev_crit 是内核设备日志级别 CRIT */
	dev_crit(priv->dev,
		"timeout after %u s (pings=%u, timeouts=%u) - the dog is barking\n",
		timeout, pings, timeouts);

	/* 如果开启了超时复位选项，执行紧急重启 */
	if (priv->reset_on_timeout) {
		dev_emerg(priv->dev,
			"reset_on_timeout=1, calling emergency_restart()\n");
		/* emergency_restart：内核紧急重启接口，尽量绕过正常关机流程，快速复位；
		* 注意：这个函数本身不一定保证一定成功，取决于平台、内核配置。
		*/
		emergency_restart();
	}

	/*
	* HRTIMER_NORESTART：告诉 hrtimer 核心，本次回调结束后，不再自动重新启动定时器。
	* 看门狗是“一次性倒计时”：超时之后，必须由上层再次 start/ping 才会重新计时，
	* 不能自己循环跑。和周期性定时器（HRTIMER_RESTART）区分开。
	*/
	return HRTIMER_NORESTART;
}
 

/* ---------------------------------------------------------------------------
 * watchdog_ops
 *   start 是唯一必须实现的；stop/ping/set_timeout/get_timeleft/status 按需。
 *   返回值：0 成功，负 errno 失败（核心会把它传给用户态 ioctl）。
 * ------------------------------------------------------------------------- */

/* 启动：核心在 open() 时调用（若设备尚未运行），或 WDIOC_SETOPTIONS 使能时调用 */
static int wdt_sim_start(struct watchdog_device *wdd)
{
	struct wdt_sim_dev *priv = watchdog_get_drvdata(wdd);
	unsigned long flags;

	spin_lock_irqsave(&priv->lock, flags);
	wdt_sim_arm_locked(priv, wdd->timeout);
	spin_unlock_irqrestore(&priv->lock, flags);

	dev_info(priv->dev, "started, timeout=%u s\n", wdd->timeout);
	return 0;
}

/* 停止：核心在 close()（且写了 magic 字符 V）或 WDIOC_SETOPTIONS 关闭时调用 */
static int wdt_sim_stop(struct watchdog_device *wdd)
{
	struct wdt_sim_dev *priv = watchdog_get_drvdata(wdd);
	unsigned long flags;

	/* hrtimer_cancel 会等待正在执行的回调结束，所以必须放在锁外面 */
	hrtimer_cancel(&priv->timer);

	spin_lock_irqsave(&priv->lock, flags);
	priv->armed = false;
	spin_unlock_irqrestore(&priv->lock, flags);

	dev_info(priv->dev, "stopped (pings=%u, timeouts=%u)\n",
		 priv->pings, priv->timeouts);
	return 0;
}

/* 喂狗：WDIOC_KEEPALIVE、write() 一个字节、或核心 ping worker 调用 */
static int wdt_sim_ping(struct watchdog_device *wdd)
{
	struct wdt_sim_dev *priv = watchdog_get_drvdata(wdd);
	unsigned long flags;

	spin_lock_irqsave(&priv->lock, flags);
	wdt_sim_arm_locked(priv, wdd->timeout);
	priv->pings++;
	priv->last_ping_ms = ktime_to_ms(ktime_get());
	spin_unlock_irqrestore(&priv->lock, flags);

	return 0;
}

/* 改超时：WDIOC_SETTIMEOUT 时调用；如果正在跑，按新超时重排定时器 */
static int wdt_sim_set_timeout(struct watchdog_device *wdd, unsigned int timeout)
{
	struct wdt_sim_dev *priv = watchdog_get_drvdata(wdd);
	unsigned long flags;

	spin_lock_irqsave(&priv->lock, flags);
	wdd->timeout = timeout;
	if (priv->armed)
		wdt_sim_arm_locked(priv, timeout);
	spin_unlock_irqrestore(&priv->lock, flags);

	dev_info(priv->dev, "timeout changed to %u s\n", timeout);
	return 0;
}

/* 剩余秒数：WDIOC_GETTIMELEFT；没在跑就返回 0 */
static unsigned int wdt_sim_get_timeleft(struct watchdog_device *wdd)
{
	struct wdt_sim_dev *priv = watchdog_get_drvdata(wdd);
	unsigned long flags;
	ktime_t remaining;
	u64 secs = 0;

	spin_lock_irqsave(&priv->lock, flags);
	if (priv->armed) {
		remaining = ktime_sub(priv->deadline, ktime_get());
		if (ktime_to_ns(remaining) > 0)
			secs = div_u64(ktime_to_ns(remaining) + NSEC_PER_SEC - 1,
				       NSEC_PER_SEC);
	}
	spin_unlock_irqrestore(&priv->lock, flags);

	return (unsigned int)secs;
}

/* 状态位：WDIOC_GETSTATUS 返回它（WDIOF_* 位） */
static unsigned int wdt_sim_status(struct watchdog_device *wdd)
{
	struct wdt_sim_dev *priv = watchdog_get_drvdata(wdd);
	unsigned int status = WDIOF_KEEPALIVEPING | WDIOF_SETTIMEOUT;

	if (priv->expired)
		status |= WDIOF_CARDRESET;

	return status;
}

/*
 * struct watchdog_ops：看门狗硬件操作回调表，Linux watchdog 子系统标准接口
 * 它是【驱动 → watchdog 核心】的回调契约
 * 用户态不会直接调用这几个函数；用户态通过 /dev/watchdogN 的 open / write / ioctl，
 * 由 watchdog 核心（watchdog_dev.c）做分发、校验、状态管理，再按需调用这里的回调。
 */
static const struct watchdog_ops wdt_sim_ops = {
	.owner          = THIS_MODULE,        // 所属模块，核心用来做模块引用计数，防止回调执行时模块被卸载
	.start          = wdt_sim_start,      // 启动看门狗；核心在合适时机调用
	.stop           = wdt_sim_stop,      // 停止看门狗；满足停止条件时核心调用
	.ping           = wdt_sim_ping,      // 喂狗（keepalive），刷新倒计时
	.set_timeout    = wdt_sim_set_timeout,// 修改超时时间
	.get_timeleft   = wdt_sim_get_timeleft,// 获取距离超时还剩多少秒
	.status         = wdt_sim_status,     // 获取当前看门狗状态标志位
};


/* ---------------------------------------------------------------------------
 * 自定义 sysfs 属性
 *   为什么需要：本次内核配置里 CONFIG_WATCHDOG_SYSFS 没开，核心不会创建
 *   timeout/state/timeleft 这些属性，调试时不好观察。
 *   驱动可以通过 wdd.groups 让核心在 device_add 时一并创建属性组，
 *   于是 /sys/class/watchdog/watchdogN/ 下就有了下面这些文件。
 *
 *   属性回调里的 dev 是核心创建的 class device，核心在它上面
 *   dev_set_drvdata(&wd_data->dev, wdd) 存了 wdd，所以：
 *     wdd  = dev_get_drvdata(dev)
 *     priv = watchdog_get_drvdata(wdd)
 * ------------------------------------------------------------------------- */

static ssize_t sim_identity_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", WDT_SIM_IDENTITY);
}

static ssize_t sim_pings_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct watchdog_device *wdd = dev_get_drvdata(dev);
	struct wdt_sim_dev *priv = watchdog_get_drvdata(wdd);

	return sysfs_emit(buf, "%u\n", priv->pings);
}

static ssize_t sim_timeouts_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct watchdog_device *wdd = dev_get_drvdata(dev);
	struct wdt_sim_dev *priv = watchdog_get_drvdata(wdd);

	return sysfs_emit(buf, "%u\n", priv->timeouts);
}

static ssize_t sim_last_ping_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct watchdog_device *wdd = dev_get_drvdata(dev);
	struct wdt_sim_dev *priv = watchdog_get_drvdata(wdd);

	return sysfs_emit(buf, "%llu\n", priv->last_ping_ms);
}

static ssize_t sim_expired_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct watchdog_device *wdd = dev_get_drvdata(dev);
	struct wdt_sim_dev *priv = watchdog_get_drvdata(wdd);

	return sysfs_emit(buf, "%u\n", priv->expired ? 1 : 0);
}

static ssize_t sim_running_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct watchdog_device *wdd = dev_get_drvdata(dev);
	struct wdt_sim_dev *priv = watchdog_get_drvdata(wdd);

	return sysfs_emit(buf, "%u\n", priv->armed ? 1 : 0);
}

/*
 * DEVICE_ATTR_RO 是内核定义的宏，用来快速创建【只读】的 device 属性。
 * RO = Read Only，只有 show 回调，没有 store 回调；用户态只能 cat，不能 echo 写入。
 *
 * 宏原型简化理解：
 * #define DEVICE_ATTR_RO(_name) \
 *  static struct device_attribute dev_attr_##_name = { \
 *      .attr = { .name = __stringify(_name), .mode = 0444 }, \
 *      .show = _name##_show, \
 *  }
 *
 * 展开效果举例：
 * DEVICE_ATTR_RO(sim_pings);
 * 会生成：
 * static struct device_attribute dev_attr_sim_pings = {
 *     .attr.name = "sim_pings",
 *     .attr.mode = 0444,   // 权限：只读
 *     .show = sim_pings_show,
 * };
 *
 * 要求：必须提前手写一个名字匹配的 show 函数：
 * static ssize_t sim_pings_show(struct device *dev, ...)
 * 命名规则：<name>_show，宏会自动绑定。
 */
 static DEVICE_ATTR_RO(sim_identity);   // 只读属性：sim_identity，回调 sim_identity_show
 static DEVICE_ATTR_RO(sim_pings);      // 只读属性：sim_pings，回调 sim_pings_show
 static DEVICE_ATTR_RO(sim_timeouts);   // 只读属性：sim_timeouts，回调 sim_timeouts_show
 static DEVICE_ATTR_RO(sim_last_ping);  // 只读属性：sim_last_ping，回调 sim_last_ping_show
 static DEVICE_ATTR_RO(sim_expired);    // 只读属性：sim_expired，回调 sim_expired_show
 static DEVICE_ATTR_RO(sim_running);    // 只读属性：sim_running，回调 sim_running_show
 

/*
 * ATTRIBUTE_GROUPS() 生成的是 "const struct attribute_group *wdt_sim_groups[]"，
 * 正好赋给 watchdog_device.groups（类型 const struct attribute_group **）。
 * 注意命名要和使用 DEVICE_ATTR_RO 里的名字对上：sim_pings -> sim_pings_show。
 */
/*
 * 目的：构造一组自定义 sysfs 属性，挂载到 watchdog 类设备下
 * 路径一般是：/sys/class/watchdog/watchdogN/xxx
 * 适用场景：内核 CONFIG_WATCHDOG_SYSFS 关闭时，watchdog 核心自带属性不会生成，
 * 驱动自己附加这一组调试属性，方便看 pings、timeouts、running 状态等私有统计。
 *
 * 原理梳理：
 * 1. DEVICE_ATTR_RO(name) 宏会自动生成：
 *    - struct device_attribute dev_attr_##name
 *    - 对应的 show 回调：name##_show
 *    例如 DEVICE_ATTR_RO(sim_pings) → dev_attr_sim_pings、sim_pings_show
 * 2. struct attribute 是 sysfs 最基础单元；每个 device_attribute 内嵌一个 struct attribute。
 * 3. 先把所有属性的 .attr 指针放进数组，以 NULL 收尾，构成一个属性组。
 * 4. ATTRIBUTE_GROUPS() 是内核辅助宏，接收“前缀名”，自动生成：
 *    const struct attribute_group wdt_sim_group = { .attrs = wdt_sim_attrs };
 *    const struct attribute_group *wdt_sim_groups[] = { &wdt_sim_group, NULL };
 * 5. watchdog_device.groups 类型是 const struct attribute_group **，接收这个数组；
 *    watchdog 核心在注册 class device 的时候，会把这组属性一并创建到 sysfs。
 */
 static struct attribute *wdt_sim_attrs[] = {
    &dev_attr_sim_identity.attr,   // 设备标识字符串，对应 sim_identity_show
    &dev_attr_sim_pings.attr,      // 喂狗次数统计，对应 sim_pings_show
    &dev_attr_sim_timeouts.attr,   // 超时次数统计，对应 sim_timeouts_show
    &dev_attr_sim_last_ping.attr,  // 最近一次喂狗的时间戳（ms）
    &dev_attr_sim_expired.attr,    // 是否发生过超时标记
    &dev_attr_sim_running.attr,    // 看门狗定时器当前是否 armed（正在倒计时）
    NULL,                          // 数组哨兵，标记属性列表结束，内核遍历识别边界
};

/*
 * ATTRIBUTE_GROUPS 宏展开：
 * 输入 wdt_sim，会自动生成两个对象：
 * 1. wdt_sim_group：单个 attribute_group，里面指向上面 wdt_sim_attrs
 * 2. wdt_sim_groups：指针数组，存放 &wdt_sim_group，最后 NULL
 *
 * 最后赋值 priv->wdd.groups = wdt_sim_groups;
 * 由 watchdog 核心在 device_add 流程中调用 sysfs 接口创建文件。
 *
 * 约束：
 * - 命名必须对齐：DEVICE_ATTR_RO(sim_pings) → dev_attr_sim_pings
 * - 这里全部是 RO（只读），只有 show 回调，没有 store，用户态不能写
 * - show 回调运行在内核上下文，需要自己加锁保护私有数据（代码里已经做了 spinlock）
 */
ATTRIBUTE_GROUPS(wdt_sim);


/* ---------------------------------------------------------------------------
 * platform_driver
 * ------------------------------------------------------------------------- */
static int wdt_sim_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct wdt_sim_dev *priv;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	spin_lock_init(&priv->lock);
	priv->reset_on_timeout = reset_on_timeout;

	/*
	 * 填 watchdog_device：
	 *   info/ops 是必须的；min/max_timeout 限定 SETTIMEOUT 的合法范围；
	 *   timeout 是默认值（随后可能被模块参数或设备树覆盖）。
	 *   parent 用来在日志里显示设备名（watchdog%d）。
	 */
	priv->wdd.info		= &wdt_sim_info;
	priv->wdd.ops		= &wdt_sim_ops;
	priv->wdd.parent	= dev;
	priv->wdd.min_timeout	= WDT_SIM_MIN_TIMEOUT;
	priv->wdd.max_timeout	= WDT_SIM_MAX_TIMEOUT;
	priv->wdd.timeout	= WDT_SIM_DEFAULT_TIMEOUT;
	priv->wdd.groups	= wdt_sim_groups;

	watchdog_set_drvdata(&priv->wdd, priv);

	/* nowayout：一旦启动，close 也停不下来（需要写 V 的 magic close 被禁用） */
	watchdog_set_nowayout(&priv->wdd, nowayout);

	/*
	 * 关机/卸载时先停掉计时器：
	 *   - stop_on_reboot：重启流程里核心会调 ops->stop，避免重启过程中打印超时
	 *   - stop_on_unregister：卸载时核心也会调 ops->stop
	 */
	watchdog_stop_on_reboot(&priv->wdd);
	watchdog_stop_on_unregister(&priv->wdd);

	/*
	 * 超时优先级：模块参数 timeout_param > 设备树 timeout-sec > 默认 10。
	 * watchdog_init_timeout() 内部会先看 timeout_parm，再看 DT 属性，
	 * 都不合法时返回 -EINVAL，但 wdd->timeout 保持原来的默认值。
	 */
	ret = watchdog_init_timeout(&priv->wdd, timeout_param, dev);
	if (ret)
		dev_warn(dev, "timeout-sec 不合法，继续使用 %u s\n",
			 priv->wdd.timeout);

	/* 模拟计数器：单调时钟 + 硬中断模式（回调在硬中断上下文执行） */
	hrtimer_init(&priv->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	priv->timer.function = wdt_sim_timer_fn;

	/* 交给核心：分配 id、创建 /dev/watchdogN 与 class 目录、挂属性组 */
	ret = devm_watchdog_register_device(dev, &priv->wdd);
	if (ret) {
		dev_err(dev, "watchdog 注册失败: %d\n", ret);
		return ret;
	}

	platform_set_drvdata(pdev, priv);

	dev_info(dev,
		 "registered as watchdog%d (/dev/watchdog%d), timeout %u..%u s, default %u s, nowayout=%d, reset_on_timeout=%u\n",
		 priv->wdd.id, priv->wdd.id,
		 priv->wdd.min_timeout, priv->wdd.max_timeout,
		 priv->wdd.timeout, nowayout ? 1 : 0, priv->reset_on_timeout);

	return 0;
}

static int wdt_sim_remove(struct platform_device *pdev)
{
	struct wdt_sim_dev *priv = platform_get_drvdata(pdev);

	/* 卸载前一定先停计时器，否则回调可能在 priv 释放后还敢跑 */
	hrtimer_cancel(&priv->timer);

	dev_info(priv->dev, "removed (pings=%u, timeouts=%u)\n",
		 priv->pings, priv->timeouts);
	return 0;
}

static const struct of_device_id wdt_sim_of_match[] = {
	{ .compatible = "work,wdt-sim" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, wdt_sim_of_match);

static struct platform_driver wdt_sim_driver = {
	.probe		= wdt_sim_probe,
	.remove		= wdt_sim_remove,
	.driver		= {
		.name	= WDT_SIM_DRIVER_NAME,
		.of_match_table = wdt_sim_of_match,
	},
};
module_platform_driver(wdt_sim_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("fxy");
MODULE_DESCRIPTION("Virtual watchdog driver (watchdog subsystem demo)");
MODULE_ALIAS("platform:wdt-sim");
