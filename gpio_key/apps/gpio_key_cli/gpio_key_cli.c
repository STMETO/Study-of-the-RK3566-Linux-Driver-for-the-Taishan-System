// SPDX-License-Identifier: GPL-2.0
/*
 * gpio_key_cli.c - gpio_key 驱动的用户态测试工具
 *
 * 它和前面几个工程的 CLI 有一个本质区别：
 *   - led8_cli / at24c02_cli / w25q64_cli / pwm_servo_cli 都是"打开自己的
 *     /dev/xxx，用 read/write/ioctl 主动下命令"；
 *   - 本程序打开的是 input 子系统给的 /dev/input/eventX，用 **read() 被动收
 *     事件**。事件什么时候来、来几个，完全由硬件决定。
 *
 * 命令：
 *   gpio_key_cli list                    列出 /dev/input/event*，标出哪个是 gpio-key
 *   gpio_key_cli info                    显示设备名/phys + sysfs 统计
 *   gpio_key_cli stat                    只读 sysfs 统计（不需要打开 evdev）
 *   gpio_key_cli watch [--count N]       阻塞等待事件，打印 PRESS/RELEASE 和时间戳
 *   gpio_key_cli bench [--seconds N]     统计 N 秒内的按键次数、最短/最长/平均间隔
 *
 * 常用选项：
 *   --dev PATH      指定 evdev 节点（默认自动扫描找 gpio-key）
 *   --count N       watch 收到 N 个事件后退出（默认一直等到 Ctrl-C）
 *   --seconds N     bench 统计时长（默认 10 秒）
 *
 * 依赖：没有第三方库，纯 C + Linux uapi 头，静态编译后可以直接丢到板子上跑。
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/ioctl.h>
#include <sys/stat.h>

#include <linux/input.h>

#include "gpio_key_uapi.h"

/* 最多扫 64 个 event 节点，实际板子上一般不超过 10 个 */
#define MAX_EVDEV	64
#define NAME_LEN	256
#define PATH_LEN	128

struct options {
	const char *cmd;
	const char *dev;	/* --dev，NULL 表示自动扫描 */
	unsigned int count;	/* --count，0 表示不限制 */
	unsigned int seconds;	/* --seconds，0 表示用默认值 */
};

static void usage(void)
{
	printf("用法: gpio_key_cli <命令> [选项]\n"
	       "\n"
	       "命令:\n"
	       "  list                列出 /dev/input/event*，标出 gpio-key 设备\n"
	       "  info                显示设备信息 + sysfs 统计\n"
	       "  stat                只读 sysfs 统计\n"
	       "  watch               阻塞等待按键事件，打印 PRESS/RELEASE\n"
	       "  bench               统计一段时间内的按键次数与间隔\n"
	       "\n"
	       "选项:\n"
	       "  -d, --dev PATH      evdev 节点（默认自动扫描 \"%s\"）\n"
	       "  -c, --count N       watch 收到 N 个事件后退出\n"
	       "  -s, --seconds N     bench 统计时长，默认 10 秒\n"
	       "  -h, --help          显示本帮助\n"
	       "\n"
	       "示例:\n"
	       "  gpio_key_cli list\n"
	       "  gpio_key_cli watch\n"
	       "  gpio_key_cli watch --count 10\n"
	       "  gpio_key_cli bench --seconds 10\n",
	       GPIO_KEY_NAME);
}

/* ------------------------------------------------------------------------- */
/* 小工具                                                                    */
/* ------------------------------------------------------------------------- */

/* 单调时钟，单位毫秒。用 CLOCK_MONOTONIC 而不是 CLOCK_REALTIME，
 * 这样系统时间被 NTP 调整时不会影响间隔统计。 */
static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 打开一个 evdev 节点并读出它对应的 input 设备名（EVIOCGNAME） */
static int evdev_name(const char *path, char *name, size_t name_len)
{
	int fd;
	int ret;

	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	memset(name, 0, name_len);
	ret = ioctl(fd, EVIOCGNAME(name_len - 1), name);
	close(fd);

	if (ret < 0)
		return -errno;

	return 0;
}

/*
 * 找到 gpio_key 对应的 /dev/input/eventX。
 * 做法：把 /dev/input/event0..63 挨个打开，读 EVIOCGNAME，
 * 名字里包含 GPIO_KEY_NAME（"gpio-key"）的就是我们的设备。
 *
 * 为什么不写死 eventN？因为 input 设备编号取决于 probe 顺序，
 * 加了别的外设（USB 键盘、触摸屏）后编号会变，写死必然出错。
 */
static int find_key_dev(char *out, size_t out_len)
{
	int i;

	for (i = 0; i < MAX_EVDEV; i++) {
		char path[PATH_LEN];
		char name[NAME_LEN];

		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		if (evdev_name(path, name, sizeof(name)) < 0)
			continue;
		if (strstr(name, GPIO_KEY_NAME)) {
			snprintf(out, out_len, "%s", path);
			return 0;
		}
	}

	return -ENODEV;
}

/* 读 sysfs 里的一个无符号整数 */
static int read_sysfs_u32(const char *name, unsigned int *out)
{
	char path[PATH_LEN];
	char buf[64];
	unsigned long val;
	FILE *fp;
	char *end;

	snprintf(path, sizeof(path), "%s/%s", GPIO_KEY_SYSFS_DIR, name);
	fp = fopen(path, "r");
	if (!fp)
		return -errno;

	if (!fgets(buf, sizeof(buf), fp)) {
		fclose(fp);
		return -EIO;
	}
	fclose(fp);

	errno = 0;
	val = strtoul(buf, &end, 10);
	if (errno || end == buf)
		return -EINVAL;

	*out = (unsigned int)val;
	return 0;
}

/* 设备路径解析：优先用 --dev，否则自动扫描 */
static int resolve_dev(const struct options *opt, char *out, size_t out_len)
{
	if (opt->dev) {
		snprintf(out, out_len, "%s", opt->dev);
		return 0;
	}

	if (find_key_dev(out, out_len) < 0) {
		fprintf(stderr,
			"错误: 没有找到名为 \"%s\" 的 input 设备\n"
			"      - 驱动加载了吗？ lsmod | grep gpio_key\n"
			"      - 设备树里节点在吗？ ls /sys/devices/platform/gpio-key\n"
			"      - 用 list 看看系统里都有哪些 input 设备\n",
			GPIO_KEY_NAME);
		return -ENODEV;
	}

	return 0;
}

/* ------------------------------------------------------------------------- */
/* list                                                                      */
/* ------------------------------------------------------------------------- */

static int cmd_list(void)
{
	int i;
	int found = 0;

	printf("扫描 /dev/input/event0..%d：\n\n", MAX_EVDEV - 1);
	printf("  %-22s %-28s %s\n", "节点", "名称", "备注");
	printf("  %-22s %-28s %s\n", "----", "----", "----");

	for (i = 0; i < MAX_EVDEV; i++) {
		char path[PATH_LEN];
		char name[NAME_LEN];
		char phys[NAME_LEN];
		int fd;

		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		if (evdev_name(path, name, sizeof(name)) < 0)
			continue;

		phys[0] = '\0';
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd >= 0) {
			ioctl(fd, EVIOCGPHYS(sizeof(phys) - 1), phys);
			close(fd);
		}

		printf("  %-22s %-28s %s%s\n", path, name,
		       strstr(name, GPIO_KEY_NAME) ? "  <== 就是它 " : "",
		       phys[0] ? phys : "");

		if (strstr(name, GPIO_KEY_NAME))
			found = 1;
	}

	if (!found)
		printf("\n  没找到 \"%s\"。驱动没加载，或者设备树节点没生效。\n",
		       GPIO_KEY_NAME);

	return found ? 0 : 1;
}

/* ------------------------------------------------------------------------- */
/* stat / info                                                               */
/* ------------------------------------------------------------------------- */

static int print_stats(void)
{
	static const char *names[] = {
		"pressed", "press_count", "release_count",
		"glitch_count", "last_interval_ms", "debounce_ms",
	};
	size_t i;
	int rc = 0;

	printf("sysfs 统计 (%s):\n", GPIO_KEY_SYSFS_DIR);

	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		unsigned int val = 0;

		if (read_sysfs_u32(names[i], &val) < 0) {
			printf("  %-18s <读不到>\n", names[i]);
			rc = -1;
			continue;
		}
		printf("  %-18s %u\n", names[i], val);
	}

	return rc;
}

static int cmd_stat(void)
{
	if (print_stats() < 0) {
		fprintf(stderr,
			"\n错误: 读不到 %s\n"
			"      驱动加载了吗？设备树里节点生效了吗？\n",
			GPIO_KEY_SYSFS_DIR);
		return 1;
	}

	return 0;
}

static int cmd_info(void)
{
	char path[PATH_LEN];
	char name[NAME_LEN];
	char phys[NAME_LEN];
	int fd;
	int ret;

	ret = resolve_dev(&(struct options){ 0 }, path, sizeof(path));
	if (ret < 0)
		return 1;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "错误: 打不开 %s: %s\n", path, strerror(errno));
		return 1;
	}

	memset(name, 0, sizeof(name));
	memset(phys, 0, sizeof(phys));
	ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
	ioctl(fd, EVIOCGPHYS(sizeof(phys) - 1), phys);
	close(fd);

	printf("设备节点 : %s\n", path);
	printf("设备名称 : %s\n", name);
	printf("物理路径 : %s\n", phys[0] ? phys : "(无)");
	printf("sysfs    : %s\n", GPIO_KEY_SYSFS_DIR);
	printf("\n");

	print_stats();
	return 0;
}

/* ------------------------------------------------------------------------- */
/* watch                                                                     */
/* ------------------------------------------------------------------------- */

/*
 * 把 struct input_event 里我们关心的部分打印出来。
 * 一个"按键动作"通常是一包事件：
 *   EV_KEY  code=28  value=1    （按下）
 *   EV_SYN  code=0   value=0    （包结束）
 * 松开时 value=0。
 */
static int cmd_watch(const struct options *opt)
{
	char path[PATH_LEN];
	struct input_event ev;
	struct pollfd pfd;
	int64_t base = -1;
	int64_t press_at = -1;
	unsigned int seen = 0;
	int fd;
	int ret;

	ret = resolve_dev(opt, path, sizeof(path));
	if (ret < 0)
		return 1;

	/* 阻塞模式打开：没有事件时 read() 就卡住，不烧 CPU */
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "错误: 打不开 %s: %s\n", path, strerror(errno));
		return 1;
	}

	printf("监听 %s（设备名 \"%s\"），按 Ctrl-C 退出\n", path, GPIO_KEY_NAME);
	if (opt->count)
		printf("收到 %u 个事件后自动退出\n", opt->count);
	printf("\n");

	pfd.fd = fd;
	pfd.events = POLLIN;

	for (;;) {
		int64_t t;
		ssize_t n;

		ret = poll(&pfd, 1, -1);
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "poll 失败: %s\n", strerror(errno));
			break;
		}

		n = read(fd, &ev, sizeof(ev));
		if (n != (ssize_t)sizeof(ev)) {
			if (n < 0 && (errno == EINTR || errno == EAGAIN))
				continue;
			fprintf(stderr, "read 失败: %s\n",
				n < 0 ? strerror(errno) : "short read");
			break;
		}

		/* 只关心按键事件；EV_SYN / EV_MSC 之类跳过，避免刷屏 */
		if (ev.type != EV_KEY)
			continue;

		t = now_ms();
		if (base < 0)
			base = t;

		if (ev.value == 1) {
			press_at = t;
			printf("[%8lld ms] PRESS   code=%u (%s)\n",
			       (long long)(t - base), ev.code,
			       ev.code == KEY_ENTER ? "KEY_ENTER" : "?");
		} else if (ev.value == 0) {
			int64_t hold = press_at >= 0 ? t - press_at : -1;

			printf("[%8lld ms] RELEASE code=%u\n",
			       (long long)(t - base), ev.code);
			if (hold >= 0)
				printf("             按住 %lld ms\n",
				       (long long)hold);
			press_at = -1;
		} else {
			/* value == 2 是内核的自动重复，普通按键不会出现 */
			printf("[%8lld ms] REPEAT  code=%u\n",
			       (long long)(t - base), ev.code);
		}

		seen++;
		if (opt->count && seen >= opt->count)
			break;
	}

	close(fd);
	return 0;
}

/* ------------------------------------------------------------------------- */
/* bench                                                                     */
/* ------------------------------------------------------------------------- */

struct bench {
	unsigned int presses;
	int64_t last_press;
	int64_t min_gap;
	int64_t max_gap;
	int64_t sum_gap;
};

static void bench_account(struct bench *b, int64_t t)
{
	if (b->last_press >= 0) {
		int64_t gap = t - b->last_press;

		if (b->min_gap < 0 || gap < b->min_gap)
			b->min_gap = gap;
		if (gap > b->max_gap)
			b->max_gap = gap;
		b->sum_gap += gap;
	}
	b->last_press = t;
	b->presses++;
}

static int cmd_bench(const struct options *opt)
{
	unsigned int seconds = opt->seconds ? opt->seconds : 10;
	char path[PATH_LEN];
	struct input_event ev;
	struct pollfd pfd;
	struct bench b = { .last_press = -1, .min_gap = -1 };
	int64_t start;
	int fd;
	int ret;

	ret = resolve_dev(opt, path, sizeof(path));
	if (ret < 0)
		return 1;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "错误: 打不开 %s: %s\n", path, strerror(errno));
		return 1;
	}

	printf("统计 %u 秒内的按键（%s）...\n", seconds, path);

	start = now_ms();
	pfd.fd = fd;
	pfd.events = POLLIN;

	for (;;) {
		int64_t elapsed;

		ret = poll(&pfd, 1, 200);
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "poll 失败: %s\n", strerror(errno));
			break;
		}

		if (ret > 0) {
			ssize_t n = read(fd, &ev, sizeof(ev));

			if (n == (ssize_t)sizeof(ev)) {
				if (ev.type == EV_KEY && ev.value == 1)
					bench_account(&b, now_ms());
			}
		}

		elapsed = now_ms() - start;
		if (elapsed >= (int64_t)seconds * 1000)
			break;
	}

	close(fd);

	printf("\n结果：\n");
	printf("  按下次数   : %u\n", b.presses);
	if (b.presses > 1) {
		printf("  最短间隔   : %lld ms\n", (long long)b.min_gap);
		printf("  最长间隔   : %lld ms\n", (long long)b.max_gap);
		printf("  平均间隔   : %lld ms\n",
		       (long long)(b.sum_gap / (int64_t)(b.presses - 1)));
	} else {
		printf("  间隔       : 有效按键太少，无法统计\n");
	}

	print_stats();
	return 0;
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */
/* ------------------------------------------------------------------------- */

static int parse_args(int argc, char **argv, struct options *opt)
{
	int i;

	for (i = 1; i < argc; i++) {
		const char *arg = argv[i];

		if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
			usage();
			exit(0);
		} else if (!strcmp(arg, "-d") || !strcmp(arg, "--dev")) {
			if (++i >= argc) {
				fprintf(stderr, "错误: %s 后面缺少路径\n", arg);
				return -1;
			}
			opt->dev = argv[i];
		} else if (!strcmp(arg, "-c") || !strcmp(arg, "--count")) {
			if (++i >= argc) {
				fprintf(stderr, "错误: %s 后面缺少数字\n", arg);
				return -1;
			}
			opt->count = (unsigned int)strtoul(argv[i], NULL, 0);
		} else if (!strcmp(arg, "-s") || !strcmp(arg, "--seconds")) {
			if (++i >= argc) {
				fprintf(stderr, "错误: %s 后面缺少数字\n", arg);
				return -1;
			}
			opt->seconds = (unsigned int)strtoul(argv[i], NULL, 0);
		} else if (arg[0] == '-') {
			fprintf(stderr, "错误: 不认识的选项 %s\n", arg);
			return -1;
		} else if (!opt->cmd) {
			opt->cmd = arg;
		} else {
			fprintf(stderr, "错误: 多余的参数 %s\n", arg);
			return -1;
		}
	}

	if (!opt->cmd) {
		usage();
		return -1;
	}

	return 0;
}

int main(int argc, char **argv)
{
	struct options opt = { 0 };

	if (parse_args(argc, argv, &opt) < 0)
		return 2;

	/* 和前面几个工程的 CLI 一样：先校验命令名，再碰设备。
	 * 顺序反了的话，命令打错时会先报"打不开设备"，掩盖了真正的错误。 */
	if (!strcmp(opt.cmd, "list"))
		return cmd_list();
	if (!strcmp(opt.cmd, "stat"))
		return cmd_stat();
	if (!strcmp(opt.cmd, "info"))
		return cmd_info();
	if (!strcmp(opt.cmd, "watch"))
		return cmd_watch(&opt);
	if (!strcmp(opt.cmd, "bench"))
		return cmd_bench(&opt);

	fprintf(stderr, "错误: 不认识的命令 \"%s\"\n\n", opt.cmd);
	usage();
	return 2;
}
