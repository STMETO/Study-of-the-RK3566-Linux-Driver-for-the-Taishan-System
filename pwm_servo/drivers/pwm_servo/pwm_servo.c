// SPDX-License-Identifier: GPL-2.0
/*
 * pwm_servo.c - SG90 舵机 PWM 驱动（platform 驱动 + pwm 子系统 + 裸 cdev）
 *
 * 这个工程和前面四个（gpio3a1 / led8 / at24c02 / w25q64）的区别：
 *
 *   gpio3a1   ：miscdevice，直接操作 GPIO
 *   led8      ：platform + 裸 cdev，操作"内存里模拟的寄存器"
 *   at24c02   ：i2c_driver  + 裸 cdev，通过 i2c_smbus_* 访问芯片
 *   w25q64    ：spi_driver  + 裸 cdev，自己拼 spi_message 访问芯片
 *   pwm_servo ：platform + 裸 cdev，但不直接操作寄存器，而是作为"消费者"调用内核 pwm 子系统的 API
 *
 * 为什么要这样做：
 *   PWM 是有"标准子系统"的设备。SoC 里的 PWM 控制器（pwm@fe6f0000 等）
 *   已经被 rockchip 自己的 pwm 驱动接管了，它会注册成 pwm_chip，
 *   设备树里用 `pwms = <&pwm8 0 20000000 0>` 引用。
 *   我们的驱动不需要（也不应该）去碰寄存器，只要：
 *       pwm_get()    取得某个 PWM 通道
 *       pwm_config() 设置"高电平时间 + 周期"
 *       pwm_enable() 开始输出
 *   这三步，就完成了对舵机的控制。
 *
 *   这也是内核里绝大多数"使用 PWM 的外设"的写法（背光、风扇、蜂鸣器、舵机、电机），学一次能吃很久。
 *
 * 硬件：SG90 舵机（9g 舵机）
 *   - 信号线接 PWM 输出脚（默认 pwm8 → GPIO3_B1）
 *   - 电源 5V（建议外接电源，舵机堵转电流可到 700mA 以上，不要从板子取电）
 *   - 地必须和板子共地
 *   - 控制协议：50Hz（周期 20ms），脉宽 0.5ms ~ 2.5ms 对应 0 ~ 180 度
 *
 * 关于"频率"参数：
 *   SG90 只认 40~60Hz，正常使用必须保持 50Hz。
 *   驱动里仍然开放了 1Hz ~ 100kHz 的频率设置，是为了配合示波器观察波形、
 *   学习 PWM 周期和占空比的关系。接舵机时请只用 50Hz，否则舵机会抖动或不转。
 */

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pwm.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "pwm_servo_uapi.h"

#define DEVICE_NAME PWM_SERVO_DEVICE_NAME

/* SG90 的默认脉宽范围：0 度 0.5ms，180 度 2.5ms */
#define PWM_SERVO_DEFAULT_MIN_PULSE_NS 500000u
#define PWM_SERVO_DEFAULT_MAX_PULSE_NS 2500000u
#define PWM_SERVO_DEFAULT_FREQ_HZ 50u

/*
 * 每个 /dev/pwm_servo 实例对应一个结构体。
 *
 * 注意这里没有寄存器基地址：真正的寄存器操作在 pwm 子系统里面，
 * 我们只持有 struct pwm_device *（一个"句柄"）。
 */
struct pwm_servo_dev {
	struct pwm_device *pwm; /* pwm 子系统句柄（pwm_get 的返回值） */
	struct cdev cdev;       /* 字符设备 */
	struct device *dev;     /* device_create 创建出来的设备节点 */
	dev_t devt;             /* 设备号 */
	struct mutex lock;      /* 保护下面这些状态字段 */

	u32 freq_hz;      /* 当前频率 */
	u32 period_ns;    /* 当前周期（ns），= 1e9 / freq_hz */
	u32 duty_ns;      /* 当前高电平时间（ns） */
	u32 min_pulse_ns; /* 0 度对应脉宽 */
	u32 max_pulse_ns; /* 180 度对应脉宽 */
	bool enabled;     /* 当前是否正在输出 */
};

/* 设备类，/sys/class/pwm_servo/ 就是它 */
static struct class *pwm_servo_class;

/* ---------------------------------------------------------------------------
 * 内部小工具
 * ------------------------------------------------------------------------- */

/*
 * 把"高电平时间"限制在 [0, period_ns - 1] 之间。
 *
 * 为什么要减 1：pwm_config(duty, period) 里如果 duty >= period，
 * 等价于"一直高电平"，有些 PWM 控制器会拒绝这种参数（-EINVAL），
 * 所以统一钳到 period_ns - 1。
 */
static u32 pwm_servo_clamp_duty(u32 duty_ns, u32 period_ns)
{
	if (period_ns == 0)
		return 0;
	if (duty_ns >= period_ns)
		return period_ns - 1;
	return duty_ns;
}

/*
 * 真正把当前状态写进硬件。
 *
 * 顺序很重要：
 *   1. 先 pwm_config()：设置周期和高电平时间（此时输出状态保持不变）
 *   2. 再根据 enabled 打开或关闭输出
 *
 * 调用者必须已经持有 priv->lock。
 */
static int pwm_servo_apply_locked(struct pwm_servo_dev *priv)
{
	int ret;

	priv->duty_ns = pwm_servo_clamp_duty(priv->duty_ns, priv->period_ns);

	ret = pwm_config(priv->pwm, priv->duty_ns, priv->period_ns);
	if (ret) {
		dev_err(priv->dev, "pwm_config(%u, %u) 失败: %d\n",
			priv->duty_ns, priv->period_ns, ret);
		return ret;
	}

	if (priv->enabled)
		pwm_enable(priv->pwm);
	else
		pwm_disable(priv->pwm);

	return 0;
}

/*
 * 设置PWM频率。
 *
 * 核心设计思路：修改频率时保持占空比百分比不变，而不是保持高电平绝对时间不变。
 * 举例：
 *   原状态：50Hz，周期20000000ns，duty=1500000ns → 占空比 = 1500000 / 20000000 = 7.5%
 *   修改为100Hz：新周期10000000ns，按比例缩放duty → duty=750000ns，仍然是7.5%
 *   如果不做缩放、硬保持duty=1500000ns，占空比会变成15%，不符合示波器调试直觉。
 *
 * 适用场景：这个逻辑是给通用PWM调试用（示波器观察、蜂鸣器等）；
 * 【注意】SG90舵机不能随便改频率，必须固定50Hz，舵机只关心0.5~2.5ms的绝对脉宽，
 * 舵机场景下这个“保持占空比”的缩放逻辑反而不是舵机协议要求的，只是驱动通用PWM能力。
 *
 * 调用约定：调用者必须提前持有 priv->lock 互斥锁，防止并发修改状态。
 */
static void pwm_servo_set_freq_locked(struct pwm_servo_dev *priv, u32 freq_hz)
{
	u64 new_period_ns;   // 新频率对应的周期，单位ns，64位防止溢出
	u64 new_duty_ns;     // 缩放后新的高电平时间，单位ns
	u32 old_period_ns = priv->period_ns; // 修改前旧周期，单位ns

	// 第一步：钳位频率，限制在驱动允许的最小、最大频率之间，防止非法值
	freq_hz = clamp_t(u32, freq_hz, PWM_SERVO_FREQ_MIN_HZ,PWM_SERVO_FREQ_MAX_HZ);

	// 由频率换算成新周期：period(ns) = 1e9 / freq(HZ)，四舍五入
	new_period_ns = DIV_ROUND_CLOSEST_ULL(NSEC_PER_SEC, freq_hz);

	// 分支：判断是否是第一次初始化（旧周期为0，还没有有效状态）
	if (old_period_ns == 0) {
		/* 防御分支：理论上正常probe流程不会走到这里
		* 随便给一个默认占空比 5%（period/20），避免duty=0无输出 */
		new_duty_ns = new_period_ns / 20;
	} else {
		/* 核心缩放公式：
		* 占空比 = priv->duty_ns / old_period_ns
		* 新duty = 新周期 × 占空比
		* new_duty_ns = priv->duty_ns * new_period_ns / old_period_ns
		*
		* 全部用u64运算，避免乘法溢出！
		* 如果直接用u32相乘，大数场景乘法会溢出截断，结果错乱。
		*/
		new_duty_ns = (u64)priv->duty_ns * new_period_ns / old_period_ns;
	}

	// 更新私有结构体里的频率、周期成员
	priv->freq_hz = freq_hz;
	priv->period_ns = (u32)new_period_ns;
	// 把新duty钳位：duty不能>=period，防止底层pwm_config报-EINVAL
	priv->duty_ns = pwm_servo_clamp_duty((u32)new_duty_ns, priv->period_ns);
}
 

/*
 * 功能：舵机角度 → 对应的PWM高电平脉宽(ns)，线性映射
 * 映射规则：线性插值
 *    angle = 0°   → 输出 min_pulse_ns （最小脉宽，一般0.5ms）
 *    angle = 180° → 输出 max_pulse_ns （最大脉宽，一般2.5ms）
 *    0~180°之间按直线均匀换算
 *
 * 入参 angle：目标角度，s32有符号，支持负角度输入，函数内部会钳位
 * 返回值：换算后的高电平脉宽，单位ns，直接给 SET_DUTY_NS ioctl 使用
 *
 * 前提约定：
 *  - PWM载波周期固定为20ms（50Hz SG90标准舵机）
 *  - priv->min_pulse_ns / priv->max_pulse_ns 在probe时配置好
 *  - PWM_SERVO_ANGLE_MAX 宏定义为 180
 */
static u32 pwm_servo_angle_to_pulse_ns(struct pwm_servo_dev *priv, s32 angle)
{
	u64 span_ns;      // 脉宽总跨度：最大脉宽 - 最小脉宽
	u64 pulse_ns;     // 最终计算出来的目标脉宽，u64防止乘法溢出

	// 第一步：角度钳位，限制在 [PWM_SERVO_ANGLE_MIN, PWM_SERVO_ANGLE_MAX]
	// 比如 MIN=0，MAX=180；传入-10或者200，都会被限制到0/180，防止越界
	angle = clamp_t(s32, angle, PWM_SERVO_ANGLE_MIN, PWM_SERVO_ANGLE_MAX);

	// 计算脉宽区间跨度
	// 例：min=500000ns(0.5ms), max=2500000ns(2.5ms) → span_ns = 2000000ns
	span_ns = priv->max_pulse_ns - priv->min_pulse_ns;

	/*
	* 线性插值公式：
	* pulse = min_pulse + (max_pulse - min_pulse) * angle / angle_max
	*
	* 示例：angle=90
	* pulse = 500000 + 2000000 * 90 / 180 = 1500000ns (1.5ms，中位)
	*
	* 注意：全部用u64运算
	* span_ns * angle 这一步乘法很容易溢出u32，所以先放到u64变量
	*/
	pulse_ns = priv->min_pulse_ns + span_ns * angle / PWM_SERVO_ANGLE_MAX;

	// 强转u32返回：业务上脉宽范围很小，一定在u32范围内，安全
	return (u32)pulse_ns;
}
 

/* 反过来：把当前脉宽换算成角度，读状态时用 */
static s32 pwm_servo_pulse_ns_to_angle(struct pwm_servo_dev *priv, u32 pulse_ns)
{
	u64 span_ns;
	s32 angle;

	if (priv->max_pulse_ns <= priv->min_pulse_ns)
		return 0;

	span_ns = priv->max_pulse_ns - priv->min_pulse_ns;

	if (pulse_ns <= priv->min_pulse_ns)
		return PWM_SERVO_ANGLE_MIN;
	if (pulse_ns >= priv->max_pulse_ns)
		return PWM_SERVO_ANGLE_MAX;

	// + span_ns / 2`是无符号整数除法的四舍五入补丁
	angle = (s32)(((u64)(pulse_ns - priv->min_pulse_ns) * PWM_SERVO_ANGLE_MAX + span_ns / 2) / span_ns);
	return angle;
}

/* 把当前状态整理成用户态要的结构体 */
static void pwm_servo_fill_info(struct pwm_servo_dev *priv,
				struct pwm_servo_info *info)
{
	memset(info, 0, sizeof(*info));
	info->freq_hz = priv->freq_hz;
	info->period_ns = priv->period_ns;
	info->duty_ns = priv->duty_ns;
	info->min_pulse_ns = priv->min_pulse_ns;
	info->max_pulse_ns = priv->max_pulse_ns;
	info->enabled = priv->enabled ? 1 : 0;
}

/*
 * 解析 write() 里传进来的占空比字符串。
 *
 * 支持这些写法（大小写不敏感）：
 *   "1500us"   微秒
 *   "1.5ms"    毫秒（支持小数）
 *   "1500000ns" 纳秒
 *   "7.5%"     占空比百分比（支持小数，千分比精度）
 *   "90deg"    角度
 *   "1500000"  纯数字按纳秒处理
 *
 * 返回 0 表示解析成功，*duty_ns 是换算好的高电平时间。
 */
static int pwm_servo_parse_duty(struct pwm_servo_dev *priv, const char *str,
				u32 *duty_ns)
{
	unsigned long long value = 0;
	unsigned long long frac = 0;
	unsigned int frac_digits = 0;
	const char *p = str;
	bool has_frac = false;
	u32 period_ns = priv->period_ns;

	while (*p == ' ')
		p++;
	if (!*p)
		return -EINVAL;

	/* 整数部分 */
	while (*p >= '0' && *p <= '9') {
		value = value * 10 + (*p - '0');
		if (value > 1000000000ULL)
			return -EINVAL;
		p++;
	}

	/* 小数部分：只在 %、ms、us 这类需要小数的写法里出现 */
	if (*p == '.') {
		has_frac = true;
		p++;
		while (*p >= '0' && *p <= '9' && frac_digits < 6) {
			frac = frac * 10 + (*p - '0');
			frac_digits++;
			p++;
		}
	}

	while (*p == ' ')
		p++;

	/* 没有后缀：按纳秒处理 */
	if (!*p) {
		*duty_ns = pwm_servo_clamp_duty((u32)value, period_ns);
		return 0;
	}

	if (strncasecmp(p, "ns", 2) == 0) {
		*duty_ns = pwm_servo_clamp_duty((u32)value, period_ns);
		return 0;
	}

	if (strncasecmp(p, "us", 2) == 0) {
		unsigned long long ns = value * 1000ULL;

		if (has_frac)
			ns += frac * 1000ULL / 100u; /* .1us = 100ns */
		*duty_ns = pwm_servo_clamp_duty((u32)ns, period_ns);
		return 0;
	}

	if (strncasecmp(p, "ms", 2) == 0) {
		unsigned long long ns = value * 1000000ULL;

		if (has_frac) {
			unsigned int div = 1;
			unsigned int i;

			for (i = 0; i < frac_digits; i++)
				div *= 10;
			ns += frac * 1000000ULL / div;
		}
		*duty_ns = pwm_servo_clamp_duty((u32)ns, period_ns);
		return 0;
	}

	if (strncasecmp(p, "deg", 3) == 0) {
		*duty_ns = pwm_servo_clamp_duty(
			pwm_servo_angle_to_pulse_ns(priv, (s32)value), period_ns);
		return 0;
	}

	if (*p == '%') {
		/* 百分比：换算成千分比再乘周期 */
		unsigned long long permille = value * 1000ULL;

		if (has_frac) {
			unsigned int div = 1;
			unsigned int i;

			for (i = 0; i < frac_digits; i++)
				div *= 10;
			permille += frac * 1000ULL / div;
		}
		*duty_ns = pwm_servo_clamp_duty(
			(u32)((u64)period_ns * permille / 100000ULL), period_ns);
		return 0;
	}

	return -EINVAL;
}

/* ---------------------------------------------------------------------------
 * 文件操作
 * ------------------------------------------------------------------------- */

/*
 * open：从 inode 反查我们的 priv 结构体。
 *
 * 老套路：cdev_alloc 时把 cdev 嵌在 priv 里，所以
 *   container_of(inode->i_cdev, struct pwm_servo_dev, cdev)
 * 就能拿到 priv。然后把 priv 塞进 file->private_data，
 * 后续 read/write/ioctl 都能直接用。
 */
static int pwm_servo_open(struct inode *inode, struct file *file)
{
	struct pwm_servo_dev *priv =
		container_of(inode->i_cdev, struct pwm_servo_dev, cdev);

	file->private_data = priv;
	return 0;
}

static int pwm_servo_release(struct inode *inode, struct file *file)
{
	(void)inode;
	file->private_data = NULL;
	return 0;
}

/*
 * read：把当前状态以文本形式返回。
 *
 * 用户态可以：
 *   cat /dev/pwm_servo
 * 直接看到频率、周期、脉宽、占空比、角度。
 *
 * 注意 *ppos：这个设备不是"流式"设备，每次都从 0 开始输出同一段文本。
 * 所以第一次读返回完整文本，第二次读（ppos > 0）就返回 0（EOF）。
 */
static ssize_t pwm_servo_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	struct pwm_servo_dev *priv = file->private_data;
	char kbuf[256];
	s32 angle;
	int len;

	if (*ppos > 0)
		return 0;

	mutex_lock(&priv->lock);
	// 将duty传化为角度
	angle = pwm_servo_pulse_ns_to_angle(priv, priv->duty_ns);
	// 格式化字符串，写到缓冲区 kbuf，并且保证不会越界
	len = scnprintf(kbuf, sizeof(kbuf),
			"freq=%uHz period=%uns duty=%uns duty_ratio=%u.%03u%% angle=%ddeg enabled=%d\n",
			priv->freq_hz, priv->period_ns, priv->duty_ns,
			priv->period_ns ? (unsigned int)((u64)priv->duty_ns * 100 /
							 priv->period_ns)
					: 0,
			priv->period_ns
				? (unsigned int)((u64)priv->duty_ns * 100000 /
						 priv->period_ns % 1000)
				: 0,
			angle, priv->enabled ? 1 : 0);
	mutex_unlock(&priv->lock);

	if (count < (size_t)len)
		len = count;

	if (copy_to_user(buf, kbuf, len))
		return -EFAULT;

	*ppos += len;
	return len;
}

/*
 * write：接受一行文本，一次设置"频率 + 占空比"。
 *
 * 格式：  <频率Hz> <占空比>
 * 例子：
 *   echo "50 1500us"     > /dev/pwm_servo
 *   echo "50 7.5%"       > /dev/pwm_servo
 *   echo "50 90deg"      > /dev/pwm_servo
 *   echo "1000 30%"      > /dev/pwm_servo   （示波器观察用）
 *
 * 只有频率时，占空比保持当前的百分比不变。
 */
static ssize_t pwm_servo_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	struct pwm_servo_dev *priv = file->private_data;
	char kbuf[64];
	char *token, *rest;
	unsigned int freq;
	int ret = 0;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;

	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	/* 去掉末尾换行，方便 echo 直接写 */
	//缓冲区里所有 '\n' 换行符替换成 '\0'（字符串结束符）
	strreplace(kbuf, '\n', '\0');

	// 去掉字符串头部和尾部的空白字符
	token = strim(kbuf);
	if (!*token)
		return -EINVAL;

	/* 第一段：频率 */
	// 在字符串 `s` 里，查找第一个等于 `c` 的字符，返回它的指针；找不到返回 NULL
	rest = strchr(token, ' ');
	if (rest) {
		*rest = '\0';
		rest++;
	}

	// 把字符串token按十进制，转成 unsigned int，结果存入freq
	if (kstrtouint(token, 10, &freq))
		return -EINVAL;

	mutex_lock(&priv->lock);
	pwm_servo_set_freq_locked(priv, freq);

	/*
	* 第二段（可选解析：占空比/脉宽）
	* 场景：支持一行输入多个参数，例如：echo freq=50 duty=1500000 > /dev/pwm_servo
	* 前面已经用strchr找到分隔符，rest指向duty=xxx这部分字符串。
	* 这一段是可选分支：只有rest不为NULL，才会解析这一组参数；
	* 如果用户只写freq=50，不带duty，rest为NULL，直接跳过这一段。
	*/
	if (rest) {
		u32 duty_ns;    // 存放解析出来的目标高电平脉宽，单位ns

		// 对剩下的字符串做头尾空白裁剪，容错：去掉前后空格、tab
		rest = strim(rest);
		/*
		* *rest 判断：裁剪之后字符串不是空串
		* 防止这种情况：输入 "freq=50,   " ，逗号后面只有空格，trim完是空字符串
		* 空串就不执行解析，避免传给解析函数造成kstrtouint解析失败
		*/
		if (*rest) {
			// 解析duty参数，支持两种写法：duty=1500000（ns）或者 duty=75permille（千分比占空比）
			ret = pwm_servo_parse_duty(priv, rest, &duty_ns);
			// 解析失败（非法数字、格式不对），释放锁，返回错误码给用户态
			if (ret) {
				mutex_unlock(&priv->lock);
				return ret;
			}
			// 解析成功，更新私有变量里的duty_ns
			priv->duty_ns = duty_ns;
		}
	}

	/*
	* 把当前priv里的频率、duty等参数真正下发到PWM硬件
	* apply_locked内部会调用 pwm_config()，配合 priv->enabled 开关状态
	* 命名带_locked，代表调用前必须已经持有priv->lock，函数内部不自己加锁
	*/
	ret = pwm_servo_apply_locked(priv);
	// 参数全部更新、硬件配置完成，释放互斥锁
	mutex_unlock(&priv->lock);

	// apply失败，返回错误码，用户态write会收到失败
	if (ret)
		return ret;

	// 全部成功，返回本次write收到的字节数count
	// 对于write回调，返回count代表：所有输入字节全部正常消费
	return count;
}


/*
 * ioctl：结构化接口，CLI 主要走这条路。
 */
static long pwm_servo_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	struct pwm_servo_dev *priv = file->private_data;
	void __user *uarg = (void __user *)arg;
	u32 value32;
	s32 value32s;
	int ret = 0;

	/* 先检查魔数，避免把别人驱动的命令误认成自己的 */
	if (_IOC_TYPE(cmd) != PWM_SERVO_IOC_MAGIC)
		return -ENOTTY;

	mutex_lock(&priv->lock);

	switch (cmd) {
	case PWM_SERVO_IOC_GET_INFO: {
		struct pwm_servo_info info;

		pwm_servo_fill_info(priv, &info);
		mutex_unlock(&priv->lock);
		if (copy_to_user(uarg, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}

	case PWM_SERVO_IOC_SET_FREQ:
		if (get_user(value32, (u32 __user *)uarg)) {
			ret = -EFAULT;
			break;
		}
		// 这里了只设置了priv结构体
		pwm_servo_set_freq_locked(priv, value32);
		// 这里才实际写入pwm控制器
		ret = pwm_servo_apply_locked(priv);
		break;

	case PWM_SERVO_IOC_SET_DUTY_NS:	// 直接设置高电平纳秒数（绝对时间）
		if (get_user(value32, (u32 __user *)uarg)) {
			ret = -EFAULT;
			break;
		}
		// 
		priv->duty_ns = pwm_servo_clamp_duty(value32, priv->period_ns);
		ret = pwm_servo_apply_locked(priv);
		break;

	case PWM_SERVO_IOC_SET_DUTY_PERMILLE:	// 设置千分比（‰，千分之几），是相对值
		if (get_user(value32, (u32 __user *)uarg)) {
			ret = -EFAULT;
			break;
		}
		value32 = min_t(u32, value32, 1000);	// 千分比，需要钳位
		priv->duty_ns = pwm_servo_clamp_duty(
			(u32)((u64)priv->period_ns * value32 / 1000),
			priv->period_ns);
		ret = pwm_servo_apply_locked(priv);
		break;

	case PWM_SERVO_IOC_SET_ANGLE:
		if (get_user(value32s, (s32 __user *)uarg)) {
			ret = -EFAULT;
			break;
		}
		// 先将角度换算为duty
		priv->duty_ns = pwm_servo_clamp_duty(
			pwm_servo_angle_to_pulse_ns(priv, value32s),
			priv->period_ns);
		ret = pwm_servo_apply_locked(priv);
		break;

	case PWM_SERVO_IOC_ENABLE:
		priv->enabled = true;
		ret = pwm_servo_apply_locked(priv);
		break;

	case PWM_SERVO_IOC_DISABLE:
		priv->enabled = false;
		pwm_servo_apply_locked(priv);
		break;

	default:
		ret = -ENOTTY;
		break;
	}

	mutex_unlock(&priv->lock);
	return ret;
}

static const struct file_operations pwm_servo_fops = {
	.owner = THIS_MODULE,
	.open = pwm_servo_open,
	.release = pwm_servo_release,
	.read = pwm_servo_read,
	.write = pwm_servo_write,
	.unlocked_ioctl = pwm_servo_ioctl,
	.llseek = no_llseek,
};

/* ---------------------------------------------------------------------------
 * platform 驱动
 * ------------------------------------------------------------------------- */

static int pwm_servo_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct pwm_servo_dev *priv;
	u32 freq_hz = PWM_SERVO_DEFAULT_FREQ_HZ;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	mutex_init(&priv->lock);

	/*
	 * 从设备树读参数，读不到就用 SG90 的默认值：
	 *   min-pulse-ns          0 度脉宽（默认 500000）
	 *   max-pulse-ns          180 度脉宽（默认 2500000）
	 *   default-frequency-hz  初始频率（默认 50）
	 *
	 * 用 device_property_read_u32 而不是 of_property_read_u32，
	 * 这样将来如果改成 ACPI 或软件节点（platform_device_register_simple）
	 * 也能读到属性。
	 */
	priv->min_pulse_ns = PWM_SERVO_DEFAULT_MIN_PULSE_NS;
	priv->max_pulse_ns = PWM_SERVO_DEFAULT_MAX_PULSE_NS;
	device_property_read_u32(dev, "min-pulse-ns", &priv->min_pulse_ns);
	device_property_read_u32(dev, "max-pulse-ns", &priv->max_pulse_ns);
	device_property_read_u32(dev, "default-frequency-hz", &freq_hz);

	if (priv->max_pulse_ns <= priv->min_pulse_ns) {
		dev_err(dev, "max-pulse-ns 必须大于 min-pulse-ns\n");
		return -EINVAL;
	}

	// 把数值钳位（限制）在 [min, max] 区间内，防止越界
	priv->freq_hz = clamp_t(u32, freq_hz, PWM_SERVO_FREQ_MIN_HZ,PWM_SERVO_FREQ_MAX_HZ);
	// 64 位无符号除法，四舍五入取最近整数，不是单纯截断向 0 取整,频率 → 周期(ns)
	priv->period_ns = (u32)DIV_ROUND_CLOSEST_ULL(NSEC_PER_SEC,priv->freq_hz);

	/*
	 * 取得设备树里 pwms 指定的那个 PWM 通道。
	 *
	 *   pwms = <&pwm8 0 20000000 0>;
	 *          ^控制器 ^通道 ^周期ns ^极性
	 *
	 * devm_pwm_get 的第二个参数是"名字"，对应 pwm-names；
	 * 设备树里只写了一个 pwms 时可以传 NULL。
	 * 成功后返回的 struct pwm_device * 就是一个句柄，
	 * 卸载时 devm 会自动 pwm_put()，不用我们手动释放。
	 */
	priv->pwm = devm_pwm_get(dev, NULL);
	if (IS_ERR(priv->pwm)) {
		ret = PTR_ERR(priv->pwm);
		dev_err(dev, "取不到 PWM 通道: %d（检查设备树里的 pwms 属性）\n",
			ret);
		return ret;
	}

	/* 初始位置：0 度和 180 度的中点，也就是舵机的中位 */
	priv->duty_ns = (priv->min_pulse_ns + priv->max_pulse_ns) / 2;
	// duty_ns：高电平持续时间（纳秒）, period_ns：PWM 完整周期（纳秒）
	ret = pwm_config(priv->pwm, priv->duty_ns, priv->period_ns);
	if (ret) {
		dev_err(dev, "pwm_config 失败: %d\n", ret);
		return ret;
	}

	priv->enabled = true;
	pwm_enable(priv->pwm);

	dev_info(dev,
		 "pwm_servo: %u Hz, period %uns, duty %uns（中位），脉宽范围 %u~%uns\n",
		 priv->freq_hz, priv->period_ns, priv->duty_ns,
		 priv->min_pulse_ns, priv->max_pulse_ns);

	/*
	 * 注册字符设备。这一步和 led8 / at24c02 / w25q64 完全一样：
	 *   1. alloc_chrdev_region 拿设备号
	 *   2. cdev_init + cdev_add 把 fops 挂上去
	 *   3. device_create 生成 /dev/pwm_servo
	 * 失败时按相反顺序回滚。
	 */
	ret = alloc_chrdev_region(&priv->devt, 0, 1, DEVICE_NAME);
	if (ret) {
		dev_err(dev, "alloc_chrdev_region 失败: %d\n", ret);
		goto err_pwm_disable;
	}

	cdev_init(&priv->cdev, &pwm_servo_fops);
	priv->cdev.owner = THIS_MODULE;

	ret = cdev_add(&priv->cdev, priv->devt, 1);
	if (ret) {
		dev_err(dev, "cdev_add 失败: %d\n", ret);
		goto err_unregister_region;
	}

	priv->dev = device_create(pwm_servo_class, dev, priv->devt, priv,
				  DEVICE_NAME);
	if (IS_ERR(priv->dev)) {
		ret = PTR_ERR(priv->dev);
		dev_err(dev, "device_create 失败: %d\n", ret);
		goto err_cdev_del;
	}

	platform_set_drvdata(pdev, priv);

	dev_info(dev, "已创建 /dev/%s，class 在 /sys/class/%s/\n", DEVICE_NAME,
		 DEVICE_NAME);
	return 0;

err_cdev_del:
	cdev_del(&priv->cdev);
err_unregister_region:
	unregister_chrdev_region(priv->devt, 1);
err_pwm_disable:
	pwm_disable(priv->pwm);
	mutex_destroy(&priv->lock);
	return ret;
}

static int pwm_servo_remove(struct platform_device *pdev)
{
	struct pwm_servo_dev *priv = platform_get_drvdata(pdev);

	/* 先停输出，再拆字符设备，顺序和 probe 相反 */
	priv->enabled = false;
	pwm_disable(priv->pwm);

	device_destroy(pwm_servo_class, priv->devt);
	cdev_del(&priv->cdev);
	unregister_chrdev_region(priv->devt, 1);

	mutex_destroy(&priv->lock);

	dev_info(&pdev->dev, "pwm_servo 已卸载\n");
	return 0;
}

/*
 * 匹配表：compatible = "work,pwm-servo"
 * 驱动加载后，内核会把设备树里 compatible 匹配的节点变成 platform_device
 * 并调用 probe。
 */
static const struct of_device_id pwm_servo_of_match[] = {
	{ .compatible = "work,pwm-servo" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, pwm_servo_of_match);

static struct platform_driver pwm_servo_driver = {
	.probe = pwm_servo_probe,
	.remove = pwm_servo_remove,
	.driver = {
		.name = DEVICE_NAME,
		.of_match_table = pwm_servo_of_match,
	},
};

static int __init pwm_servo_init(void)
{
	int ret;

	/*
	 * 先建 class，再注册 platform 驱动。
	 * 顺序反过来也能工作，但先建 class 更符合"资源先准备好"的习惯。
	 */
	pwm_servo_class = class_create(THIS_MODULE, DEVICE_NAME);
	if (IS_ERR(pwm_servo_class)) {
		pr_err("pwm_servo: class_create 失败\n");
		return PTR_ERR(pwm_servo_class);
	}

	ret = platform_driver_register(&pwm_servo_driver);
	if (ret) {
		pr_err("pwm_servo: platform_driver_register 失败: %d\n", ret);
		class_destroy(pwm_servo_class);
		return ret;
	}

	pr_info("pwm_servo: 驱动已加载\n");
	return 0;
}

static void __exit pwm_servo_exit(void)
{
	platform_driver_unregister(&pwm_servo_driver);
	class_destroy(pwm_servo_class);
	pr_info("pwm_servo: 驱动已卸载\n");
}

module_init(pwm_servo_init);
module_exit(pwm_servo_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("fxy");
MODULE_DESCRIPTION("SG90 舵机 PWM 驱动（platform + pwm 子系统 + 裸 cdev）");
MODULE_ALIAS("platform:" DEVICE_NAME);
