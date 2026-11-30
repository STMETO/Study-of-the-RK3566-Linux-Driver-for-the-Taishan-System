// SPDX-License-Identifier: GPL-2.0
/*
 * vadc_cli.c - 虚拟 ADC/DAC（vadc）的用户态命令行工具
 *
 * 和前面几个工程最大的不同：
 *   led8 / at24c02 / w25q64 / pwm_servo / gpio_key 都是"驱动自己定 ioctl"，
 *   CLI 靠 open/read/ioctl 访问。而 IIO 驱动**没有自定义 ioctl**，它的用户态
 *   接口就是文件系统：
 *
 *     /sys/bus/iio/devices/iio:deviceN/            参数与单次采样（sysfs）
 *       in_voltage0_raw                             ADC 通道 0 的原始值
 *       in_voltage0_scale                           每 LSB 多少 mV
 *       out_voltage0_raw                            DAC 输出值（可写）
 *       waveform / wave_freq_mhz / sample_rate_hz   本驱动自定义属性
 *       scan_elements/in_voltageX_en                缓冲里要不要这个通道
 *       buffer/enable                               开/关缓冲
 *
 *     /dev/iio:deviceN                             缓冲数据流（read 一条条记录）
 *
 * 所以这个 CLI 干的事其实就是"读文件、写文件"，外加把 /dev/iio:deviceN
 * 读出来的二进制记录解析成人能看懂的数字。这也正是 iio_generic_buffer、
 * iio_info 这类标准工具做的事情。
 *
 * 用法示例：
 *   vadc_cli info                     # 看设备、通道、当前参数
 *   vadc_cli read 0                   # 读一次通道 0，同时换算成 mV
 *   vadc_cli dump                     # 4 个通道各读一次
 *   vadc_cli monitor 5                # 连续 5 秒采样打印
 *   vadc_cli set-waveform triangle    # 换波形
 *   vadc_cli set-freq 2.5             # 波形频率 2.5 Hz（内部换算成 2500 mHz）
 *   vadc_cli set-rate 500             # 缓冲采样率 500 Hz
 *   vadc_cli dac 900                  # DAC 输出 900 mV
 *   vadc_cli buf 10                   # 从 /dev/iio:deviceN 读 10 条缓冲记录
 */

#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vadc_uapi.h"

#define SYSFS_IIO_DEVICES "/sys/bus/iio/devices"

/*
 * sysfs 路径缓冲区比 PATH_MAX 再大一点：拼接 "<设备目录>/<属性名>" 时，
 * 编译器会按"设备目录最长 PATH_MAX + 属性名"来算最坏情况，留出余量可以
 * 避免 -Wformat-truncation 警告（这些警告不是 bug，但会很吵）。
 */
#define PATHBUF (PATH_MAX + 64)

/* 一条缓冲记录：4 个 u16 通道值 + 8 字节时间戳。与驱动里的 buf[16] 对应。 */
struct vadc_record {
	uint16_t ch[VADC_NUM_CHANNELS];
	uint64_t timestamp_ns;
};

struct vadc_dev {
	char sysfs[PATH_MAX];	/* /sys/bus/iio/devices/iio:deviceN */
	char node[PATH_MAX];	/* /dev/iio:deviceN */
};

static void die(const char *what)
{
	fprintf(stderr, "错误: %s\n", what);
	exit(1);
}

static void die_errno(const char *what)
{
	fprintf(stderr, "错误: %s: %s (errno=%d)\n", what, strerror(errno), errno);
	exit(1);
}

static void usage(void)
{
	printf(
"用法: vadc_cli <命令> [参数...] [-d 设备目录]\n"
"\n"
"命令:\n"
"  info                    显示设备路径、通道、当前参数与各通道数值\n"
"  read <通道>             读一次指定 ADC 通道（0~%d），同时给出 mV\n"
"  dump                    4 个 ADC 通道各读一次\n"
"  monitor [秒数]          连续采样并打印（默认 5 秒）\n"
"  set-waveform <名字>     const / sine / triangle / sawtooth / square / noise\n"
"  set-freq <Hz>           设置波形频率，可带小数（如 2.5）\n"
"  set-rate <Hz>           设置缓冲采样率（%d~%d）\n"
"  dac <mV>                设置 DAC 输出（0~vref mV）\n"
"  buf [记录数]            读缓冲数据（默认 8 条，每条含 4 通道 + 时间戳）\n"
"  help                    显示本帮助\n"
"\n"
"选项:\n"
"  -d <目录>               直接指定 iio:deviceN 的 sysfs 目录（默认自动找 name=vadc）\n",
		VADC_NUM_CHANNELS - 1, VADC_MIN_RATE_HZ, VADC_MAX_RATE_HZ);
}

/* ------------------------------------------------------------------------- */
/* sysfs 小工具                                                              */
/* ------------------------------------------------------------------------- */

static int sysfs_read(const char *path, void *buf, size_t len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;
	((char *)buf)[n] = '\0';
	return 0;
}

static int sysfs_read_u32(const char *path, uint32_t *val)
{
	char buf[64];
	char *end;

	if (sysfs_read(path, buf, sizeof(buf)) < 0)
		return -1;

	errno = 0;
	*val = (uint32_t)strtoul(buf, &end, 0);
	if (errno || end == buf)
		return -1;
	return 0;
}

static int sysfs_read_double(const char *path, double *val)
{
	char buf[64];
	char *end;

	if (sysfs_read(path, buf, sizeof(buf)) < 0)
		return -1;

	errno = 0;
	*val = strtod(buf, &end);
	if (errno || end == buf)
		return -1;
	return 0;
}

static int sysfs_write(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;
	int ret = 0;

	if (fd < 0)
		return -1;
	n = write(fd, val, strlen(val));
	if (n < 0 || (size_t)n != strlen(val))
		ret = -1;
	close(fd);
	return ret;
}

static void join_path(char *dst, size_t dlen, const struct vadc_dev *d,
		      const char *rel)
{
	snprintf(dst, dlen, "%s/%s", d->sysfs, rel);
}

/* ------------------------------------------------------------------------- */
/* 找设备：/sys/bus/iio/devices/iio:deviceN 里 name 为 "vadc" 的那个          */
/* ------------------------------------------------------------------------- */

static int find_device(struct vadc_dev *d)
{
	DIR *dir;
	struct dirent *ent;
	int found = -1;

	dir = opendir(SYSFS_IIO_DEVICES);
	if (!dir)
		return -1;

	while ((ent = readdir(dir)) != NULL) {
		char path[PATHBUF];
		char name[64];

		if (strncmp(ent->d_name, "iio:device", 10) != 0)
			continue;

		snprintf(path, sizeof(path), "%s/%s/name",
			 SYSFS_IIO_DEVICES, ent->d_name);
		if (sysfs_read(path, name, sizeof(name)) < 0)
			continue;

		name[strcspn(name, "\n")] = '\0';
		if (strcmp(name, VADC_DEVICE_NAME) != 0)
			continue;

		snprintf(d->sysfs, sizeof(d->sysfs), "%s/%s",
			 SYSFS_IIO_DEVICES, ent->d_name);
		snprintf(d->node, sizeof(d->node), "/dev/%s", ent->d_name);
		found = 0;
		break;
	}

	closedir(dir);
	return found;
}

/* ------------------------------------------------------------------------- */
/* 读单个通道                                                               */
/* ------------------------------------------------------------------------- */

static int read_channel(const struct vadc_dev *d, unsigned int ch,
			uint32_t *raw, double *mv)
{
	char path[PATHBUF];
	double scale = 0.0;

	if (ch >= VADC_NUM_CHANNELS)
		return -1;

	snprintf(path, sizeof(path), "%s/in_voltage%u_scale", d->sysfs, ch);
	if (sysfs_read_double(path, &scale) < 0)
		scale = 0.0;

	snprintf(path, sizeof(path), "%s/in_voltage%u_raw", d->sysfs, ch);
	if (sysfs_read_u32(path, raw) < 0)
		return -1;

	*mv = *raw * scale;
	return 0;
}

static void print_bar(uint32_t raw)
{
	unsigned int n = (unsigned int)((uint64_t)raw * 40 / VADC_FULL_SCALE);
	printf("[");

	for (unsigned int i = 0; i < 40; i++)
		putchar(i < n ? '#' : ' ');

	printf("]");
}

/* ------------------------------------------------------------------------- */
/* 各命令                                                                   */
/* ------------------------------------------------------------------------- */

static void print_sysfs_text(const struct vadc_dev *d, const char *rel,
			     const char *label)
{
	char path[PATHBUF];
	char buf[128] = { 0 };
	FILE *f;

	join_path(path, sizeof(path), d, rel);
	f = fopen(path, "r");
	if (!f) {
		printf("%s: （不可读）\n", label);
		return;
	}
	if (!fgets(buf, sizeof(buf), f))
		buf[0] = '\0';
	fclose(f);

	buf[strcspn(buf, "\n")] = '\0';
	printf("%s: %s\n", label, buf);
}

static int cmd_info(const struct vadc_dev *d)
{
	printf("sysfs 目录 : %s\n", d->sysfs);
	printf("缓冲设备   : %s%s\n", d->node, access(d->node, F_OK) == 0 ?
	       "" : "（尚未出现，buffer/enable=1 后才有）");

	print_sysfs_text(d, "name", "name       ");
	print_sysfs_text(d, "waveform", "波形       ");
	print_sysfs_text(d, "wave_freq_mhz", "波形频率(mHz)");
	print_sysfs_text(d, "sample_rate_hz", "采样率(Hz) ");
	print_sysfs_text(d, "dac_mv", "DAC 输出(mV)");
	print_sysfs_text(d, "buffer/enable", "缓冲开关   ");

	{
		char path[PATHBUF];
		uint32_t hz;

		join_path(path, sizeof(path), d, "wave_freq_mhz");
		if (!sysfs_read_u32(path, &hz))
			printf("波形频率   : %u mHz (%.3f Hz)\n", hz, hz / 1000.0);

		join_path(path, sizeof(path), d, "sample_rate_hz");
		if (!sysfs_read_u32(path, &hz))
			printf("采样率     : %u Hz\n", hz);
	}

	printf("\n通道原始值与电压：\n");
	for (unsigned int i = 0; i < VADC_NUM_CHANNELS; i++) {
		uint32_t raw;
		double mv;

		if (read_channel(d, i, &raw, &mv) < 0) {
			printf("  ch%u: 读取失败\n", i);
			continue;
		}
		printf("  ch%u: raw=%4u  %.2f mV  ", i, raw, mv);
		print_bar(raw);
		putchar('\n');
	}
	return 0;
}

static int cmd_read(const struct vadc_dev *d, const char *arg)
{
	unsigned long ch;
	uint32_t raw;
	double mv;
	char *end;

	errno = 0;
	ch = strtoul(arg, &end, 0);
	if (errno || *end || ch >= VADC_NUM_CHANNELS)
		die("通道号不合法");

	if (read_channel(d, (unsigned int)ch, &raw, &mv) < 0)
		die_errno("读取通道");

	printf("ch%lu: raw=%u  %.2f mV  ", ch, raw, mv);
	print_bar(raw);
	putchar('\n');
	return 0;
}

static int cmd_dump(const struct vadc_dev *d)
{
	uint32_t raw[VADC_NUM_CHANNELS];
	double mv[VADC_NUM_CHANNELS];

	for (unsigned int i = 0; i < VADC_NUM_CHANNELS; i++) {
		if (read_channel(d, i, &raw[i], &mv[i]) < 0)
			die_errno("读取通道");
	}

	for (unsigned int i = 0; i < VADC_NUM_CHANNELS; i++) {
		printf("ch%u: raw=%4u  %7.2f mV  ", i, raw[i], mv[i]);
		print_bar(raw[i]);
		putchar('\n');
	}
	return 0;
}

static int cmd_monitor(const struct vadc_dev *d, const char *arg)
{
	double seconds = arg ? atof(arg) : 5.0;
	struct timespec ts = { 0, 200 * 1000 * 1000 };	/* 200 ms */
	unsigned int loops;

	if (seconds <= 0)
		die("秒数必须大于 0");

	loops = (unsigned int)(seconds * 5);
	printf("连续采样 %u 次（每 200 ms 一组）...\n", loops);

	for (unsigned int k = 0; k < loops; k++) {
		printf("[%4u] ", k);
		for (unsigned int i = 0; i < VADC_NUM_CHANNELS; i++) {
			uint32_t raw;
			double mv;

			if (read_channel(d, i, &raw, &mv) < 0)
				die_errno("读取通道");
			printf("ch%u=%4u(%6.1fmV) ", i, raw, mv);
		}
		putchar('\n');
		nanosleep(&ts, NULL);
	}
	return 0;
}

static int cmd_set_waveform(const struct vadc_dev *d, const char *name)
{
	char path[PATHBUF];
	char val[32];

	snprintf(path, sizeof(path), "%s/waveform", d->sysfs);
	snprintf(val, sizeof(val), "%s\n", name);

	if (sysfs_write(path, val) < 0)
		die_errno("写 waveform");

	printf("波形已设为 %s\n", name);
	return 0;
}

static int cmd_set_freq(const struct vadc_dev *d, const char *arg)
{
	char path[PATHBUF];
	char val[64];
	double hz;
	unsigned long mhz;
	char *end;

	errno = 0;
	hz = strtod(arg, &end);
	if (errno || *end || hz <= 0)
		die("频率不合法（单位 Hz，可带小数）");

	mhz = (unsigned long)(hz * 1000.0 + 0.5);
	if (mhz < VADC_MIN_WAVE_FREQ_MHZ || mhz > VADC_MAX_WAVE_FREQ_MHZ)
		die("频率超出范围（0.001 Hz ~ 1000 Hz）");

	snprintf(path, sizeof(path), "%s/wave_freq_mhz", d->sysfs);
	snprintf(val, sizeof(val), "%lu\n", mhz);

	if (sysfs_write(path, val) < 0)
		die_errno("写 wave_freq_mhz");

	printf("波形频率已设为 %.3f Hz（%lu mHz）\n", hz, mhz);
	return 0;
}

static int cmd_set_rate(const struct vadc_dev *d, const char *arg)
{
	char path[PATHBUF];
	char val[32];
	unsigned long hz;
	char *end;

	errno = 0;
	hz = strtoul(arg, &end, 0);
	if (errno || *end)
		die("采样率不合法");

	if (hz < VADC_MIN_RATE_HZ || hz > VADC_MAX_RATE_HZ)
		die("采样率超出范围");

	snprintf(path, sizeof(path), "%s/sample_rate_hz", d->sysfs);
	snprintf(val, sizeof(val), "%lu\n", hz);

	if (sysfs_write(path, val) < 0)
		die_errno("写 sample_rate_hz");

	printf("采样率已设为 %lu Hz\n", hz);
	return 0;
}

static int cmd_dac(const struct vadc_dev *d, const char *arg)
{
	char path[PATHBUF];
	char val[32];
	uint32_t vref = VADC_VREF_MV_DEFAULT;
	uint32_t raw;
	double mv;
	char *end;

	mv = strtod(arg, &end);
	if (*end || mv < 0)
		die("mV 值不合法");

	snprintf(path, sizeof(path), "%s/dac_mv", d->sysfs);
	/* dac_mv 是只读的显示值，不能反推 raw；这里用 DT 默认 vref 换算 */
	(void)vref;

	raw = (uint32_t)(mv * VADC_FULL_SCALE / VADC_VREF_MV_DEFAULT + 0.5);
	if (raw >= VADC_FULL_SCALE)
		die("mV 超出 0 ~ 1800");

	snprintf(path, sizeof(path), "%s/out_voltage0_raw", d->sysfs);
	snprintf(val, sizeof(val), "%u\n", raw);

	if (sysfs_write(path, val) < 0)
		die_errno("写 out_voltage0_raw");

	printf("DAC 已写 raw=%u（约 %.2f mV）\n", raw, mv);
	return 0;
}

/*
 * 缓冲数据读取：
 *   1. 先在 scan_elements/ 里把 4 个通道都打开（顺序由 scan_index 决定）；
 *   2. buffer/length 给个合适的条数，buffer/enable=1；
 *   3. read(/dev/iio:deviceN) 一条条取记录，每条 16 字节；
 *   4. 结束后把 buffer 关掉、scan_elements 关掉，恢复干净状态。
 *
 * scan 记录的排布由驱动里 iio_chan_spec.scan_type 决定：
 *   storagebits=16 → 每通道 2 字节；时间戳是 s64 → 8 字节，且按 8 字节对齐，
 *   所以 4 通道占 8 字节后再补 0 字节，时间戳正好在 offset 8。
 */
static int cmd_buf(const struct vadc_dev *d, const char *arg)
{
	char path[PATHBUF];
	char val[32];
	unsigned int want = arg ? (unsigned int)atoi(arg) : 8;
	int fd;
	int ret = 0;

	if (want == 0)
		want = 1;

	for (unsigned int i = 0; i < VADC_NUM_CHANNELS; i++) {
		snprintf(path, sizeof(path), "%s/scan_elements/in_voltage%u_en",
			 d->sysfs, i);
		if (sysfs_write(path, "1\n") < 0)
			die_errno("使能 scan element");
	}

	snprintf(path, sizeof(path), "%s/buffer/length", d->sysfs);
	snprintf(val, sizeof(val), "%u\n", want * 4);
	sysfs_write(path, val);	/* length 写失败不致命 */

	snprintf(path, sizeof(path), "%s/buffer/enable", d->sysfs);
	if (sysfs_write(path, "1\n") < 0)
		die_errno("打开缓冲");

	fd = open(d->node, O_RDONLY);
	if (fd < 0) {
		sysfs_write(path, "0\n");
		die_errno("打开缓冲设备");
	}

	printf("从 %s 读取 %u 条记录（每条 %d 字节）...\n\n",
	       d->node, want, VADC_BUF_RECORD_BYTES);

	for (unsigned int k = 0; k < want; k++) {
		struct vadc_record rec = { { 0 }, 0 };
		ssize_t n = read(fd, &rec, sizeof(rec));

		if (n < 0) {
			fprintf(stderr, "读记录失败: %s\n", strerror(errno));
			ret = -1;
			break;
		}
		if (n == 0) {
			printf("（内核没有更多数据）\n");
			break;
		}

		printf("[%3u] t=%12.6f s  ", k, rec.timestamp_ns / 1e9);
		for (unsigned int i = 0; i < VADC_NUM_CHANNELS; i++)
			printf("ch%u=%4u ", i, rec.ch[i]);
		putchar('\n');
	}

	close(fd);

	snprintf(path, sizeof(path), "%s/buffer/enable", d->sysfs);
	sysfs_write(path, "0\n");

	for (unsigned int i = 0; i < VADC_NUM_CHANNELS; i++) {
		snprintf(path, sizeof(path), "%s/scan_elements/in_voltage%u_en",
			 d->sysfs, i);
		sysfs_write(path, "0\n");
	}

	return ret;
}

/* ------------------------------------------------------------------------- */
/* main                                                                     */
/* ------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
	struct vadc_dev dev = { .sysfs = "", .node = "" };
	const char *cmd;
	const char *devdir = NULL;
	char **args = NULL;
	int nargs = 0;

	if (argc < 2) {
		usage();
		return 2;
	}

	cmd = argv[1];

	/* 先解析 -d 选项与命令参数 */
	args = calloc((size_t)argc, sizeof(*args));
	if (!args)
		die("内存不足");

	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "-d") || !strcmp(argv[i], "--dev")) {
			if (i + 1 >= argc)
				die("-d 后面要跟目录");
			devdir = argv[++i];
			continue;
		}
		args[nargs++] = argv[i];
	}

	/* 先校验命令名，再碰设备：这样敲错命令不会误报"找不到设备" */
	if (strcmp(cmd, "help") && strcmp(cmd, "info") && strcmp(cmd, "read") &&
	    strcmp(cmd, "dump") && strcmp(cmd, "monitor") &&
	    strcmp(cmd, "set-waveform") && strcmp(cmd, "set-freq") &&
	    strcmp(cmd, "set-rate") && strcmp(cmd, "dac") && strcmp(cmd, "buf")) {
		fprintf(stderr, "错误: 不认识的命令 \"%s\"\n\n", cmd);
		usage();
		free(args);
		return 2;
	}

	if (!strcmp(cmd, "help")) {
		usage();
		free(args);
		return 0;
	}

	if (devdir) {
		snprintf(dev.sysfs, sizeof(dev.sysfs), "%s", devdir);
		snprintf(dev.node, sizeof(dev.node), "/dev/%s",
			 strrchr(devdir, '/') ? strrchr(devdir, '/') + 1 : devdir);
	} else if (find_device(&dev) < 0) {
		fprintf(stderr,
			"错误: 没有找到 name=vadc 的 IIO 设备\n"
			"      先 insmod vadc.ko，或者用 -d 指定 iio:deviceN 目录\n");
		free(args);
		return 1;
	}

	if (!strcmp(cmd, "info"))
		return cmd_info(&dev);
	if (!strcmp(cmd, "read"))
		return cmd_read(&dev, nargs ? args[0] : "0");
	if (!strcmp(cmd, "dump"))
		return cmd_dump(&dev);
	if (!strcmp(cmd, "monitor"))
		return cmd_monitor(&dev, nargs ? args[0] : NULL);
	if (!strcmp(cmd, "set-waveform"))
		return cmd_set_waveform(&dev, nargs ? args[0] : "sine");
	if (!strcmp(cmd, "set-freq"))
		return cmd_set_freq(&dev, nargs ? args[0] : "1");
	if (!strcmp(cmd, "set-rate"))
		return cmd_set_rate(&dev, nargs ? args[0] : "100");
	if (!strcmp(cmd, "dac"))
		return cmd_dac(&dev, nargs ? args[0] : "0");
	if (!strcmp(cmd, "buf"))
		return cmd_buf(&dev, nargs ? args[0] : NULL);

	usage();
	return 2;
}
