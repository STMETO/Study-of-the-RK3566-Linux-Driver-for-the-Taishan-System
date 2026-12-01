// SPDX-License-Identifier: GPL-2.0
/*
 * rtc_sim.c - 虚拟 RTC 驱动（RTC 子系统练习）
 *
 * 一、这个驱动为什么存在
 *   泰山派板子上唯一的 RTC 在 RK809 PMIC 内部（drivers/rtc/rtc-rk808.c），
 *   已经被内核驱动占用，没法再写第二份去"学"它。所以这里用纯软件模拟一个
 *   RTC 芯片：时间由"模块加载时刻 + 单调时钟流逝"算出来，闹钟用 hrtimer
 *   模拟，其余全部交给 Linux 的 RTC 子系统。
 *
 *   目的不是模拟得像，而是把 RTC 子系统的三层结构走一遍：
 *       用户态 (/dev/rtcN ioctl、sysfs)
 *          |
 *       RTC 核心 (drivers/rtc/class.c + dev.c + sysfs.c + interface.c)
 *          |
 *       本驱动 (platform_driver + struct rtc_class_ops)
 *
 *   和 led8 / at24c02 最大的区别：那两个工程是**手写 cdev**，本工程一行
 *   cdev 代码都不写——cdev、/dev/rtcN、fops、ioctl 分发、sysfs 属性、
 *   /proc/driver/rtc 全部由 RTC 核心在 devm_rtc_register_device() 里替我们建好。
 *   这正是"子系统化驱动"和"裸字符设备驱动"的分水岭。
 *
 * 二、要实现的回调（struct rtc_class_ops）
 *   .read_time        读当前时间
 *   .set_time         写当前时间
 *   .read_alarm       读闹钟
 *   .set_alarm        设/清闹钟
 *   .alarm_irq_enable 打开/关闭闹钟中断（ioctl RTC_AIE_ON/OFF 会走到这里）
 *
 *   注意：RTC_UIE_ON（1Hz 更新中断）**不需要驱动额外实现**。RTC 核心会用
 *   "周期 1 秒的软件 timer"驱动我们上面的 .set_alarm，闹钟事件回来后再由核心
 *   自己产生 RTC_UF 事件——所以只要 .set_alarm/.alarm_irq_enable 是对的，
 *   UIE 就自动能用。这一点很多人写 RTC 驱动时会误解。
 *
 * 三、"硬件"抽象
 *   以后换成真实的 I2C RTC 芯片（DS3231 / PCF8563）时，只需要把下面三个
 *   函数换成"读/写芯片寄存器"：
 *       rtc_sim_now_locked()      读当前时间
 *       rtc_sim_apply_time_locked() 写当前时间
 *       rtc_sim_alarm_start_locked() / hrtimer 换成芯片的 ALARM 寄存器 + IRQ
 *   其余代码（ops 表、probe/remove 顺序）完全不用改。
 *
 * 四、DT 节点
 *   rtc-sim {
 *       compatible = "work,rtc-sim";
 *       status = "okay";
 *   };
 *   没有 reg，没有 pinctrl，没有 interrupts —— 因为它是纯软件设备，
 *   不挂任何总线、不占任何引脚、不接任何中断线。
 */

#include <linux/device.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/rtc.h>
#include <linux/slab.h>
#include <linux/sysfs.h>

#include "rtc_sim_uapi.h"

/*
 * 驱动的私有数据。
 *
 * 时间模型（关键）：
 *   base     —— 基准时刻（epoch 秒），模块加载时 = 系统时间，set_time 时改写
 *   base_kt  —— 记录 base 那一刻的 CLOCK_MONOTONIC 值
 *
 *   之后任何时刻的 RTC 时间 = base + (ktime_get() - base_kt) 折算成整秒
 *                          + 人为引入的 drift_ppm 误差
 *
 *   这样做的好处：不需要一个每秒打断 CPU 的定时器来"走秒"，读时间时现算，
 *   精度取决于时钟源的精度，和真实 RTC 芯片的"芯片内部自己走秒"效果一致。
 *
 * 闹钟模型：
 *   alarm        —— 最近一次用户设置的闹钟（含 enabled/time）
 *   alarm_timer  —— 到点时触发 hrtimer，我们在回调里调 rtc_update_irq()
 *                   把 RTC_AF 事件上报给 RTC 核心
 */
struct rtc_sim_dev {
	struct device *dev;
	struct rtc_device *rtc;		/* RTC 核心分配的设备对象 */
	struct mutex lock;		/* 保护 base / base_kt / drift / alarm */

	time64_t base;			/* 基准时刻（epoch 秒） */
	ktime_t base_kt;		/* 记录 base 时的单调时钟 */
	u32 drift_ppm;			/* 人为走时误差，单位 ppm */

	struct hrtimer alarm_timer;	/* 模拟 RTC 的 ALARM 输出 */
	struct rtc_wkalrm alarm;	/* 闹钟的"寄存器内容" */
};

/* 模块参数：加载时把时间固定成某个 epoch（0 = 用当前系统时间） */
static unsigned long long start_epoch;
module_param(start_epoch, ullong, 0444);
MODULE_PARM_DESC(start_epoch, "Fixed start time in seconds since 1970 (0 = use system time)");

/* ------------------------------------------------------------------------- */
/* "硬件层"：时间的读与写                                                     */
/* ------------------------------------------------------------------------- */

/*
 * 算出此刻的 RTC 时间（调用者必须持有 priv->lock）。
 *
 * 说明：
 *   - ktime_get() 是 CLOCK_MONOTONIC，不受用户改系统时间影响，正合适做"流逝"；
 *   - 先算整秒流逝，再按 ppm 加误差：drift = 经过的秒数 * ppm / 1000000；
 *   - 用 div_s64 做 64 位除法，避免 32 位乘法溢出（内核不允许直接用 / 做除法）。
 */
static time64_t rtc_sim_now_locked(struct rtc_sim_dev *priv)
{
	s64 elapsed_ns = ktime_to_ns(ktime_sub(ktime_get(), priv->base_kt));
	s64 elapsed_sec = div_s64(elapsed_ns, NSEC_PER_SEC);
	s64 drift_sec = div_s64(elapsed_sec * (s64)priv->drift_ppm, 1000000);

	return priv->base + elapsed_sec + drift_sec;
}

/*
 * 写当前时间（调用者必须持有 priv->lock）。
 *
 * 把"用户想设定的时刻"记成新的 base，同时把单调时钟的起点也重置到此刻，
 * 这样上一行的 now 公式立刻从新时间开始走。
 */
static void rtc_sim_apply_time_locked(struct rtc_sim_dev *priv, time64_t secs)
{
	priv->base = secs;
	priv->base_kt = ktime_get();
}

/* ------------------------------------------------------------------------- */
/* 闹钟的"硬件层"                                                             */
/* ------------------------------------------------------------------------- */

/*
 * 按 priv->alarm 里的目标时间启动（或重启动）闹钟 hrtimer（调用者持锁）。
 *
 * 目标时间已经过去了怎么办？
 *   真实芯片会立刻置位中断标志，这里就退化成 1ms 后触发，语义一致，
 *   同时避免给 RTC 核心返回 -ETIME 后它反复重试。
 */
static void rtc_sim_alarm_start_locked(struct rtc_sim_dev *priv)
{
	time64_t now = rtc_sim_now_locked(priv);
	time64_t target = rtc_tm_to_time64(&priv->alarm.time);
	s64 delta_sec = target - now;
	ktime_t delta;

	if (delta_sec <= 0)
		delta = ns_to_ktime(NSEC_PER_MSEC);	/* 已经过期：1ms 后上报 */
	else
		delta = ktime_set(delta_sec, 0);

	hrtimer_start(&priv->alarm_timer, delta, HRTIMER_MODE_REL);
}

/*
 * 闹钟到点：这是本驱动里唯一"主动产生中断"的地方。
 *
 * rtc_update_irq(rtc, num, events) 是 RTC 核心提供的上报接口：
 *   num    —— 本次上报了几个事件（通常 1）
 *   events —— RTC_IRQF | RTC_AF（闹钟）或 RTC_IRQF | RTC_UF（更新中断）
 *
 * 核心收到后会：
 *   - 把事件攒进 rtc->irq_data
 *   - 唤醒阻塞在 /dev/rtcN read()/poll() 上的进程
 *   - 向 fasync 注册的进程发 SIGIO
 *   - 如果是 UIE 的周期 timer（core 自己排的），还会重排下一次
 *
 * 注意：这里**不能**去拿 priv->lock —— set_alarm() 里会持锁调用
 * hrtimer_cancel()，而 hrtimer_cancel() 要等正在运行的回调结束，
 * 如果回调里也抢同一把锁就会死锁。回调只做"置 enabled=0 + 上报"两件事，
 * 不访问需要加锁的数据。
 */
static enum hrtimer_restart rtc_sim_alarm_fn(struct hrtimer *timer)
{
	struct rtc_sim_dev *priv =
		container_of(timer, struct rtc_sim_dev, alarm_timer);

	/* 一次性闹钟：触发后自动清 enabled，和真实芯片"ALM 标志置位"对应 */
	priv->alarm.enabled = 0;
	priv->alarm.pending = 0;

	rtc_update_irq(priv->rtc, 1, RTC_IRQF | RTC_AF);

	return HRTIMER_NORESTART;
}

/* ------------------------------------------------------------------------- */
/* struct rtc_class_ops 的实现                                                */
/* ------------------------------------------------------------------------- */

/*
 * 读当前时间。
 *
 * 参数 dev 是"物理设备"（这里是 platform_device 的 dev），不是 rtc_device，
 * 所以要用 dev_get_drvdata() 把 probe 里存的私有数据取回来。
 */
static int rtc_sim_read_time(struct device *dev, struct rtc_time *tm)
{
	struct rtc_sim_dev *priv = dev_get_drvdata(dev);

	mutex_lock(&priv->lock);
	rtc_time64_to_tm(rtc_sim_now_locked(priv), tm);
	mutex_unlock(&priv->lock);

	return 0;
}

/*
 * 设当前时间。
 *
 * 必须先 rtc_valid_tm() 校验：年月日时分秒有没有越界（比如 2 月 30 日、
 * 时=25）。RTC 核心对 set_time 的返回值很敏感，返回 -EINVAL 会直接透传给
 * 用户态 ioctl，所以不要"猜着修"。
 */
static int rtc_sim_set_time(struct device *dev, struct rtc_time *tm)
{
	struct rtc_sim_dev *priv = dev_get_drvdata(dev);
	time64_t secs;

	if (rtc_valid_tm(tm))
		return -EINVAL;

	secs = rtc_tm_to_time64(tm);

	mutex_lock(&priv->lock);
	rtc_sim_apply_time_locked(priv, secs);
	mutex_unlock(&priv->lock);

	dev_dbg(dev, "time set to %ptR\n", tm);
	return 0;
}

/* 读闹钟，直接把"寄存器内容"拷回去 */
static int rtc_sim_read_alarm(struct device *dev, struct rtc_wkalrm *alrm)
{
	struct rtc_sim_dev *priv = dev_get_drvdata(dev);

	mutex_lock(&priv->lock);
	*alrm = priv->alarm;
	mutex_unlock(&priv->lock);

	return 0;
}

/*
 * 设/清闹钟。
 *
 * alrm->enabled = 1 表示"设了且要使能"，0 表示"清闹钟"。
 *
 * 这里要处理 RTC 核心的一个用法：当用户打开 UIE（RTC_UIE_ON）时，核心会
 * 往 rtc->timerqueue 里排一个周期 1 秒的软件 timer，然后通过 __rtc_set_alarm()
 * 把"下一次到期时刻"作为闹钟写到我们这里（enabled=1）。所以 .set_alarm 会
 * 被核心高频调用，必须每次都老老实实重排 hrtimer，不能只在第一次生效。
 */
static int rtc_sim_set_alarm(struct device *dev, struct rtc_wkalrm *alrm)
{
	struct rtc_sim_dev *priv = dev_get_drvdata(dev);

	if (alrm->enabled && rtc_valid_tm(&alrm->time))
		return -EINVAL;

	mutex_lock(&priv->lock);

	/* 先停掉旧的闹钟，避免清了闹钟却还留在 hrtimer 队列里 */
	hrtimer_cancel(&priv->alarm_timer);

	priv->alarm = *alrm;
	priv->alarm.pending = 0;

	if (alrm->enabled) {
		rtc_sim_alarm_start_locked(priv);
		dev_dbg(dev, "alarm set to %ptR\n", &alrm->time);
	} else {
		dev_dbg(dev, "alarm disabled\n");
	}

	mutex_unlock(&priv->lock);

	return 0;
}

/*
 * 打开/关闭闹钟中断（ioctl RTC_AIE_ON / RTC_AIE_OFF）。
 *
 * 真实芯片这里是写 ALM 中断使能位；虚拟设备就是启动/停止 hrtimer。
 * 注意：enabled=1 时如果从没设过闹钟（alarm.time 全 0），rtc_valid_tm() 会
 * 失败，返回 -EINVAL 让用户态知道"你还没设闹钟就开中断了"。
 */
static int rtc_sim_alarm_irq_enable(struct device *dev, unsigned int enabled)
{
	struct rtc_sim_dev *priv = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&priv->lock);

	if (enabled) {
		if (rtc_valid_tm(&priv->alarm.time)) {
			ret = -EINVAL;
		} else {
			priv->alarm.enabled = 1;
			rtc_sim_alarm_start_locked(priv);
		}
	} else {
		hrtimer_cancel(&priv->alarm_timer);
		priv->alarm.enabled = 0;
	}

	mutex_unlock(&priv->lock);

	return ret;
}

/*
 * 回调表：这就是"驱动到底要实现什么"的完整答案。
 * 没实现的回调（ioctl/proc/offset/param）留空，RTC 核心会自动降级：
 * 比如没有 .set_offset 就不暴露校准接口。
 */
static const struct rtc_class_ops rtc_sim_ops = {
	.read_time		= rtc_sim_read_time,
	.set_time		= rtc_sim_set_time,
	.read_alarm		= rtc_sim_read_alarm,
	.set_alarm		= rtc_sim_set_alarm,
	.alarm_irq_enable	= rtc_sim_alarm_irq_enable,
};

/* ------------------------------------------------------------------------- */
/* sysfs 调试属性（可选，用来观察虚拟设备的内部状态）                          */
/* ------------------------------------------------------------------------- */

static ssize_t base_epoch_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct rtc_sim_dev *priv = dev_get_drvdata(dev);
	time64_t base;

	mutex_lock(&priv->lock);
	base = priv->base;
	mutex_unlock(&priv->lock);

	return sysfs_emit(buf, "%lld\n", (long long)base);
}
static DEVICE_ATTR_RO(base_epoch);

static ssize_t drift_ppm_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct rtc_sim_dev *priv = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", priv->drift_ppm);
}

/*
 * 写 drift_ppm 时只允许 [0, RTC_SIM_MAX_DRIFT_PPM]。
 * 这是演示"设备属性 + 输入校验"的常见写法：kstrtou32() 负责解析字符串，
 * 越界返回 -EINVAL，用户态能直接看到 write() 失败。
 */
static ssize_t drift_ppm_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct rtc_sim_dev *priv = dev_get_drvdata(dev);
	u32 val;
	int ret;

	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;

	if (val > RTC_SIM_MAX_DRIFT_PPM)
		return -EINVAL;

	mutex_lock(&priv->lock);
	priv->drift_ppm = val;
	mutex_unlock(&priv->lock);

	return count;
}
static DEVICE_ATTR_RW(drift_ppm);

static struct attribute *rtc_sim_attrs[] = {
	&dev_attr_base_epoch.attr,
	&dev_attr_drift_ppm.attr,
	NULL,
};
ATTRIBUTE_GROUPS(rtc_sim);

/* ------------------------------------------------------------------------- */
/* probe / remove                                                             */
/* ------------------------------------------------------------------------- */

static int rtc_sim_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rtc_sim_dev *priv;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	mutex_init(&priv->lock);

	/* 时间基准：模块参数优先，否则用系统当前时间 */
	if (start_epoch)
		priv->base = (time64_t)start_epoch;
	else
		priv->base = ktime_get_real_seconds();
	priv->base_kt = ktime_get();
	priv->drift_ppm = RTC_SIM_DEFAULT_DRIFT_PPM;

	/* 闹钟 hrtimer：CLOCK_MONOTONIC + 相对时间，和我们算流逝的时钟源一致 */
	hrtimer_init(&priv->alarm_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	priv->alarm_timer.function = rtc_sim_alarm_fn;

	/*
	 * 先把私有数据挂到 platform 设备上，再注册 RTC。
	 * 原因：__devm_rtc_register_device() 内部会调用 .read_alarm 回调，
	 * 而回调要靠 dev_get_drvdata(dev) 取私有数据——顺序反了会拿到 NULL。
	 */
	platform_set_drvdata(pdev, priv);

	/* 分配 rtc_device：核心在这里分配 id（rtcN 的 N）、建 dev、挂 class */
	priv->rtc = devm_rtc_allocate_device(dev);
	if (IS_ERR(priv->rtc))
		return PTR_ERR(priv->rtc);

	priv->rtc->ops = &rtc_sim_ops;
	/* 合法时间范围：用户态设 1999 年会被核心挡在 set_time 之前 */
	priv->rtc->range_min = RTC_TIMESTAMP_BEGIN_2000;
	priv->rtc->range_max = RTC_TIMESTAMP_END_2099;

	/*
	 * 注册：核心在这一步里完成
	 *   rtc_dev_prepare()  → cdev_init(&rtc->char_dev, &rtc_dev_fops)
	 *   cdev_device_add()  → /dev/rtcN 出现
	 *   rtc_proc_add_device() → /proc/driver/rtc
	 *   devm 注册卸载动作
	 * 我们一行 cdev 代码都不用写。
	 */
	ret = devm_rtc_register_device(priv->rtc);
	if (ret) {
		dev_err(dev, "failed to register rtc device: %d\n", ret);
		return ret;
	}

	/*
	 * 额外的调试属性，失败不致命，只打警告。
	 * 注意这里用 ATTRIBUTE_GROUPS() 生成的数组 rtc_sim_groups，
	 * 而不是单个 group 指针——宏展开出来的是 struct attribute_group *[]。
	 */
	ret = devm_device_add_groups(dev, rtc_sim_groups);
	if (ret)
		dev_warn(dev, "failed to add sysfs attributes: %d\n", ret);

	dev_info(dev, "registered as %s, base=%lld, drift=%u ppm\n",
		 dev_name(&priv->rtc->dev), (long long)priv->base,
		 priv->drift_ppm);

	return 0;
}

static int rtc_sim_remove(struct platform_device *pdev)
{
	struct rtc_sim_dev *priv = platform_get_drvdata(pdev);

	/*
	 * 只停本驱动自己的定时器。
	 * rtc_device 本身是 devm 分配的，模块卸载时核心会自动
	 * cdev_device_del() + put_device()，这里不需要手动注销。
	 */
	hrtimer_cancel(&priv->alarm_timer);
	mutex_destroy(&priv->lock);

	dev_info(&pdev->dev, "removed\n");
	return 0;
}

/* ------------------------------------------------------------------------- */
/* 驱动注册                                                                   */
/* ------------------------------------------------------------------------- */

static const struct of_device_id rtc_sim_of_match[] = {
	{ .compatible = "work,rtc-sim" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, rtc_sim_of_match);

static struct platform_driver rtc_sim_driver = {
	.probe		= rtc_sim_probe,
	.remove		= rtc_sim_remove,
	.driver		= {
		.name		= RTC_SIM_DRIVER_NAME,
		.of_match_table	= rtc_sim_of_match,
	},
};
module_platform_driver(rtc_sim_driver);

MODULE_AUTHOR("fxy <3332823540@qq.com>");
MODULE_DESCRIPTION("Virtual RTC driver (RTC subsystem practice for Taishan Pi RK3566)");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" RTC_SIM_DRIVER_NAME);
