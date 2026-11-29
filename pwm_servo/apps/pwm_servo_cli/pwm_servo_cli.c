// SPDX-License-Identifier: GPL-2.0
/*
 * pwm_servo_cli.c - /dev/pwm_servo 的命令行工具
 *
 * 用法（详细见 usage()）：
 *   pwm_servo_cli info
 *   pwm_servo_cli set 50 7.5%        # 50Hz + 7.5% 占空比
 *   pwm_servo_cli set 1000 300us     # 1kHz + 300us，示波器观察用
 *   pwm_servo_cli angle 90
 *   pwm_servo_cli duty 1500us
 *   pwm_servo_cli sweep 0 180 5 20   # 0->180 度，步进 5 度，间隔 20ms
 *   pwm_servo_cli demo
 *
 * 设计说明：
 *   - 所有真正的操作都通过 ioctl 完成，"占空比"支持 ns/us/ms/百分比/角度
 *     四种写法，命令行里怎么写都行，换算统一在 parse_duty() 里做。
 *   - 设置频率时驱动会按比例保留占空比百分比，所以先 set freq 再 set duty
 *     的顺序不影响最终结果；但为了让输出更直观，set 命令先设频率再设占空比。
 */

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <sys/ioctl.h>

#include "pwm_servo_uapi.h"

/* 占空比的三种表达方式：驱动里有三种对应的 ioctl */
enum duty_mode {
	DUTY_MODE_NS,      /* 直接给高电平时间（ns） */
	DUTY_MODE_PERMILLE, /* 千分比（750 = 75.0%） */
	DUTY_MODE_ANGLE,   /* 角度（0~180） */
};

static const char *g_dev = "/dev/" PWM_SERVO_DEVICE_NAME;

static void die(const char *msg)
{
	fprintf(stderr, "错误: %s\n", msg);
	exit(EXIT_FAILURE);
}

static void die_errno(const char *what)
{
	fprintf(stderr, "错误: %s: %s\n", what, strerror(errno));
	exit(EXIT_FAILURE);
}

static int open_device(void)
{
	int fd = open(g_dev, O_RDWR | O_CLOEXEC);

	if (fd < 0)
		die_errno(g_dev);
	return fd;
}

static void get_info(int fd, struct pwm_servo_info *info)
{
	if (ioctl(fd, PWM_SERVO_IOC_GET_INFO, info) < 0)
		die_errno("PWM_SERVO_IOC_GET_INFO");
}

static void print_info(const struct pwm_servo_info *info)
{
	double ratio = 0.0;

	if (info->period_ns)
		ratio = (double)info->duty_ns * 100.0 / (double)info->period_ns;

	printf("设备      : %s\n", g_dev);
	printf("频率      : %u Hz\n", info->freq_hz);
	printf("周期      : %u ns (%.3f ms)\n", info->period_ns,
	       (double)info->period_ns / 1e6);
	printf("高电平    : %u ns (%.3f ms)\n", info->duty_ns,
	       (double)info->duty_ns / 1e6);
	printf("占空比    : %.3f %%\n", ratio);

	if (info->max_pulse_ns > info->min_pulse_ns) {
		double span = (double)(info->max_pulse_ns - info->min_pulse_ns);
		double angle =
			((double)info->duty_ns - (double)info->min_pulse_ns) /
			span * 180.0;

		if (angle < 0)
			angle = 0;
		if (angle > 180)
			angle = 180;
		printf("对应角度  : %.1f 度\n", angle);
	}
	printf("脉宽范围  : %u ~ %u ns\n", info->min_pulse_ns,
	       info->max_pulse_ns);
	printf("输出状态  : %s\n", info->enabled ? "开" : "关");
}

/*
 * 解析一个无符号整数（支持 0x 前缀的十六进制，虽然 PWM 参数一般用不到）。
 */
static unsigned int parse_uint(const char *str)
{
	char *end = NULL;
	unsigned long v;

	errno = 0;
	v = strtoul(str, &end, 0);
	if (errno || !end || *end != '\0' || end == str)
		die("参数不是合法整数");
	return (unsigned int)v;
}

/*
 * 解析占空比字符串，返回模式和数值。
 *
 * 支持：
 *   "1500us" / "1.5ms" / "1500000ns" / "1500000"  -> DUTY_MODE_NS
 *   "7.5%"                                       -> DUTY_MODE_PERMILLE
 *   "90deg"                                      -> DUTY_MODE_ANGLE
 *
 * 小数用 strtod 处理，us/ms 的换算在用户态就做完，驱动只收 ns。
 */
static void parse_duty(const char *str, enum duty_mode *mode,
		       unsigned int *value)
{
	char buf[64];
	char *end = NULL;
	double num;
	size_t len;

	if (strlen(str) >= sizeof(buf))
		die("占空比字符串太长");

	strncpy(buf, str, sizeof(buf) - 1);
	buf[sizeof(buf) - 1] = '\0';
	len = strlen(buf);

	/* 去掉末尾的空白 */
	while (len > 0 && (buf[len - 1] == ' ' || buf[len - 1] == '\t' ||
			   buf[len - 1] == '\n'))
		buf[--len] = '\0';

	if (len == 0)
		die("占空比为空");

	/* 百分比 */
	if (buf[len - 1] == '%') {
		buf[len - 1] = '\0';
		errno = 0;
		num = strtod(buf, &end);
		if (errno || !end || *end != '\0' || num < 0 || num > 100)
			die("百分比必须在 0~100 之间");
		*mode = DUTY_MODE_PERMILLE;
		*value = (unsigned int)(num * 10.0 + 0.5); /* 千分比，四舍五入 */
		return;
	}

	/* 角度 */
	if ((len >= 3 && strcasecmp(buf + len - 3, "deg") == 0)) {
		buf[len - 3] = '\0';
		errno = 0;
		num = strtod(buf, &end);
		if (errno || !end || *end != '\0' || num < PWM_SERVO_ANGLE_MIN ||
		    num > PWM_SERVO_ANGLE_MAX)
			die("角度必须在 0~180 之间");
		*mode = DUTY_MODE_ANGLE;
		*value = (unsigned int)(num + 0.5);
		return;
	}

	/* 纳秒 */
	if (len >= 2 && strcasecmp(buf + len - 2, "ns") == 0) {
		buf[len - 2] = '\0';
		errno = 0;
		num = strtod(buf, &end);
		if (errno || !end || *end != '\0' || num < 0)
			die("ns 数值不合法");
		*mode = DUTY_MODE_NS;
		*value = (unsigned int)(num + 0.5);
		return;
	}

	/* 微秒 */
	if (len >= 2 && strcasecmp(buf + len - 2, "us") == 0) {
		buf[len - 2] = '\0';
		errno = 0;
		num = strtod(buf, &end);
		if (errno || !end || *end != '\0' || num < 0)
			die("us 数值不合法");
		*mode = DUTY_MODE_NS;
		*value = (unsigned int)(num * 1000.0 + 0.5);
		return;
	}

	/* 毫秒 */
	if (len >= 2 && strcasecmp(buf + len - 2, "ms") == 0) {
		buf[len - 2] = '\0';
		errno = 0;
		num = strtod(buf, &end);
		if (errno || !end || *end != '\0' || num < 0)
			die("ms 数值不合法");
		*mode = DUTY_MODE_NS;
		*value = (unsigned int)(num * 1000000.0 + 0.5);
		return;
	}

	/* 纯数字：按纳秒 */
	errno = 0;
	num = strtod(buf, &end);
	if (errno || !end || *end != '\0' || num < 0)
		die("占空比写法不认识（支持 ns/us/ms/%/deg）");
	*mode = DUTY_MODE_NS;
	*value = (unsigned int)(num + 0.5);
}

static void apply_duty(int fd, enum duty_mode mode, unsigned int value)
{
	int ret;

	switch (mode) {
	case DUTY_MODE_NS:
		ret = ioctl(fd, PWM_SERVO_IOC_SET_DUTY_NS, &value);
		break;
	case DUTY_MODE_PERMILLE:
		ret = ioctl(fd, PWM_SERVO_IOC_SET_DUTY_PERMILLE, &value);
		break;
	case DUTY_MODE_ANGLE:
		ret = ioctl(fd, PWM_SERVO_IOC_SET_ANGLE, &value);
		break;
	default:
		die("内部错误：未知的占空比模式");
	}

	if (ret < 0)
		die_errno("设置占空比失败");
}

static void set_freq(int fd, unsigned int freq)
{
	if (ioctl(fd, PWM_SERVO_IOC_SET_FREQ, &freq) < 0)
		die_errno("设置频率失败");
}

static void usage(void)
{
	printf(
		"用法: pwm_servo_cli [-d 设备] <命令> [参数...]\n"
		"\n"
		"命令:\n"
		"  info                          打印当前频率、周期、占空比、角度\n"
		"  read                          直接读 /dev/pwm_servo 的文本状态\n"
		"  freq <Hz>                     只改频率（保持占空比百分比不变）\n"
		"  set <Hz> [占空比]             一次设置频率和占空比（占空比可省略）\n"
		"  duty <占空比>                 只改占空比，例如 1500us / 1.5ms / 7.5%% /\n"
		"                                1500000ns / 90deg\n"
		"  angle <度数>                  直接给角度（0~180，按 50Hz 的脉宽换算）\n"
		"  enable                        打开 PWM 输出\n"
		"  disable                       关闭 PWM 输出\n"
		"  sweep [min] [max] [step] [ms] 扫动：从 min 到 max 再回来\n"
		"                                默认 0 180 5 20\n"
		"  demo                          打印使用提示并做一次居中 + 扫动演示\n"
		"\n"
		"选项:\n"
		"  -d, --dev <路径>              设备节点，默认 /dev/%s\n"
		"  -h, --help                    显示本帮助\n"
		"\n"
		"提示:\n"
		"  SG90 只认 40~60Hz，接舵机时频率请保持 50Hz。\n"
		"  其他频率（例如 1kHz）请把示波器接在信号脚上观察波形，不要接舵机。\n",
		PWM_SERVO_DEVICE_NAME);
}

/* 扫动：角度从 min 递增到 max，再递减回来，重复一次 */
static void cmd_sweep(int fd, int min_deg, int max_deg, int step, int delay_ms)
{
	int angle;

	if (step <= 0)
		die("step 必须大于 0");
	if (min_deg > max_deg) {
		int t = min_deg;

		min_deg = max_deg;
		max_deg = t;
	}

	/* 先把频率拉回舵机要求的 50Hz */
	set_freq(fd, 50);

	for (angle = min_deg; angle <= max_deg; angle += step) {
		unsigned int a = (unsigned int)angle;

		if (ioctl(fd, PWM_SERVO_IOC_SET_ANGLE, &a) < 0)
			die_errno("设置角度失败");
		usleep((useconds_t)delay_ms * 1000);
	}
	for (angle = max_deg; angle >= min_deg; angle -= step) {
		unsigned int a = (unsigned int)angle;

		if (ioctl(fd, PWM_SERVO_IOC_SET_ANGLE, &a) < 0)
			die_errno("设置角度失败");
		usleep((useconds_t)delay_ms * 1000);
	}

	/* 回到中位 */
	{
		unsigned int center = 90;

		ioctl(fd, PWM_SERVO_IOC_SET_ANGLE, &center);
	}
}

static int cmd_demo(int fd)
{
	struct pwm_servo_info info;

	puts("== pwm_servo demo ==");
	get_info(fd, &info);
	print_info(&info);

	puts("\n1) 回到 50Hz、中位 90 度");
	set_freq(fd, 50);
	{
		unsigned int a = 90;

		if (ioctl(fd, PWM_SERVO_IOC_SET_ANGLE, &a) < 0)
			die_errno("设置角度失败");
	}
	usleep(500000);

	puts("2) 0 度 -> 90 度 -> 180 度 -> 90 度");
	cmd_sweep(fd, 0, 180, 10, 300);

	puts("\n3) 示波器观察示例：1kHz / 30% 占空比");
	set_freq(fd, 1000);
	{
		unsigned int permille = 300;

		if (ioctl(fd, PWM_SERVO_IOC_SET_DUTY_PERMILLE, &permille) < 0)
			die_errno("设置占空比失败");
	}
	get_info(fd, &info);
	print_info(&info);

	puts("\n完成。恢复舵机控制：pwm_servo_cli set 50 90deg");
	return 0;
}

static int cmd_read(int fd)
{
	char buf[512];
	ssize_t n;

	/* 驱动每次 read 都从头输出，所以直接 read 一次即可 */
	n = read(fd, buf, sizeof(buf) - 1);
	if (n < 0)
		die_errno("read");
	buf[n] = '\0';
	fputs(buf, stdout);
	return 0;
}

int main(int argc, char **argv)
{
	static const struct option long_opts[] = {
		{ "dev", required_argument, NULL, 'd' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	const char *cmd;
	int fd;
	int opt;

	while ((opt = getopt_long(argc, argv, "d:h", long_opts, NULL)) != -1) {
		switch (opt) {
		case 'd':
			g_dev = optarg;
			break;
		case 'h':
			usage();
			return 0;
		default:
			usage();
			return 1;
		}
	}

	if (optind >= argc) {
		usage();
		return 1;
	}

	cmd = argv[optind];

	/* 先校验命令名，避免"命令打错"却报成"打不开设备" */
	if (!strcmp(cmd, "info") || !strcmp(cmd, "read") ||
	    !strcmp(cmd, "sweep") || !strcmp(cmd, "demo") ||
	    !strcmp(cmd, "freq") || !strcmp(cmd, "set") ||
	    !strcmp(cmd, "duty") || !strcmp(cmd, "angle") ||
	    !strcmp(cmd, "enable") || !strcmp(cmd, "disable")) {
		/* 认识的命令，继续 */
	} else {
		fprintf(stderr, "不认识的命令: %s\n\n", cmd);
		usage();
		return 1;
	}

	fd = open_device();

	if (!strcmp(cmd, "info")) {
		struct pwm_servo_info info;

		get_info(fd, &info);
		print_info(&info);
	} else if (!strcmp(cmd, "read")) {
		cmd_read(fd);
	} else if (!strcmp(cmd, "freq")) {
		unsigned int freq;

		if (optind + 1 >= argc)
			die("freq 需要一个频率参数");
		freq = parse_uint(argv[optind + 1]);
		set_freq(fd, freq);
		printf("已设置频率: %u Hz\n", freq);
	} else if (!strcmp(cmd, "set")) {
		struct pwm_servo_info info;

		if (optind + 1 >= argc)
			die("set 需要至少一个频率参数");
		set_freq(fd, parse_uint(argv[optind + 1]));
		if (optind + 2 < argc) {
			enum duty_mode mode;
			unsigned int value;

			parse_duty(argv[optind + 2], &mode, &value);
			apply_duty(fd, mode, value);
		}
		get_info(fd, &info);
		print_info(&info);
	} else if (!strcmp(cmd, "duty")) {
		enum duty_mode mode;
		unsigned int value;

		if (optind + 1 >= argc)
			die("duty 需要一个占空比参数");
		parse_duty(argv[optind + 1], &mode, &value);
		apply_duty(fd, mode, value);
		printf("已设置占空比: %s\n", argv[optind + 1]);
	} else if (!strcmp(cmd, "angle")) {
		unsigned int angle;

		if (optind + 1 >= argc)
			die("angle 需要一个角度参数");
		angle = parse_uint(argv[optind + 1]);
		if (angle > PWM_SERVO_ANGLE_MAX)
			die("角度必须在 0~180 之间");
		if (ioctl(fd, PWM_SERVO_IOC_SET_ANGLE, &angle) < 0)
			die_errno("设置角度失败");
		printf("已设置角度: %u 度\n", angle);
	} else if (!strcmp(cmd, "enable")) {
		if (ioctl(fd, PWM_SERVO_IOC_ENABLE) < 0)
			die_errno("enable");
		puts("PWM 输出已打开");
	} else if (!strcmp(cmd, "disable")) {
		if (ioctl(fd, PWM_SERVO_IOC_DISABLE) < 0)
			die_errno("disable");
		puts("PWM 输出已关闭");
	} else if (!strcmp(cmd, "sweep")) {
		int min_deg = 0, max_deg = 180, step = 5, delay_ms = 20;
		int idx = optind + 1;

		if (idx < argc)
			min_deg = (int)parse_uint(argv[idx++]);
		if (idx < argc)
			max_deg = (int)parse_uint(argv[idx++]);
		if (idx < argc)
			step = (int)parse_uint(argv[idx++]);
		if (idx < argc)
			delay_ms = (int)parse_uint(argv[idx++]);
		cmd_sweep(fd, min_deg, max_deg, step, delay_ms);
		puts("扫动完成");
	} else if (!strcmp(cmd, "demo")) {
		cmd_demo(fd);
	}

	close(fd);
	return 0;
}
