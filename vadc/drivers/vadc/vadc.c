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
 * 宏 VADC_CHAN：快速生成一路 ADC 输入通道的 struct iio_chan_spec
 * IIO 框架依靠这个结构体自动生成 sysfs 文件：
 *   .type = IIO_VOLTAGE, .channel = N, .indexed = 1
 *       → 自动生成：in_voltageN_raw、in_voltageN_scale
 *
 * scan_type 专门用于【triggered buffer 连续采集模式】，规定数据在环形buffer里的内存布局：
 *   sign='u'        无符号数
 *   realbits=12     有效数据位宽12bit（对应我们虚拟ADC 0~4095）
 *   storagebits=16  在buffer里每条样本占用16bit（2字节），高位补0；很多真实硬件也是12bit数据放在16bit寄存器
 *   shift=0        数据不需要移位
 *   endianness=IIO_LE 小端序（ARM、x86默认小端）
 */
 #define VADC_CHAN(_idx) {                              \
    .type = IIO_VOLTAGE,                               \
    /* indexed=1：启用通道编号，文件名带上数字，如 in_voltage0_raw */ \
    .indexed = 1,                                      \
    /* 通道编号，决定sysfs文件名里的数字X */ \
    .channel = (_idx),                                 \
    /* info_mask_separate：该通道独立支持的标准属性，每个通道单独一份 */ \
    /* BIT(IIO_CHAN_INFO_RAW)  → 支持 xxx_raw 原始值 */ \
    /* BIT(IIO_CHAN_INFO_SCALE) → 支持 xxx_scale 缩放系数 */ \
    .info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |      \
                          BIT(IIO_CHAN_INFO_SCALE),    \
    /* scan_index：扫描序号，决定在buffer一帧数据里的排列顺序；>=0 代表会加入扫描buffer */ \
    .scan_index = (_idx),                              \
    .scan_type = {                                     \
        .sign = 'u',        /* 'u' unsigned无符号；'s' signed有符号 */ \
        .realbits = 12,     /* 有效数据bit：12bit，范围0~4095 */ \
        .storagebits = 16,  /* buffer存储占用bit：占16bit(2字节) */ \
        .shift = 0,         /* 原始数据不需要左右移位 */ \
        .endianness = IIO_LE, /* 小端存储 */ \
    },                                                  \
}

/*
 * vadc_channels[]：IIO通道描述数组，一次性定义全部通道
 * 包含4路ADC输入通道 + 1路DAC输出通道
 */
static const struct iio_chan_spec vadc_channels[] = {
    VADC_CHAN(0),
    VADC_CHAN(1),
    VADC_CHAN(2),
    VADC_CHAN(3),
    /*
     * 下面这一条是 DAC 输出通道
     * output = 1：标记为输出通道，IIO命名规则切换为 out_voltage0_raw
     * 输入通道 output=0（默认不写就是0）
     *
     * 重点：DAC输出通道不参与trigger自动采样、不进扫描buffer
     * 所以 scan_index = -1，IIO看到scan_index=-1就不会把它放进扫描序列
     *
     * 虽然type同样是IIO_VOLTAGE，IIO靠 output 标志区分输入ADC / 输出DAC
     * 同样支持 raw、scale 属性，走 read_raw/write_raw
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

/*
 * IIO_DEVICE_ATTR 是 IIO 子系统封装的宏，用来快速创建一个 IIO 设备自定义 sysfs 属性
 * 原型：IIO_DEVICE_ATTR(_name, _mode, _show, _store, _priv)
 * 参数说明：
 *   _name：sysfs 文件名字
 *   _mode：文件权限，和chmod一致
 *   _show：读回调函数，cat 这个文件时执行；传NULL代表不可读
 *   _store：写回调函数，echo 写入这个文件时执行；传NULL代表不可写
 *   _priv：私有参数，这里填0不用
 * 宏展开后会自动生成变量：iio_dev_attr_xxx，后续加到属性数组里
 */

/* waveform：0644 可读可写
 * cat waveform → vadc_waveform_show
 * echo "sin" > waveform → vadc_waveform_store，用来切换波形类型（正弦/方波/三角波等）
 */
 static IIO_DEVICE_ATTR(waveform, 0644, vadc_waveform_show, vadc_waveform_store, 0);

 /* wave_freq_mhz：波形频率，可读可写，单位MHz
  * 控制虚拟波形本身的振荡频率，区别于采样率 sample_rate_hz
  * 采样率：多久采一次样；波形频率：信号本身快慢
  */
 static IIO_DEVICE_ATTR(wave_freq_mhz, 0644, vadc_wave_freq_show, vadc_wave_freq_store, 0);
 
 /* sample_rate_hz：采样频率，可读可写，单位Hz
  * 控制trigger节拍，也就是hrtimer多久触发一次采样
  * 注意：这是【自定义属性】，不是IIO标准sampling_frequency；标准sampling_frequency走read_raw/write_raw
  */
 static IIO_DEVICE_ATTR(sample_rate_hz, 0644, vadc_sample_rate_show, vadc_sample_rate_store, 0);
 
 /* dac_mv：DAC输出电压，0444只读，只有show，store=NULL，不能写
  * cat dac_mv 查看当前DAC通道换算后的毫伏值
  */
 static IIO_DEVICE_ATTR(dac_mv, 0444, vadc_dac_mv_show, NULL, 0);
 
 /* channel_count：通道总数，只读，0444，查看一共有多少路ADC通道 */
 static IIO_DEVICE_ATTR(channel_count, 0444, vadc_channel_count_show, NULL, 0);
 
 /*
  * vadc_attributes[]：属性指针数组，收集上面所有自定义属性
  * 每个元素取 &iio_dev_attr_xxx.dev_attr.attr，这是宏自动生成的属性结构体成员
  * 数组末尾必须用 NULL 作为哨兵，标记数组结束
  */
static struct attribute *vadc_attributes[] = {
	&iio_dev_attr_waveform.dev_attr.attr,
	&iio_dev_attr_wave_freq_mhz.dev_attr.attr,
	&iio_dev_attr_sample_rate_hz.dev_attr.attr,
	&iio_dev_attr_dac_mv.dev_attr.attr,
	&iio_dev_attr_channel_count.dev_attr.attr,
	NULL,
};
 
 /*
  * attribute_group：属性组，把一批属性打包成一组
  * .attrs 指向上面的属性数组
  * 这个 group 赋值给 indio_dev->info->attrs，注册给IIO设备
  * 注册成功后，在 /sys/bus/iio/devices/iio:deviceX/ 下多出这些文件：
  *   waveform、wave_freq_mhz、sample_rate_hz、dac_mv、channel_count
  */
static const struct attribute_group vadc_attribute_group = {
	.attrs = vadc_attributes,
};
 

/*
 * struct iio_info：IIO设备的回调与扩展属性集合，是indio_dev->info指向的结构体
 * 框架通过这个结构体，找到读原始值、写原始值、读取自定义属性的钩子函数
 * 全部const修饰，运行时只读，符合内核编码规范
 */
 static const struct iio_info vadc_info = {
    // .read_raw：【单点读回调，对应 INDIO_DIRECT_MODE】
    // 用户执行 cat /sys/bus/iio/devices/iio:device0/in_voltageX_raw 时触发
	// IIO 框架自动生成的标准 sysfs 文件名
    // 我们在这里计算并返回对应通道当前时刻的波形raw采样值
    .read_raw = vadc_read_raw,

    // .write_raw：写raw回调，用来接收用户写入的配置参数
    // 比如用户通过sysfs修改采样率sample_rate、波形频率等
    // 对应 echo 1000 > /sys/bus/iio/devices/iio:device0/sampling_frequency
    .write_raw = vadc_write_raw,

    // .attrs：自定义属性组，挂载额外的sysfs文件
    // 标准IIO属性（in_voltageX_raw）由iio框架自动生成；
    // 这里放我们自己新增的控制属性，例如波形频率、相位控制等
    .attrs = &vadc_attribute_group,
};


/* ------------------------------------------------------------------------- */
/* 触发源 + 缓冲：把"定时采样"接到 IIO 的 /dev/iio:deviceN 上                 */
/* ------------------------------------------------------------------------- */

/*
 * 函数：vadc_timer_fn
 * 所属上下文：hrtimer 高精度定时器回调 →【硬中断上下文】
 * 作用：模拟ADC转换完成中断，定时触发IIO trigger，启动一次采样
 * 类比真实硬件：ADC硬件转换结束后，产生ADC中断，在中断服务函数里通知IIO框架来取采样数据
 * 返回值类型：enum hrtimer_restart，用来告诉内核这个高精度定时器是否要继续循环
 */
static enum hrtimer_restart vadc_timer_fn(struct hrtimer *timer)
{
	// container_of：通过结构体成员timer的地址，反向拿到整个vadc_dev私有设备结构体首地址
	// 原理：已知成员在结构体里的偏移，回推父结构体指针，内核驱动经典写法
	struct vadc_dev *priv = container_of(timer, struct vadc_dev, timer);

	// hrtimer_forward_now：把定时器的到期时间，从【当前时刻】往后推进一个采样周期 priv->period
	// 不是直接设置下一次超时，是基于当前时间顺延；适合周期性采样，避免多次调度累积相位漂移
	// priv->period 就是我们在probe里设置的ktime_t，由 sample_rate_hz 计算而来（1/采样率）
	hrtimer_forward_now(timer, priv->period);

	// iio_trigger_poll：IIO trigger 核心API，触发一次trigger事件
	// 调用之后，IIO框架会去执行这个trigger绑定的消费函数，也就是我们注册的 vadc_trigger_handler
	// 对应我们代码里 iio_triggered_buffer_setup 注册的回调，进而去采集通道数据、打包、送入buffer(kfifo)
	// 一句话：通知IIO：“现在到采样点了，来读ADC数据！”
	iio_trigger_poll(priv->trig);

	// HRTIMER_RESTART：返回这个枚举值，告诉内核hrtimer：本次回调执行完毕，定时器需要继续周期性运行
	// 如果返回 HRTIMER_NORESTART，定时器就只跑一次，不再继续触发
	return HRTIMER_RESTART;
}
 

/*
 * 回调函数：vadc_trigger_set_state
 * 归属：iio_trigger_ops 里面的 .set_state 钩子
 * 触发时机：用户态修改 buffer/enable 文件（写1或者写0），IIO框架自动调用
 * 参数 trig：当前这个软件trigger对象指针
 * 参数 state：true=开启采集；false=停止采集
 * 上下文：进程上下文（process context），可以调用 hrtimer_start / hrtimer_cancel，允许使用mutex等
 * 作用：控制节拍源（高精度定时器）的启停，也就是控制整个连续采样流的开关
 */
static int vadc_trigger_set_state(struct iio_trigger *trig, bool state)
{
	// 从trigger对象上取出之前 iio_trigger_set_drvdata 绑定的 iio_dev
	struct iio_dev *indio_dev = iio_trigger_get_drvdata(trig);
	// iio_priv：从iio_dev反向拿到我们自定义的私有设备结构体 vadc_dev
	// 这是IIO标准写法：iio_dev分配时附带一块私有内存，存放驱动自己的状态
	struct vadc_dev *priv = iio_priv(indio_dev);

	if (state) {
		// state == true：用户打开buffer采集，启动高精度定时器
		// &priv->timer：定时器实例
		// priv->period：定时周期（ktime_t，由采样率换算：1/sample_rate）
		// HRTIMER_MODE_REL_HARD：相对时间模式 + 硬模式（高精度，尽量不漂移）
		// 启动之后，时间到就进入 vadc_timer_fn 定时器回调
		hrtimer_start(&priv->timer, priv->period, HRTIMER_MODE_REL_HARD);
	} else {
		// state == false：用户关闭buffer采集，取消定时器
		// hrtimer_cancel：阻塞等待定时器回调（如果正在执行）执行完毕，再销毁定时器
		// 保证不会出现“定时器回调正在跑、驱动资源已经释放”的竞态
		hrtimer_cancel(&priv->timer);
	}

	return 0;
}
 
// trigger（`struct iio_trigger`）是一个独立的内核对象，代表一个【采样事件源】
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

	/*
	* devm_iio_device_alloc：IIO框架接口，分配一个 struct iio_dev（IIO设备核心对象）
	* 第一个参数 dev：父设备，开启 devm 托管；设备移除时内核自动释放这块内存，无需手动 iio_device_free
	* 第二个参数 sizeof(*priv)：额外附带分配一块私有内存，大小等于我们自定义的 struct vadc_dev
	* 这块私有内存紧跟在 iio_dev 结构体后面，是IIO驱动标准的私有数据存放方案
	* 返回值：成功返回 iio_dev 指针；失败返回 NULL
	*/
	indio_dev = devm_iio_device_alloc(dev, sizeof(*priv));
	if (!indio_dev)
		return -ENOMEM;  // 分配失败，返回内存不足错误码
	
	/*
	* iio_priv()：IIO提供的宏，从 iio_dev 指针，拿到紧跟在它后面的私有内存首地址（也就是 vadc_dev）
	* 原理：iio_dev 分配的时候尾部追加了 sizeof(*priv) 内存，iio_priv 就是做地址偏移
	* 后续所有驱动状态、定时器、trigger、波形参数都存在 priv 里面
	* 注意：顺序不能反，必须先 alloc iio_dev，再调用 iio_priv 拿 priv
	*/
	priv = iio_priv(indio_dev);
 
	mutex_init(&priv->lock);

	/* ---------- 1. 默认参数，然后被设备树覆盖 ---------- */
	priv->wave = VADC_WAVE_SINE;
	priv->wave_freq_mhz = 1000;	/* 1 Hz，肉眼能看出正弦起伏 */
	priv->sample_rate_hz = 100;	/* 缓冲默认 100 Hz */
	priv->vref_mv = VADC_VREF_MV_DEFAULT;
	priv->dac_raw = 0;

	/* 4 个通道相位均匀错开 90°，让 4 路数据看起来不一样 */
	// 整个正弦周期 0~360°，用 0～1023 这 1024 个刻度来表示（相位计数值，一圈 = 1024）
	// 1024 / 4 = 256 = 90°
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

	/*
	* NSEC_PER_SEC：内核宏，代表1秒对应的纳秒数 = 1000000000
	* priv->sample_rate_hz：采样率，单位 Hz（每秒多少次采样）
	* NSEC_PER_SEC / priv->sample_rate_hz：计算单次采样间隔，单位【纳秒】
	* ns_to_ktime：把纳秒数值，转换成内核ktime_t高精度时间类型
	* 结果存入 priv->period，作为hrtimer的定时周期
	*
	* 举例：sample_rate_hz = 1000 → 1000000000 / 1000 = 1000000ns = 1ms，每1ms触发一次采样
	*/
	priv->period = ns_to_ktime(NSEC_PER_SEC / priv->sample_rate_hz);


	/* ---------- 2. 填 IIO 设备的"身份证" ---------- */
	// 设置设备名称，出现在 /sys/bus/iio/devices/ 目录，例如 vadc
	indio_dev->name = VADC_DEVICE_NAME;

	// 指向 iio_info 结构体，里面存放 read_raw/write_raw 等回调函数
	// 当用户读取 sysfs 通道值、scale、offset 等属性时，IIO框架会调用这里注册的钩子
	indio_dev->info = &vadc_info;

	// 声明该IIO设备支持的工作模式
	// INDIO_DIRECT_MODE：支持直接读模式，用户可以直接 cat /sys/.../in_voltageX_raw 单点采样
	// INDIO_BUFFER_TRIGGERED：支持trigger驱动的buffer连续采集模式（就是我们hrtimer+trigger这套连续采样）
	indio_dev->modes = INDIO_DIRECT_MODE | INDIO_BUFFER_TRIGGERED;

	// 通道数组：定义所有ADC通道（通道编号、类型、索引、是否在扫描buffer里、scale、offset等）
	indio_dev->channels = vadc_channels;

	// 通道数量：ARRAY_SIZE 是内核宏，自动计算数组元素个数，避免硬编码数字
	indio_dev->num_channels = ARRAY_SIZE(vadc_channels);


	/* ---------- 3. 自带的定时触发源 ---------- */
	/*
	* hrtimer_init：初始化高精度定时器对象
	* 参数1：&priv->timer，我们私有结构体里的hrtimer实例
	* 参数2：CLOCK_MONOTONIC：使用单调时钟
	*        特点：从系统开机开始单向递增，不受NTP校时、系统时间修改影响，做周期性采样首选
	* 参数3：HRTIMER_MODE_REL_HARD：初始化模式标记
	*        REL = relative 相对时间；HARD = 硬高精度模式，内核尽量保证准时
	*/
	hrtimer_init(&priv->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	/*
	* 给定时器挂载到期回调函数
	* 当定时器超时那一刻，内核自动调用 vadc_timer_fn（中断上下文）
	*/
	priv->timer.function = vadc_timer_fn;
 

	priv->trig = devm_iio_trigger_alloc(dev, "%s-trigger", VADC_DEVICE_NAME);
	if (!priv->trig)
		return -ENOMEM;

	/*
	* iio_trigger_set_drvdata：给trigger对象挂载私有附属数据
	* 第一个参数 priv->trig：我们自建的软件trigger实例
	* 第二个参数 indio_dev：我们的IIO设备核心对象
	* 作用：把 iio_dev 指针存到 trigger 的drvdata域，建立指针关联
	* 后续在 trigger 的回调函数（vadc_trigger_set_state）中，
	* 调用 iio_trigger_get_drvdata(trig) 就可以反向取出 indio_dev，再用 iio_priv() 拿到priv
	* 注意：这只是【指针挂靠】，不是框架层面的绑定，只是给驱动回调传参用
	*/
	iio_trigger_set_drvdata(priv->trig, indio_dev);

	/*
	* priv->trig->ops：给trigger挂载操作函数表 struct iio_trigger_ops
	* vadc_trigger_ops 里面核心是 .set_state 回调
	* 含义：IIO框架对这个trigger执行启用/关闭操作时，调用我们注册的vadc_trigger_set_state
	* 用户态写 buffer/enable=1 / 0 → IIO框架调用 set_state，在这里启停hrtimer节拍源
	* 这是告诉IIO框架：这个trigger“被使能、被禁用”的时候，该执行什么驱动逻辑
	*/
	// 用户态绑定：echo vadc-trigger > trigger/current_trigger
	// 这一步才是告诉 IIO：这个 iio_dev，以后就听这个 trigger 的节拍
	priv->trig->ops = &vadc_trigger_ops;
 

	ret = devm_iio_trigger_register(dev, priv->trig);
	if (ret)
		return dev_err_probe(dev, ret, "注册 IIO trigger 失败\n");

	/* 让这个 trigger 成为设备的默认触发源：buffer/enable 一开就自动启动 */
	indio_dev->trig = iio_trigger_get(priv->trig);

	/* ---------- 4. 注册缓冲（kfifo + /dev/iio:deviceN） ---------- */
	/*
	* devm_iio_triggered_buffer_setup：IIO 框架封装好的【触发式buffer】一站式注册函数
	* 专门用于：由 trigger 驱动采样、数据存入IIO环形buffer的场景，是ADC类驱动最常用接口
	* 参数说明：
	*  dev：父设备指针，用于devm资源托管，remove时自动释放，不用手动调用清理函数
	*  indio_dev：我们的iio_dev实例
	*  第3个参数：上半部（top half，中断上下文回调）
	*  第4个参数：下半部（bottom half，线程上下文回调，业务采集逻辑放这里）
	*  第5个参数：自定义私有数据，传给这两个回调，这里传NULL
	* 返回值ret：0成功，负数错误码
	*/
	/*
	trigger事件到来（iio_trigger_poll）
    → IIO框架自动调用【上半部 top half】：iio_pollfunc_store_time
        （中断上下文，只干一件事：记录高精度时间戳，放到 pollfunc 结构体里）
    → 框架调度workqueue，切到线程上下文
        → 调用【下半部 bottom half】：vadc_trigger_handler
            这里就是你写业务的地方：读取通道、组装一帧样本、调用 iio_push_to_buffers_with_timestamp() 把数据送入IIO环形buffer
	*/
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
