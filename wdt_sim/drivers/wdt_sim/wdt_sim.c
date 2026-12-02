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
static const struct watchdog_info wdt_sim_info = {
	.options		= WDIOF_SETTIMEOUT |
				  WDIOF_KEEPALIVEPING |
				  WDIOF_MAGICCLOSE |
				  WDIOF_CARDRESET,
	.firmware_version	= 1,
	.identity		= WDT_SIM_IDENTITY,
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
 *   运行在硬中断上下文，所以：
 *     - 只拿 spin_lock_irqsave，不做可能睡眠的操作
 *     - 不调用 hrtimer_cancel()、不调用可能睡眠的接口
 *   默认只记录 + 打印；reset_on_timeout=1 时才真重启。
 * ------------------------------------------------------------------------- */
static enum hrtimer_restart wdt_sim_timer_fn(struct hrtimer *timer)
{
	struct wdt_sim_dev *priv = container_of(timer, struct wdt_sim_dev, timer);
	unsigned long flags;
	unsigned int pings, timeouts;
	unsigned int timeout;

	spin_lock_irqsave(&priv->lock, flags);
	priv->armed = false;
	priv->expired = true;
	priv->timeouts++;
	pings = priv->pings;
	timeouts = priv->timeouts;
	timeout = priv->wdd.timeout;
	spin_unlock_irqrestore(&priv->lock, flags);

	dev_crit(priv->dev,
		 "timeout after %u s (pings=%u, timeouts=%u) - the dog is barking\n",
		 timeout, pings, timeouts);

	if (priv->reset_on_timeout) {
		dev_emerg(priv->dev,
			  "reset_on_timeout=1, calling emergency_restart()\n");
		emergency_restart();
	}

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

static const struct watchdog_ops wdt_sim_ops = {
	.owner		= THIS_MODULE,
	.start		= wdt_sim_start,
	.stop		= wdt_sim_stop,
	.ping		= wdt_sim_ping,
	.set_timeout	= wdt_sim_set_timeout,
	.get_timeleft	= wdt_sim_get_timeleft,
	.status		= wdt_sim_status,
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

static DEVICE_ATTR_RO(sim_identity);
static DEVICE_ATTR_RO(sim_pings);
static DEVICE_ATTR_RO(sim_timeouts);
static DEVICE_ATTR_RO(sim_last_ping);
static DEVICE_ATTR_RO(sim_expired);
static DEVICE_ATTR_RO(sim_running);

/*
 * ATTRIBUTE_GROUPS() 生成的是 "const struct attribute_group *wdt_sim_groups[]"，
 * 正好赋给 watchdog_device.groups（类型 const struct attribute_group **）。
 * 注意命名要和使用 DEVICE_ATTR_RO 里的名字对上：sim_pings -> sim_pings_show。
 */
static struct attribute *wdt_sim_attrs[] = {
	&dev_attr_sim_identity.attr,
	&dev_attr_sim_pings.attr,
	&dev_attr_sim_timeouts.attr,
	&dev_attr_sim_last_ping.attr,
	&dev_attr_sim_expired.attr,
	&dev_attr_sim_running.attr,
	NULL,
};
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
