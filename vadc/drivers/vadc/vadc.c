// SPDX-License-Identifier: GPL-2.0
/*
 * vadc.c - 虚拟 ADC/DAC 的 IIO 驱动示例（泰山派 RK3566 学习工程）
 *
 * 为什么写这个驱动：
 *   前面几个工程把"字符设备 + 总线驱动"走了一遍（platform、I2C、SPI、PWM、
 *   GPIO 中断 + input），但它们都是"自己定义 fops / ioctl"的路子。
 *   传感器、ADC、DAC 这类器件在内核里有专门的框架：**IIO（Industrial I/O）**。
 *   IIO 驱动不自己造 ioctl，而是把通道注册给 IIO 核心，由核心统一生成
 *   sysfs 属性（in_voltage0_raw 之类）和 /dev/iio:deviceN 缓冲字符设备。
 *
 * 这个驱动模拟的是什么器件：
 *   一块 4 通道、12 bit、1.8V 基准的 ADC，外加 1 路 12 bit DAC：
 *     - 4 个 ADC 通道由"波形发生器"产生数据（const/sine/triangle/sawtooth/
 *       square/noise 六种波形，频率可调），所以不接任何硬件也能看到变化的数据；
 *     - 1 个 DAC 通道是可写的（out_voltage0_raw），写进去的值只是存在内存里，
 *       但走的是和真实 DAC 芯片一模一样的 IIO 通路（write_raw 回调）；
 *     - 带一个自带的 hrtimer 触发源 + IIO 缓冲：打开 buffer 后，内核按设定
 *       采样率把 4 个通道的数据 + 时间戳打包成记录流，用户态 read()
 *       /dev/iio:deviceN 就能一帧一帧拿到——这就是真实 ADC 驱动（比如
 *       ADS1115、MCP3008、RK3566 片内 SARADC）在连续采样模式下的数据通路。
 *
 *   换句话说：把 vadc_wave_value() 换成"读寄存器"，把 hrtimer 换成"ADC 的
 *   数据就绪中断"，这个驱动就变成真的 ADC 驱动了。学习时重点看：
 *     1) iio_dev / iio_chan_spec / iio_info 三件套怎么搭；
 *     2) read_raw / write_raw 怎么把"硬件操作"翻译成 IIO 的 val/val2；
 *     3) iio_trigger + iio_triggered_buffer 怎么把采样搬进 /dev/iio:deviceN。
 *
 * 设备树（overlay）：
 *   vadc {
 *           compatible = "work,vadc";
 *           vref-mv = <1800>;
 *           sample-rate-hz = <100>;
 *           waveform = "sine";
 *           wave-freq-mhz = <1000>;
 *   };
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/ktime.h>
#include <linux/hrtimer.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/bitmap.h>
#include <linux/random.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/iio/buffer.h>
#include <linux/iio/trigger.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/iio/triggered_buffer.h>

#include "vadc_uapi.h"

/* ------------------------------------------------------------------------- */
/* 波形发生器的内部状态                                                       */
/* ------------------------------------------------------------------------- */

/* 波形名字表：sysfs 的 waveform 属性用字符串读写，设备树里也写字符串 */
static const char *const vadc_wave_names[] = {
	[VADC_WAVE_CONST]	= "const",
	[VADC_WAVE_SINE]	= "sine",
	[VADC_WAVE_TRIANGLE]	= "triangle",
	[VADC_WAVE_SAWTOOTH]	= "sawtooth",
	[VADC_WAVE_SQUARE]	= "square",
	[VADC_WAVE_NOISE]	= "noise",
};

#define VADC_NUM_WAVES ARRAY_SIZE(vadc_wave_names)

/*
 * 正弦查表：0° ~ 90°，步长 5.625°（16 等分），第 17 项是 90°。
 * 数值 = 2047 * sin(角度)，用整数 LUT 是为了避免内核里做浮点运算
 * （内核态默认不允许用浮点，会破坏 FPU 上下文）。
 * 其他象限用对称性推出来，所以只需要这 17 个数。
 */
static const s16 vadc_sine_lut[17] = {
	0, 201, 399, 594, 783, 965, 1137, 1299,
	1447, 1582, 1702, 1805, 1891, 1959, 2007, 2037, 2047,
};

struct vadc_dev {
	struct mutex lock;		/* 保护下面的可写参数与波形状态 */

	u32 wave;			/* 当前波形（VADC_WAVE_* 之一） */
	u32 wave_freq_mhz;		/* 波形频率，单位毫赫兹（1000 = 1Hz） */
	u32 sample_rate_hz;		/* 缓冲模式采样率 */
	u32 vref_mv;			/* 参考电压，决定 scale */
	u32 phase[VADC_NUM_CHANNELS];	/* 每个通道的相位偏移（0~1023） */
	u32 dac_raw;			/* DAC 通道当前输出值 */

	ktime_t period;			/* 采样周期 = 1 / sample_rate_hz */
	struct hrtimer timer;		/* 缓冲模式的采样定时器 */
	struct iio_trigger *trig;	/* 挂到 INDIO 上的触发源 */
};

/* ------------------------------------------------------------------------- */
/* 波形计算：给定通道，返回 0 ~ 4095 的 raw 值                                */
/* ------------------------------------------------------------------------- */

/* 查表 + 线性插值，x 取 0~256，返回 0~2047 */
static s32 vadc_sine_at(u32 x)
{
	u32 idx, frac;
	s32 v0, v1;

	if (x >= 256)
		return vadc_sine_lut[16];

	idx = x / 16;		/* 0~15 */
	frac = x % 16;		/* 0~15 */

	v0 = vadc_sine_lut[idx];
	v1 = vadc_sine_lut[idx + 1];

	return v0 + (v1 - v0) * (s32)frac / 16;
}

/*
 * 生成某一通道当前的 raw 值。
 *
 * 全部用"当前时间"算出来，所以：
 *   - 单次读 sysfs 时能看到数值随时间变化；
 *   - 缓冲模式下，内核按采样率一帧帧取，天然就是一条连续的波形。
 *
 * pos 是一个 0~1023 的相位（相当于把波形周期 1024 等分），
 * 再按通道加不同的相位偏移，这样 4 个通道的数据不会完全一样。
 */
static s32 vadc_wave_value(struct vadc_dev *priv, unsigned int ch)
{
	/* 波形周期（ns）：周期 = 1 / 频率，频率单位是 mHz，所以是 1e12 / mHz */
	u64 period_ns = div_u64(1000000000000ULL, priv->wave_freq_mhz);
	u64 now = ktime_get_ns();
	u32 pos;
	s32 v;

	if (!period_ns)
		period_ns = 1;

	/* 当前落在周期内的哪个位置，映射到 0~1023 */
	pos = (u32)div_u64((now % period_ns) * 1024ULL, period_ns);
	if (pos > 1023)
		pos = 1023;

	/* 叠加通道相位：0、256、512、768（4 个通道均匀错开 90°） */
	pos = (pos + priv->phase[ch]) & 1023;

	switch (priv->wave) {
	case VADC_WAVE_SINE: {
		u32 quad = pos / 256;	/* 0~3 象限 */
		u32 rem = pos % 256;	/* 象限内位置 */

		switch (quad) {
		case 0:
			v = vadc_sine_at(rem);
			break;
		case 1:
			v = vadc_sine_at(256 - rem);
			break;
		case 2:
			v = -vadc_sine_at(rem);
			break;
		default:
			v = -vadc_sine_at(256 - rem);
			break;
		}
		/* 映射到 0~4095，中间值 2048 */
		return clamp(v + 2048, 0, VADC_FULL_SCALE - 1);
	}

	case VADC_WAVE_TRIANGLE:
		/* pos 0~511 上升，512~1023 下降，幅度 0~4095 */
		if (pos < 512)
			v = pos * 8;
		else
			v = (1023 - pos) * 8;
		return clamp(v, 0, VADC_FULL_SCALE - 1);

	case VADC_WAVE_SAWTOOTH:
		return clamp((s32)(pos * 4), 0, VADC_FULL_SCALE - 1);

	case VADC_WAVE_SQUARE:
		return (pos < 512) ? (VADC_FULL_SCALE - 1) : 0;

	case VADC_WAVE_NOISE:
		return get_random_u32() % VADC_FULL_SCALE;

	case VADC_WAVE_CONST:
	default:
		return VADC_FULL_SCALE / 2;
	}
}

/* ------------------------------------------------------------------------- */
/* IIO 通道定义                                                              */
/* ------------------------------------------------------------------------- */

/*
 * 描述一个 ADC 通道。IIO 核心根据这些字段自动生成 sysfs 文件名：
 *   .type = IIO_VOLTAGE, .channel = 0, .indexed = 1
 *     → in_voltage0_raw / in_voltage0_scale
 *
 * .scan_type 决定缓冲里数据怎么排：
 *   sign='u' 无符号、realbits=12 有效位、storagebits=16 存储占 2 字节
 *   （真实 ADC 也常这样：12 位数据放在 16 位寄存器里）
 */
#define VADC_CHAN(_idx) {						\
	.type = IIO_VOLTAGE,						\
	.indexed = 1,							\
	.channel = (_idx),						\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |			\
			      BIT(IIO_CHAN_INFO_SCALE),			\
	.scan_index = (_idx),						\
	.scan_type = {							\
		.sign = 'u',						\
		.realbits = 12,						\
		.storagebits = 16,					\
		.shift = 0,						\
		.endianness = IIO_LE,					\
	},								\
}

static const struct iio_chan_spec vadc_channels[] = {
	VADC_CHAN(0),
	VADC_CHAN(1),
	VADC_CHAN(2),
	VADC_CHAN(3),
	/*
	 * DAC 通道：output = 1 表示"输出通道"，sysfs 名字变成 out_voltage0_raw。
	 * 输出通道不会进 scan 缓冲，所以 scan_index 必须给 -1。
	 * 它和 ADC 通道共用 .type = IIO_VOLTAGE，IIO 靠 output 标志区分方向。
	 */
	{
		.type = IIO_VOLTAGE,
		.output = 1,
		.indexed = 1,
		.channel = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
				      BIT(IIO_CHAN_INFO_SCALE),
		.scan_index = -1,
		.scan_type = {
			.sign = 'u',
			.realbits = 12,
			.storagebits = 16,
			.shift = 0,
			.endianness = IIO_LE,
		},
	},
};

/* ------------------------------------------------------------------------- */
/* read_raw / write_raw：IIO 的"寄存器访问"入口                              */
/* ------------------------------------------------------------------------- */

static int vadc_read_raw(struct iio_dev *indio_dev,
			 struct iio_chan_spec const *chan,
			 int *val, int *val2, long mask)
{
	struct vadc_dev *priv = iio_priv(indio_dev);

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (chan->output) {
			/* DAC：直接回读上次写进去的值 */
			mutex_lock(&priv->lock);
			*val = priv->dac_raw;
			mutex_unlock(&priv->lock);
			return IIO_VAL_INT;
		}

		/* ADC：按当前时间从波形发生器取一个值 */
		mutex_lock(&priv->lock);
		*val = vadc_wave_value(priv, chan->channel);
		mutex_unlock(&priv->lock);
		return IIO_VAL_INT;

	case IIO_CHAN_INFO_SCALE:
		/*
		 * 返回 IIO_VAL_FRACTIONAL：实际倍率 = val / val2。
		 * 1800mV / 4096 = 0.439453125 mV/LSB，
		 * 用户态读 in_voltage0_scale 会看到 0.439453。
		 */
		*val = priv->vref_mv;
		*val2 = VADC_FULL_SCALE;
		return IIO_VAL_FRACTIONAL;

	default:
		return -EINVAL;
	}
}

static int vadc_write_raw(struct iio_dev *indio_dev,
			  struct iio_chan_spec const *chan,
			  int val, int val2, long mask)
{
	struct vadc_dev *priv = iio_priv(indio_dev);

	/* 只有 DAC 输出通道可写，ADC 通道的 raw 是只读的 */
	if (!chan->output || mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;

	if (val < 0 || val >= VADC_FULL_SCALE)
		return -EINVAL;

	mutex_lock(&priv->lock);
	priv->dac_raw = val;
	mutex_unlock(&priv->lock);

	return 0;
}

/* ------------------------------------------------------------------------- */
/* 自定义 sysfs 属性：改波形、改频率、改采样率                                */
/* ------------------------------------------------------------------------- */

static ssize_t vadc_waveform_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct vadc_dev *priv = iio_priv(indio_dev);

	return sysfs_emit(buf, "%s\n", vadc_wave_names[priv->wave]);
}

static ssize_t vadc_waveform_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t len)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct vadc_dev *priv = iio_priv(indio_dev);
	int i;

	for (i = 0; i < VADC_NUM_WAVES; i++) {
		if (!sysfs_streq(buf, vadc_wave_names[i]))
			continue;

		mutex_lock(&priv->lock);
		priv->wave = i;
		mutex_unlock(&priv->lock);
		return len;
	}

	return -EINVAL;
}

static ssize_t vadc_wave_freq_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct vadc_dev *priv = iio_priv(indio_dev);

	return sysfs_emit(buf, "%u\n", priv->wave_freq_mhz);
}

static ssize_t vadc_wave_freq_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t len)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct vadc_dev *priv = iio_priv(indio_dev);
	u32 val;
	int ret;

	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;

	if (val < VADC_MIN_WAVE_FREQ_MHZ || val > VADC_MAX_WAVE_FREQ_MHZ)
		return -ERANGE;

	mutex_lock(&priv->lock);
	priv->wave_freq_mhz = val;
	mutex_unlock(&priv->lock);

	return len;
}

static ssize_t vadc_sample_rate_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct vadc_dev *priv = iio_priv(indio_dev);

	return sysfs_emit(buf, "%u\n", priv->sample_rate_hz);
}

static ssize_t vadc_sample_rate_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t len)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct vadc_dev *priv = iio_priv(indio_dev);
	u32 val;
	int ret;

	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;

	if (val < VADC_MIN_RATE_HZ || val > VADC_MAX_RATE_HZ)
		return -ERANGE;

	mutex_lock(&priv->lock);
	priv->sample_rate_hz = val;
	priv->period = ns_to_ktime(NSEC_PER_SEC / val);

	/* 如果缓冲已经开着，定时器要按新周期重启一次 */
	if (hrtimer_active(&priv->timer))
		hrtimer_start(&priv->timer, priv->period, HRTIMER_MODE_REL_HARD);
	mutex_unlock(&priv->lock);

	return len;
}

/* DAC 当前输出的毫伏值，只读，方便肉眼核对 */
static ssize_t vadc_dac_mv_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct vadc_dev *priv = iio_priv(indio_dev);

	return sysfs_emit(buf, "%u\n",
			  (u32)div_u64((u64)priv->dac_raw * priv->vref_mv,
				       VADC_FULL_SCALE));
}

static ssize_t vadc_channel_count_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", VADC_NUM_CHANNELS);
}

static IIO_DEVICE_ATTR(waveform, 0644, vadc_waveform_show, vadc_waveform_store, 0);
static IIO_DEVICE_ATTR(wave_freq_mhz, 0644, vadc_wave_freq_show, vadc_wave_freq_store, 0);
static IIO_DEVICE_ATTR(sample_rate_hz, 0644, vadc_sample_rate_show, vadc_sample_rate_store, 0);
static IIO_DEVICE_ATTR(dac_mv, 0444, vadc_dac_mv_show, NULL, 0);
static IIO_DEVICE_ATTR(channel_count, 0444, vadc_channel_count_show, NULL, 0);

static struct attribute *vadc_attributes[] = {
	&iio_dev_attr_waveform.dev_attr.attr,
	&iio_dev_attr_wave_freq_mhz.dev_attr.attr,
	&iio_dev_attr_sample_rate_hz.dev_attr.attr,
	&iio_dev_attr_dac_mv.dev_attr.attr,
	&iio_dev_attr_channel_count.dev_attr.attr,
	NULL,
};

static const struct attribute_group vadc_attribute_group = {
	.attrs = vadc_attributes,
};

static const struct iio_info vadc_info = {
	.read_raw = vadc_read_raw,
	.write_raw = vadc_write_raw,
	.attrs = &vadc_attribute_group,
};

/* ------------------------------------------------------------------------- */
/* 触发源 + 缓冲：把"定时采样"接到 IIO 的 /dev/iio:deviceN 上                 */
/* ------------------------------------------------------------------------- */

/*
 * 定时器回调（硬中断上下文）：按采样周期把 trigger 踢一脚。
 * 真实硬件里，这一脚是 ADC 的"转换完成中断"。
 */
static enum hrtimer_restart vadc_timer_fn(struct hrtimer *timer)
{
	struct vadc_dev *priv = container_of(timer, struct vadc_dev, timer);

	hrtimer_forward_now(timer, priv->period);
	iio_trigger_poll(priv->trig);

	return HRTIMER_RESTART;
}

/*
 * IIO 核心在 buffer/enable 写 1/0 时会调用它，用来真正启停采样。
 * 注意：这里在 process context，可以安全地 hrtimer_start/cancel。
 */
static int vadc_trigger_set_state(struct iio_trigger *trig, bool state)
{
	struct iio_dev *indio_dev = iio_trigger_get_drvdata(trig);
	struct vadc_dev *priv = iio_priv(indio_dev);

	if (state)
		hrtimer_start(&priv->timer, priv->period, HRTIMER_MODE_REL_HARD);
	else
		hrtimer_cancel(&priv->timer);

	return 0;
}

static const struct iio_trigger_ops vadc_trigger_ops = {
	.set_trigger_state = vadc_trigger_set_state,
};

/*
 * 缓冲的"下半部"：每一次触发都会进这里，把当时各通道的值拼成一条记录推给内核。
 *
 * iio_pollfunc_store_time 作为上半部先记下时间戳（stamp），
 * 然后这个函数在线程化中断里被调用，pf->timestamp 就是采样时刻。
 * 这是真实 ADC 驱动最典型的写法：
 *   iio_triggered_buffer_setup(indio_dev, iio_pollfunc_store_time,
 *                              xxx_trigger_handler, NULL);
 */
static irqreturn_t vadc_trigger_handler(int irq, void *p)
{
	struct iio_poll_func *pf = p;
	struct iio_dev *indio_dev = pf->indio_dev;
	struct vadc_dev *priv = iio_priv(indio_dev);
	/* 4 个 s16（8 字节）+ 时间戳（8 字节），留足 32 字节防止越界 */
	s16 buf[16] = { 0 };
	unsigned int bit;
	int i = 0;

	mutex_lock(&priv->lock);
	/* 只推送用户态在 scan_elements 里打开的通道，顺序按 scan_index 升序 */
	for_each_set_bit(bit, indio_dev->active_scan_mask, indio_dev->masklength) {
		if (i < VADC_NUM_CHANNELS)
			buf[i] = vadc_wave_value(priv, bit);
		i++;
	}
	mutex_unlock(&priv->lock);

	/* 数据 + 时间戳一起进 kfifo，用户态 read() 就能拿到 */
	iio_push_to_buffers_with_timestamp(indio_dev, buf, pf->timestamp);

	/* 告诉 IIO 核心：这一帧处理完了 */
	iio_trigger_notify_done(indio_dev->trig);

	return IRQ_HANDLED;
}

/* ------------------------------------------------------------------------- */
/* probe / remove                                                            */
/* ------------------------------------------------------------------------- */

static int vadc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct iio_dev *indio_dev;
	struct vadc_dev *priv;
	const char *wave_name;
	u32 val;
	int ret, i;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*priv));
	if (!indio_dev)
		return -ENOMEM;

	priv = iio_priv(indio_dev);
	mutex_init(&priv->lock);

	/* ---------- 1. 默认参数，然后被设备树覆盖 ---------- */
	priv->wave = VADC_WAVE_SINE;
	priv->wave_freq_mhz = 1000;	/* 1 Hz，肉眼能看出正弦起伏 */
	priv->sample_rate_hz = 100;	/* 缓冲默认 100 Hz */
	priv->vref_mv = VADC_VREF_MV_DEFAULT;
	priv->dac_raw = 0;

	/* 4 个通道相位均匀错开 90°，让 4 路数据看起来不一样 */
	for (i = 0; i < VADC_NUM_CHANNELS; i++)
		priv->phase[i] = i * (1024 / VADC_NUM_CHANNELS);

	if (!device_property_read_u32(dev, "vref-mv", &val) && val)
		priv->vref_mv = val;

	if (!device_property_read_u32(dev, "sample-rate-hz", &val))
		priv->sample_rate_hz = clamp(val, VADC_MIN_RATE_HZ, VADC_MAX_RATE_HZ);

	if (!device_property_read_u32(dev, "wave-freq-mhz", &val))
		priv->wave_freq_mhz = clamp(val, VADC_MIN_WAVE_FREQ_MHZ,
					    VADC_MAX_WAVE_FREQ_MHZ);

	if (!device_property_read_string(dev, "waveform", &wave_name)) {
		for (i = 0; i < VADC_NUM_WAVES; i++) {
			if (!strcmp(wave_name, vadc_wave_names[i])) {
				priv->wave = i;
				break;
			}
		}
	}

	priv->period = ns_to_ktime(NSEC_PER_SEC / priv->sample_rate_hz);

	/* ---------- 2. 填 IIO 设备的"身份证" ---------- */
	indio_dev->name = VADC_DEVICE_NAME;
	indio_dev->info = &vadc_info;
	indio_dev->modes = INDIO_DIRECT_MODE | INDIO_BUFFER_TRIGGERED;
	indio_dev->channels = vadc_channels;
	indio_dev->num_channels = ARRAY_SIZE(vadc_channels);

	/* ---------- 3. 自带的定时触发源 ---------- */
	hrtimer_init(&priv->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	priv->timer.function = vadc_timer_fn;

	priv->trig = devm_iio_trigger_alloc(dev, "%s-trigger", VADC_DEVICE_NAME);
	if (!priv->trig)
		return -ENOMEM;

	iio_trigger_set_drvdata(priv->trig, indio_dev);
	priv->trig->ops = &vadc_trigger_ops;

	ret = devm_iio_trigger_register(dev, priv->trig);
	if (ret)
		return dev_err_probe(dev, ret, "注册 IIO trigger 失败\n");

	/* 让这个 trigger 成为设备的默认触发源：buffer/enable 一开就自动启动 */
	indio_dev->trig = iio_trigger_get(priv->trig);

	/* ---------- 4. 注册缓冲（kfifo + /dev/iio:deviceN） ---------- */
	ret = devm_iio_triggered_buffer_setup(dev, indio_dev,
					      iio_pollfunc_store_time,
					      vadc_trigger_handler, NULL);
	if (ret)
		return dev_err_probe(dev, ret, "注册 IIO 缓冲失败\n");

	/* ---------- 5. 注册 IIO 设备：sysfs 属性、字符设备都在这一步出现 ---------- */
	ret = devm_iio_device_register(dev, indio_dev);
	if (ret)
		return dev_err_probe(dev, ret, "注册 IIO 设备失败\n");

	dev_info(dev, "vadc 就绪：%d 路 ADC + 1 路 DAC，vref=%umV，波形=%s，采样率=%uHz\n",
		 VADC_NUM_CHANNELS, priv->vref_mv,
		 vadc_wave_names[priv->wave], priv->sample_rate_hz);

	return 0;
}

static int vadc_remove(struct platform_device *pdev)
{
	struct iio_dev *indio_dev = platform_get_drvdata(pdev);
	struct vadc_dev *priv = iio_priv(indio_dev);

	/* devm 会负责注销 IIO 设备/缓冲/trigger，这里只把定时器停干净 */
	hrtimer_cancel(&priv->timer);
	mutex_destroy(&priv->lock);

	return 0;
}

static const struct of_device_id vadc_of_match[] = {
	{ .compatible = "work,vadc" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, vadc_of_match);

static struct platform_driver vadc_driver = {
	.probe = vadc_probe,
	.remove = vadc_remove,
	.driver = {
		.name = VADC_DEVICE_NAME,
		.of_match_table = vadc_of_match,
	},
};
module_platform_driver(vadc_driver);

MODULE_AUTHOR("fxy");
MODULE_DESCRIPTION("虚拟 4 通道 ADC + 1 通道 DAC 的 IIO 驱动示例（泰山派 RK3566）");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" VADC_DEVICE_NAME);
