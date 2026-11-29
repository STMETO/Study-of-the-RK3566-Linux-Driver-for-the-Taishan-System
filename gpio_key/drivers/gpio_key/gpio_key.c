// SPDX-License-Identifier: GPL-2.0
/*
 * gpio_key.c - GPIO 中断 + input 子系统：最简单的"按键"驱动
 *
 * ============================================================================
 * 这个工程学什么
 * ============================================================================
 * 前四个工程（led8 / at24c02 / w25q64 / pwm_servo）覆盖的都是"寄存器/总线读写
 * + 自己注册字符设备"。它们有一个共同点：**事件由用户主动发起**——用户 read、
 * write、ioctl，驱动才动。真机上的大多数设备不是这样工作的：按键按下、网卡收包、
 * 传感器超过阈值，都是**硬件自己"推"事件给内核**。这条链路就是：
 *
 *     硬件电平变化  ->  GPIO 控制器产生中断  ->  request_irq 注册的处理函数
 *                   ->  input 子系统 input_report_key
 *                   ->  evdev 把事件放进 /dev/input/eventX 的队列
 *                   ->  用户态 read() 拿到 struct input_event
 *
 * 本驱动把这个链条完整走一遍：不注册任何 /dev 节点，对外接口就是 input 子系统
 * 自动创建的 evdev 节点（/dev/input/eventX）。这也是"驱动不要自己造 ABI"的
 * 典型例子——按键就该用 input 子系统。
 *
 * ============================================================================
 * 硬件连接（为什么用一根杜邦线）
 * ============================================================================
 * 泰山派板载的三个键都不能用：
 *   - 电源键：RK809 PMIC 的 pwrkey，已被 rk8xx-pwrkey.c 占用，按下会关机；
 *   - 复位键：硬复位电路直接拉 SoC 的 RESET 脚，根本不进内核；
 *   - recovery 键：不是 GPIO，是 saradc 通道 0 上的 ADC 按键（adc-keys 轮询驱动），
 *     没有中断，学不到 request_irq。
 *
 * 所以用 GPIO3_A1 自制按键：
 *   - 设备树 overlay 里用 pinctrl 把 GPIO3_A1 复用成 GPIO 并打开内部上拉
 *     （rockchip,pins = <3 RK_PA1 RK_FUNC_GPIO &pcfg_pull_up>）；
 *   - 注意：GPIO 子系统本身没有"拉电阻"概念，GPIOD_IN / GPIO_ACTIVE_LOW 只表达
 *     方向和有效电平；pull 属于 pinctrl 的 pinconf，不写 pinctrl-0 就没人设置它，
 *     引脚会保持复位默认值（多数是不拉/下拉），所以上下拉必须在设备树里配好；
 *   - 杜邦线一头插 GPIO3_A1、一头碰 GND = 按下（低电平）；
 *   - 松开后内部上拉回到高电平 = 释放。
 *
 * 想做"自动按键"（无人值守连击、消抖测试）时：
 *   把 pwm14（GPIO3_C4，板级 dts 里 status 是 okay）用 sysfs 输出方波，
 *   杜邦线接 GPIO3_C4 -> GPIO3_A1，就成了一个不需要人手的"电子按键"。
 *   板上命令举例：
 *     echo 0 > /sys/class/pwm/pwmchipX/export        # 找到 pwm14 对应的 chip
 *     echo 10000000 > .../period                     # 周期 10ms = 100Hz
 *     echo 5000000  > .../duty_cycle                 # 50% 占空比
 *     echo 1 > .../enable
 *   驱动会按"每 10ms 一次按下 + 一次释放"收到中断；把消抖 debounce-ms 设成
 *   大于 10 就能看到这些边沿被当成抖动丢掉——正好验证消抖逻辑。
 *
 * ============================================================================
 * 和前几个工程的结构差异
 * ============================================================================
 *   - 不用 cdev / class_create / device_create：设备节点由 input 子系统创建；
 *   - 不用 devm_pwm_get / i2c / spi：这次的外设就是一根 GPIO；
 *   - 用 devm_* 版本管理资源：input 设备、GPIO、中断、sysfs 组都是 devm 托管的，
 *     remove 里几乎不用手动清理（对比 led8 里的显式 goto 逆序回滚）。
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/input.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/device.h>

#include "gpio_key_uapi.h"

/* ==========================================================================
 * 一、设备私有数据
 * ========================================================================== */

/**
 * struct gpio_key_dev - 一个按键的全部状态
 * @dev:          platform 设备指针（dev_err / dev_info 用）
 * @key_gpio:     GPIO 描述符，由 devm_gpiod_get() 申请
 * @irq:          key_gpio 对应的 Linux 中断号（gpiod_to_irq 转换而来）
 * @keycode:      上报给 input 的键码（DT 里 linux,code 可配，默认 KEY_ENTER）
 * @input:        input 设备，evdev 节点由它派生
 * @lock:         保护下面所有统计字段。IRQ 线程、sysfs、定时器都会碰，
 *                线程化中断和 sysfs 都是进程上下文，所以用 mutex 而不是 spinlock
 * @pressed:      当前按键逻辑状态：true = 按下（低电平）
 * @debounce_ms:  消抖窗口，毫秒
 * @last_edge_ns: 上一次"被接受"的边沿时刻（ktime，纳秒）
 * @last_press_ns:上一次按下时刻，用来算两次按下的间隔
 * @press_count:  累计按下次数
 * @release_count:累计释放次数
 * @glitch_count: 被消抖丢掉的边沿次数（抖动/毛刺）
 * @last_interval_ms: 最近两次按下的间隔（毫秒）
 * @sim_work:     simulate_ms > 0 时用的定时器工作，模拟按键
 * @sim_pressed:  模拟按键的下一拍电平
 */
struct gpio_key_dev {
	struct device *dev;
	struct gpio_desc *key_gpio;
	int irq;
	unsigned int keycode;
	struct input_dev *input;

	struct mutex lock;

	bool pressed;
	u32 debounce_ms;
	u64 last_edge_ns;
	u64 last_press_ns;
	u32 press_count;
	u32 release_count;
	u32 glitch_count;
	u32 last_interval_ms;

	struct delayed_work sim_work;
	bool sim_pressed;
};

/* 模块参数：无接线自测用。
 * insmod gpio_key.ko simulate_ms=500  ->  每 500ms 翻转一次"按键"，500ms 按下、
 * 500ms 释放，相当于 1Hz 的自动连击。默认 0 = 关闭。 */
static unsigned int simulate_ms;
module_param(simulate_ms, uint, 0644);
MODULE_PARM_DESC(simulate_ms,
		 "无接线自测：每隔多少毫秒翻转一次模拟按键电平，0=关闭（默认 0）");

/* ==========================================================================
 * 二、事件上报：所有"按键变了"的来源最后都汇到这里
 * ========================================================================== */

/**
 * gpio_key_emit_locked - 把一次状态变化上报给 input 子系统
 * @priv:    设备
 * @pressed: true=按下，false=释放
 *
 * 调用者必须已经持有 priv->lock。
 *
 * input_report_key() 只是填一个事件到 input 设备的缓冲里，
 * input_sync() 才会把"这一批事件"作为一个完整的包提交给 evdev。
 * 用户态 read() 一次能拿到一包（多个 struct input_event，最后是 EV_SYN）。
 */
static void gpio_key_emit_locked(struct gpio_key_dev *priv, bool pressed)
{
	u64 now = ktime_get_ns();

	if (pressed) {
		priv->press_count++;
		/* 第一次按下没有"上一次"，不算间隔 */
		if (priv->last_press_ns)
			priv->last_interval_ms =
				(u32)div_u64(now - priv->last_press_ns,
					     NSEC_PER_MSEC);
		priv->last_press_ns = now;
	} else {
		priv->release_count++;
	}

	/* value: 1=按下，0=释放，2=自动重复（本驱动不产生 2） */
	input_report_key(priv->input, priv->keycode, pressed ? 1 : 0);
	input_sync(priv->input);

	dev_dbg(priv->dev, "%s：按下=%u 累计(按=%u 松=%u 抖动=%u)\n",
		__func__, pressed, priv->press_count, priv->release_count,
		priv->glitch_count);
}

/* ==========================================================================
 * 三、中断处理
 * ========================================================================== */

/**
 * gpio_key_irq_thread - 线程化中断的下半部
 * @irq:  中断号（不用）
 * @data: probe 里传进来的 struct gpio_key_dev
 *
 * 为什么用"线程化中断"（threaded IRQ）？
 *   1. GPIO 中断控制器（gpio@fe760000）是 oneshot 类型的，注册时必须带
 *      IRQF_ONESHOT，否则 request_threaded_irq() 直接返回 -EINVAL；
 *   2. 我们在处理函数里要 mutex_lock()、要调用可能睡眠的
 *      gpiod_get_value_cansleep()，这些在硬中断上下文里是非法的；
 *   3. 把"真正干活"的部分放到内核线程里，硬中断只负责把线程唤醒，
 *      延迟大一点点，但代码可以像普通函数一样写。
 *
 * 传入 primary handler = NULL，表示"上半部什么都不做，直接唤醒线程"。
 *
 * 消抖策略（软件消抖）：
 *   - 两个边沿（按下、松开）都会进中断（IRQF_TRIGGER_FALLING|RISING）；
 *   - 每个边沿到来时先看距离"上次被接受的边沿"是否小于 debounce_ms；
 *   - 小于就认为是抖动，glitch_count++，直接丢弃；
 *   - 否则读一次当前电平，如果和记录的状态相同（边沿是假的），也丢弃；
 *   - 只有电平真的变了才上报。
 */
static irqreturn_t gpio_key_irq_thread(int irq, void *data)
{
	struct gpio_key_dev *priv = data;
	u64 now;
	u64 debounce_ns;
	bool pressed;

	/* 读当前电平。GPIOD_ACTIVE_LOW 的语义：
	 *   gpiod_get_value() 返回的是"逻辑值"，已经按 active-low 翻转过了，
	 *   所以按下（物理低电平）时返回 1，松开时返回 0。 */
	pressed = gpiod_get_value_cansleep(priv->key_gpio) ? true : false;

	now = ktime_get_ns();

	mutex_lock(&priv->lock);

	debounce_ns = (u64)priv->debounce_ms * NSEC_PER_MSEC;
	if (priv->last_edge_ns && debounce_ns &&
	    now - priv->last_edge_ns < debounce_ns) {
		/* 窗口内的边沿：抖动 */
		priv->glitch_count++;
		mutex_unlock(&priv->lock);
		dev_dbg(priv->dev, "抖动：距上次边沿 %llu us，小于 %u ms，丢弃\n",
			div_u64(now - priv->last_edge_ns, NSEC_PER_USEC),
			priv->debounce_ms);
		return IRQ_HANDLED;
	}

	priv->last_edge_ns = now;

	if (pressed == priv->pressed) {
		/* 边沿触发了，但电平没变（例如两个边沿挤在一起，线程只来得及跑一次） */
		mutex_unlock(&priv->lock);
		return IRQ_HANDLED;
	}

	priv->pressed = pressed;
	gpio_key_emit_locked(priv, pressed);

	mutex_unlock(&priv->lock);

	return IRQ_HANDLED;
}

/* ==========================================================================
 * 四、无接线自测：用 delayed_work 模拟按键
 * ========================================================================== */

/**
 * gpio_key_sim_work - 定时翻转"按键"电平，走和真中断相同的上报路径
 * @work: delayed_work
 *
 * 为什么用 delayed_work 而不是 hrtimer？
 *   hrtimer 的回调运行在硬中断上下文，不能 mutex_lock、不能调 input_sync
 *   （input_sync 内部会拿 input 设备的 spinlock，理论上可以，但我们这里还要
 *   访问受 mutex 保护的统计字段，混用两种锁很容易写错）。
 *   workqueue 的回调是进程上下文，可以随便睡眠，代价是毫秒级延迟——对"模拟
 *   按键"完全够用。
 *
 * 它和真按键的唯一区别是：不经过 GPIO 中断，所以 /proc/interrupts 里不会增加；
 * 但 input 事件、evdev 队列、CLI 看到的东西完全一样。
 */
static void gpio_key_sim_work(struct work_struct *work)
{
	struct gpio_key_dev *priv =
		container_of(to_delayed_work(work), struct gpio_key_dev, sim_work);

	mutex_lock(&priv->lock);
	priv->sim_pressed = !priv->sim_pressed;
	priv->pressed = priv->sim_pressed;
	/* 定时器模拟的是"理想按键"，没有抖动，所以不经过消抖判断 */
	gpio_key_emit_locked(priv, priv->pressed);
	mutex_unlock(&priv->lock);

	/* 继续下一拍：按下 simulate_ms 毫秒，再释放 simulate_ms 毫秒 */
	if (simulate_ms)
		schedule_delayed_work(&priv->sim_work,
				      msecs_to_jiffies(simulate_ms));
}

/* ==========================================================================
 * 五、sysfs 调试属性
 * ==========================================================================
 * 路径固定为 /sys/devices/platform/gpio-key/<属性名>。
 * 这些属性不是给应用程序当 ABI 用的（ABI 是 evdev），只是调试/观测用：
 *   cat /sys/devices/platform/gpio-key/press_count
 *   echo 50 > /sys/devices/platform/gpio-key/debounce_ms
 */

static ssize_t press_count_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct gpio_key_dev *priv = dev_get_drvdata(dev);
	u32 val;

	mutex_lock(&priv->lock);
	val = priv->press_count;
	mutex_unlock(&priv->lock);

	return sysfs_emit(buf, "%u\n", val);
}
static DEVICE_ATTR_RO(press_count);

static ssize_t release_count_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct gpio_key_dev *priv = dev_get_drvdata(dev);
	u32 val;

	mutex_lock(&priv->lock);
	val = priv->release_count;
	mutex_unlock(&priv->lock);

	return sysfs_emit(buf, "%u\n", val);
}
static DEVICE_ATTR_RO(release_count);

static ssize_t glitch_count_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct gpio_key_dev *priv = dev_get_drvdata(dev);
	u32 val;

	mutex_lock(&priv->lock);
	val = priv->glitch_count;
	mutex_unlock(&priv->lock);

	return sysfs_emit(buf, "%u\n", val);
}
static DEVICE_ATTR_RO(glitch_count);

static ssize_t last_interval_ms_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct gpio_key_dev *priv = dev_get_drvdata(dev);
	u32 val;

	mutex_lock(&priv->lock);
	val = priv->last_interval_ms;
	mutex_unlock(&priv->lock);

	return sysfs_emit(buf, "%u\n", val);
}
static DEVICE_ATTR_RO(last_interval_ms);

static ssize_t pressed_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct gpio_key_dev *priv = dev_get_drvdata(dev);
	bool val;

	mutex_lock(&priv->lock);
	val = priv->pressed;
	mutex_unlock(&priv->lock);

	return sysfs_emit(buf, "%u\n", val ? 1 : 0);
}
static DEVICE_ATTR_RO(pressed);

static ssize_t debounce_ms_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct gpio_key_dev *priv = dev_get_drvdata(dev);
	u32 val;

	mutex_lock(&priv->lock);
	val = priv->debounce_ms;
	mutex_unlock(&priv->lock);

	return sysfs_emit(buf, "%u\n", val);
}

/*
 * debounce_ms_store - 运行时改消抖窗口
 *
 * 允许 0（不消抖）到 GPIO_KEY_MAX_DEBOUNCE_MS（1 秒）。0 只建议在
 * 用 pwm 方波当信号源、想观察"不消抖会怎样"时用。
 */
static ssize_t debounce_ms_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct gpio_key_dev *priv = dev_get_drvdata(dev);
	u32 val;
	int ret;

	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;

	if (val > GPIO_KEY_MAX_DEBOUNCE_MS)
		val = GPIO_KEY_MAX_DEBOUNCE_MS;

	mutex_lock(&priv->lock);
	priv->debounce_ms = val;
	/* 改窗口后把"上一个边沿"清掉，否则新窗口可能立刻误判一次 */
	priv->last_edge_ns = 0;
	mutex_unlock(&priv->lock);

	return count;
}
static DEVICE_ATTR_RW(debounce_ms);

static struct attribute *gpio_key_attrs[] = {
	&dev_attr_pressed.attr,
	&dev_attr_press_count.attr,
	&dev_attr_release_count.attr,
	&dev_attr_glitch_count.attr,
	&dev_attr_last_interval_ms.attr,
	&dev_attr_debounce_ms.attr,
	NULL,
};
ATTRIBUTE_GROUPS(gpio_key);

/* ==========================================================================
 * 六、probe / remove
 * ========================================================================== */

static int gpio_key_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct gpio_key_dev *priv;
	u32 val;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	mutex_init(&priv->lock);
	INIT_DELAYED_WORK(&priv->sim_work, gpio_key_sim_work);

	/* --- 1. 从设备树读参数（都有默认值，没写也能跑） --- */
	priv->debounce_ms = GPIO_KEY_DEFAULT_DEBOUNCE_MS;
	if (!device_property_read_u32(dev, "debounce-ms", &val)) {
		if (val > GPIO_KEY_MAX_DEBOUNCE_MS) {
			dev_warn(dev, "debounce-ms=%u 超过上限，按 %u 处理\n",
				 val, GPIO_KEY_MAX_DEBOUNCE_MS);
			val = GPIO_KEY_MAX_DEBOUNCE_MS;
		}
		priv->debounce_ms = val;
	}

	priv->keycode = KEY_ENTER;
	if (!device_property_read_u32(dev, "linux,code", &val))
		priv->keycode = val;

	/* --- 2. 申请 GPIO ---
	 * devm_gpiod_get(dev, "key", GPIOD_IN) 会去找设备树里的 "key-gpios"，
	 * 并把引脚配置成输入。返回值是 struct gpio_desc *，不是裸的 gpio 编号：
	 * 以后要换成 I2C 扩展 GPIO（pca953x）时，只要设备树里的 key-gpios
	 * 指向那个控制器，这份代码一个字都不用改。
	 */
	priv->key_gpio = devm_gpiod_get(dev, "key", GPIOD_IN);
	if (IS_ERR(priv->key_gpio))
		return dev_err_probe(dev, PTR_ERR(priv->key_gpio),
				     "拿不到 key-gpios（检查设备树里的 key-gpios 属性）\n");

	/* --- 3. 把 GPIO 变成中断号 ---
	 * gpiod_to_irq() 查的是 GPIO 控制器有没有把自己注册成中断控制器
	 * （gpio@fe760000 节点里有 interrupt-controller 属性）。
	 * 成功返回的值可以直接传给 request_irq / request_threaded_irq。
	 */
	priv->irq = gpiod_to_irq(priv->key_gpio);
	if (priv->irq < 0) {
		ret = priv->irq;
		dev_err(dev, "gpiod_to_irq 失败: %d（这个 GPIO 控制器不支持中断？）\n",
			ret);
		return ret;
	}

	/* --- 4. 创建 input 设备 ---
	 * devm_input_allocate_device() 分配的 input 设备会在驱动卸载时自动
	 * 注销并释放（devm 托管），所以 remove 里不用 input_unregister_device()。
	 */
	priv->input = devm_input_allocate_device(dev);
	if (!priv->input) {
		dev_err(dev, "devm_input_allocate_device 失败\n");
		return -ENOMEM;
	}

	/* name 就是 /proc/bus/input/devices 里看到的 N: Name="gpio-key"，
	 * CLI 用它来在 /dev/input/event* 里认出我们的设备。 */
	priv->input->name = GPIO_KEY_NAME;
	priv->input->phys = "gpio-key/input0";
	priv->input->id.bustype = BUS_HOST;
	priv->input->id.vendor = 0x0001;
	priv->input->id.product = 0x0001;
	priv->input->id.version = 0x0100;

	/* 告诉 input 子系统：这个设备只产生"按键"类事件，键码是 keycode。
	 * 不调这一句的话，evdev 会认为设备没有能力，用户态打不开或收不到事件。 */
	input_set_capability(priv->input, EV_KEY, priv->keycode);

	ret = input_register_device(priv->input);
	if (ret) {
		dev_err(dev, "input_register_device 失败: %d\n", ret);
		return ret;
	}

	/* 记录上电时按键的初始状态（有人按住开机的话，状态要一致） */
	priv->pressed = gpiod_get_value_cansleep(priv->key_gpio) ? true : false;
	if (priv->pressed)
		dev_info(dev, "探测时按键已处于按下状态\n");

	/* --- 5. 注册线程化中断 ---
	 * 必须在 input 设备注册之后再 request_irq，否则中断立刻来时
	 * input_report_key 会往一个还没注册的设备里写。
	 *
	 * 两个边沿都触发：FALLING（按下）+ RISING（松开）。
	 * RK3566 的 GPIO 是 V2 类型，硬件支持"双边沿"（int_bothedge 寄存器），
	 * 所以内核能真的把两种边沿都报上来，不需要软件轮询。
	 */
	ret = devm_request_threaded_irq(dev, priv->irq,
					NULL,			/* 上半部：不做 */
					gpio_key_irq_thread,	/* 下半部：干活 */
					IRQF_TRIGGER_FALLING |
						IRQF_TRIGGER_RISING |
						IRQF_ONESHOT,
					GPIO_KEY_NAME, priv);
	if (ret) {
		dev_err(dev, "request_threaded_irq 失败: %d（GPIO 中断被占用？）\n",
			ret);
		return ret;
	}

	platform_set_drvdata(pdev, priv);

	/* sysfs 调试属性也是 devm 托管：卸载时自动删除 */
	ret = devm_device_add_groups(dev, gpio_key_groups);
	if (ret) {
		dev_err(dev, "创建 sysfs 属性失败: %d\n", ret);
		return ret;
	}

	/* --- 6. 可选：无接线自测 --- */
	if (simulate_ms > 0) {
		dev_info(dev, "simulate_ms=%u：将用定时器模拟按键（不会产生真实中断）\n",
			 simulate_ms);
		schedule_delayed_work(&priv->sim_work,
				      msecs_to_jiffies(simulate_ms));
	}

	dev_info(dev,
		 "按键就绪：irq=%d keycode=%u(%s) 消抖=%ums，input 设备名 \"%s\"\n",
		 priv->irq, priv->keycode,
		 priv->keycode == KEY_ENTER ? "KEY_ENTER" : "custom",
		 priv->debounce_ms, GPIO_KEY_NAME);

	return 0;
}

/*
 * gpio_key_remove - 卸载
 *
 * 和 led8 里"逐个 goto 回滚"不同，这里的资源全是 devm 托管的：
 *   - key_gpio / irq / input / sysfs 组都会在 remove 返回后由 devres 自动释放；
 *   - 唯一需要手动停的是 delayed_work，因为它不是 devm 资源，而且必须
 *     "等它真的停下来"再返回，否则会踩到已经释放的内存。
 */
static int gpio_key_remove(struct platform_device *pdev)
{
	struct gpio_key_dev *priv = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&priv->sim_work);

	dev_info(&pdev->dev, "卸载：累计按下=%u 释放=%u 抖动=%u\n",
		 priv->press_count, priv->release_count, priv->glitch_count);

	return 0;
}

/* ==========================================================================
 * 七、驱动注册
 * ========================================================================== */

static const struct of_device_id gpio_key_of_match[] = {
	{ .compatible = "work,gpio-key" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, gpio_key_of_match);

static struct platform_driver gpio_key_driver = {
	.probe	= gpio_key_probe,
	.remove	= gpio_key_remove,
	.driver	= {
		.name		= "gpio-key",
		.of_match_table	= gpio_key_of_match,
	},
};

/*
 * module_platform_driver() 展开后大致等于：
 *
 *   static int __init gpio_key_driver_init(void) {
 *           return platform_driver_register(&gpio_key_driver);
 *   }
 *   static void __exit gpio_key_driver_exit(void) {
 *           platform_driver_unregister(&gpio_key_driver);
 *   }
 *   module_init(gpio_key_driver_init);
 *   module_exit(gpio_key_driver_exit);
 *
 * 前几个工程里之所以手写 module_init / module_exit，是因为除了注册驱动还要
 * class_create（led8 / at24c02 / w25q64 / pwm_servo）。这个工程没有字符设备，
 * 注册动作只有一步，用宏更简洁。
 */
module_platform_driver(gpio_key_driver);

MODULE_AUTHOR("fxy <3332823540@qq.com>");
MODULE_DESCRIPTION("GPIO 中断 + input 子系统示例：泰山派 GPIO3_A1 按键驱动");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:gpio-key");
