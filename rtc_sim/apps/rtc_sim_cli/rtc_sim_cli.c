// SPDX-License-Identifier: GPL-2.0
/*
 * rtc_sim_cli.c - 虚拟 RTC 驱动的用户态命令行工具
 *
 * 一句话：这个 CLI 碰的是**标准 RTC 接口**，不是自定义协议。
 *
 * 它只用两种接口：
 *   1. /dev/rtcN 上的 ioctl（定义在 uapi/linux/rtc.h）：
 *        RTC_RD_TIME   读时间        RTC_SET_TIME  设时间
 *        RTC_WKALM_RD  读闹钟        RTC_WKALM_SET 设闹钟
 *        RTC_AIE_ON/OFF  闹钟中断开关
 *        RTC_UIE_ON/OFF  1Hz 更新中断开关
 *      read() 取事件（8 字节 unsigned long，含 RTC_IRQF|RTC_AF/RTC_UF）
 *      poll() 等事件
 *   2. /sys/class/rtc/rtcN/ 下的 sysfs 属性：
 *        name、date、time、since_epoch、wakealarm、max_user_freq、range
 *
 * 之所以能这样，是因为 RTC 是个"子系统化"的设备：cdev、fops、ioctl 分发
 * 都由内核的 RTC 核心提供，驱动只实现 rtc_class_ops。所以这个 CLI 换成
 * 真实的 DS3231 / RK809，也一字不改就能用——这正是子系统化的好处。
 *
 * 命令一览：
 *   list                       列出系统里所有 RTC（含 name）
 *   info                       打印本设备的 sysfs 信息
 *   get                        读当前时间（RTC_RD_TIME）
 *   set <YYYY-MM-DD HH:MM:SS>  设当前时间（RTC_SET_TIME），也支持 @epoch
 *   sync                       系统时间 -> RTC
 *   sys                        RTC -> 系统时间（需要 root）
 *   alarm show                 查看闹钟（RTC_WKALM_RD）
 *   alarm set <+秒|epoch|时间> 设闹钟（RTC_WKALM_SET）
 *   alarm clear                清闹钟
 *   aie on|off                 闹钟中断开关（RTC_AIE_ON/OFF）
 *   uie on|off                 1Hz 更新中断开关（RTC_UIE_ON/OFF）
 *   watch [--count N]          等事件并打印（poll + read）
 *   wakealarm [show|+秒|epoch] 读写 sysfs 的 wakealarm
 *
 * 设备选择：
 *   默认扫描 /sys/class/rtc/rtcN 的 name，找到含 "rtc-sim" 的那个；
 *   也可以用 --dev /dev/rtcN 指定（此时不再扫描）。
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <linux/rtc.h>

#include "rtc_sim_uapi.h"

/* RTC 最大 16 个（内核 RTC_DEV_MAX），扫描时覆盖 rtc0 ~ rtc15 */
#define RTC_SCAN_MAX	16

/* ------------------------------------------------------------------------- */
/* 小工具                                                                     */
/* ------------------------------------------------------------------------- */

static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("错误: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);

	if (errno)
		fprintf(stderr, ": %s (errno=%d)", strerror(errno), errno);

	fputc('\n', stderr);
	exit(1);
}

/* 从 path 读一个小文本文件到 buf，去掉行尾换行 */
static int read_file(const char *path, char *buf, size_t len)
{
	int fd;
	ssize_t n;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;

	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;

	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';

	return 0;
}

static void write_file_or_die(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		die("打不开 %s", path);
	if (write(fd, val, strlen(val)) < 0) {
		int err = errno;
		close(fd);
		errno = err;
		die("写 %s 失败", path);
	}
	close(fd);
}

/*
 * 把 /dev/rtcN 映射成 /sys/class/rtc/rtcN
 * （设备节点和 sysfs 目录同名，直接截 basename 最省事）
 */
static const char *dev_basename(const char *dev)
{
	const char *p = strrchr(dev, '/');

	return p ? p + 1 : dev;
}

static void sysfs_attr_path(const char *dev, const char *attr,
			    char *buf, size_t len)
{
	snprintf(buf, len, "%s/%s/%s", RTC_SIM_CLASS_DIR, dev_basename(dev), attr);
}

/*
 * 找设备：扫 /sys/class/rtc/rtcN/name，"<驱动名> <设备名>" 里含 rtc-sim 的就是。
 */
static const char *find_device(void)
{
	static char dev[32];
	char path[128], name[128];
	int i;

	for (i = 0; i < RTC_SCAN_MAX; i++) {
		snprintf(dev, sizeof(dev), RTC_SIM_DEV_PREFIX "%d", i);
		snprintf(path, sizeof(path), "%s/%s/name",
			 RTC_SIM_CLASS_DIR, dev_basename(dev));
		if (read_file(path, name, sizeof(name)) < 0)
			continue;
		if (strstr(name, RTC_SIM_DRIVER_NAME))
			return dev;
	}

	return NULL;
}

static int open_rtc(const char *dev)
{
	int fd = open(dev, O_RDWR | O_CLOEXEC);

	if (fd < 0)
		fd = open(dev, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		die("打开 %s 失败", dev);

	return fd;
}

/* 把 epoch 秒转成 struct rtc_time（UTC） */
static void epoch_to_rtc_time(time_t secs, struct rtc_time *tm)
{
	struct tm t;

	gmtime_r(&secs, &t);
	tm->tm_sec = t.tm_sec;
	tm->tm_min = t.tm_min;
	tm->tm_hour = t.tm_hour;
	tm->tm_mday = t.tm_mday;
	tm->tm_mon = t.tm_mon;
	tm->tm_year = t.tm_year;
	tm->tm_wday = t.tm_wday;
	tm->tm_yday = t.tm_yday;
	tm->tm_isdst = 0;
}

/* 把 struct rtc_time 换成 epoch 秒 */
static time_t rtc_time_to_epoch(const struct rtc_time *tm)
{
	struct tm t;

	memset(&t, 0, sizeof(t));
	t.tm_sec = tm->tm_sec;
	t.tm_min = tm->tm_min;
	t.tm_hour = tm->tm_hour;
	t.tm_mday = tm->tm_mday;
	t.tm_mon = tm->tm_mon;
	t.tm_year = tm->tm_year;
	t.tm_isdst = 0;

	return timegm(&t);
}

static void print_rtc_time(const char *prefix, const struct rtc_time *tm)
{
	printf("%s%04d-%02d-%02d %02d:%02d:%02d (epoch %lld)\n", prefix,
	       tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
	       tm->tm_hour, tm->tm_min, tm->tm_sec,
	       (long long)rtc_time_to_epoch(tm));
}

/*
 * 解析时间参数，支持三种写法：
 *   @1700000000               —— 直接给 epoch
 *   +30                       —— 相对现在 30 秒（只给 alarm 用）
 *   "2026-01-01 08:30:00"     —— 日期时间（可以拆成两个 argv，也能用 T 分隔）
 */
static int parse_time_spec(int argc, char **argv, int start, int allow_relative,
			   time_t *out)
{
	char joined[64] = "";

	if (start >= argc)
		return -1;

	if (argv[start][0] == '@') {
		*out = (time_t)strtoll(argv[start] + 1, NULL, 10);
		return 0;
	}

	if (allow_relative && argv[start][0] == '+') {
		*out = time(NULL) + (time_t)strtoll(argv[start] + 1, NULL, 10);
		return 0;
	}

	/* 把剩下的参数拼起来，"2026-01-01" "08:30:00" 或 "2026-01-01T08:30:00" 都行 */
	for (int i = start; i < argc; i++) {
		if (joined[0])
			strncat(joined, " ", sizeof(joined) - strlen(joined) - 1);
		strncat(joined, argv[i], sizeof(joined) - strlen(joined) - 1);
	}

	int year, mon, day, hour, min, sec;
	int n = sscanf(joined, "%d-%d-%d%*c%d:%d:%d",
		       &year, &mon, &day, &hour, &min, &sec);
	if (n != 6)
		return -1;

	if (year < 1970 || mon < 1 || mon > 12 || day < 1 || day > 31 ||
	    hour < 0 || hour > 23 || min < 0 || min > 59 ||
	    sec < 0 || sec > 60)
		return -1;

	struct tm t;
	memset(&t, 0, sizeof(t));
	t.tm_year = year - 1900;
	t.tm_mon = mon - 1;
	t.tm_mday = day;
	t.tm_hour = hour;
	t.tm_min = min;
	t.tm_sec = sec;
	t.tm_isdst = 0;

	*out = timegm(&t);
	return 0;
}

/* 事件掩码解码：RTC_IRQF 是"有事件"，AF/UF 是事件类型 */
static void print_event(unsigned long ev, int index)
{
	char line[64];

	snprintf(line, sizeof(line), "  [%d] %s%s%s%s", index,
		 (ev & RTC_IRQF) ? "IRQF " : "",
		 (ev & RTC_AF) ? "AF(闹钟) " : "",
		 (ev & RTC_UF) ? "UF(更新) " : "",
		 (ev & ~(RTC_IRQF | RTC_AF | RTC_UF)) ? "其他 " : "");
	puts(line);
}

/* ------------------------------------------------------------------------- */
/* 命令实现                                                                   */
/* ------------------------------------------------------------------------- */

static int cmd_list(void)
{
	char path[128], name[128], date[64], since[64];
	int found = 0;

	for (int i = 0; i < RTC_SCAN_MAX; i++) {
		snprintf(path, sizeof(path), "%s/rtc%d/name",
			 RTC_SIM_CLASS_DIR, i);
		if (read_file(path, name, sizeof(name)) < 0)
			continue;

		found = 1;
		snprintf(path, sizeof(path), "%s/rtc%d/date",
			 RTC_SIM_CLASS_DIR, i);
		if (read_file(path, date, sizeof(date)) < 0)
			snprintf(date, sizeof(date), "?");

		snprintf(path, sizeof(path), "%s/rtc%d/since_epoch",
			 RTC_SIM_CLASS_DIR, i);
		if (read_file(path, since, sizeof(since)) < 0)
			snprintf(since, sizeof(since), "?");

		printf("rtc%-2d  %-24s  %s  epoch=%s\n", i, name, date, since);
	}

	if (!found) {
		fprintf(stderr, "系统里没有任何 RTC 设备\n");
		return 1;
	}

	return 0;
}

static int cmd_info(const char *dev)
{
	static const char *const attrs[] = {
		"name", "date", "time", "since_epoch",
		"wakealarm", "max_user_freq", "range",
	};
	char path[160], val[128];

	printf("设备节点 : %s\n", dev);

	for (size_t i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
		sysfs_attr_path(dev, attrs[i], path, sizeof(path));
		if (read_file(path, val, sizeof(val)) == 0)
			printf("%-13s: %s\n", attrs[i], val);
		else
			printf("%-13s: （不支持）\n", attrs[i]);
	}

	return 0;
}

static int cmd_get(const char *dev)
{
	struct rtc_time tm;
	int fd = open_rtc(dev);

	if (ioctl(fd, RTC_RD_TIME, &tm) < 0)
		die("RTC_RD_TIME 失败");
	close(fd);

	print_rtc_time("当前 RTC 时间: ", &tm);
	return 0;
}

static int cmd_set(const char *dev, int argc, char **argv, int start)
{
	struct rtc_time tm;
	time_t secs;
	int fd;

	if (parse_time_spec(argc, argv, start, 0, &secs) < 0) {
		fprintf(stderr, "时间格式不对，例：set 2026-01-01 08:30:00 或 set @1767227400\n");
		return 2;
	}

	epoch_to_rtc_time(secs, &tm);

	fd = open_rtc(dev);
	if (ioctl(fd, RTC_SET_TIME, &tm) < 0)
		die("RTC_SET_TIME 失败（时间可能超出设备允许范围 %d~%d 年）",
		    RTC_SIM_RANGE_MIN_YEAR, RTC_SIM_RANGE_MAX_YEAR);
	close(fd);

	print_rtc_time("已设置 RTC 时间: ", &tm);
	return 0;
}

/* 系统时间 -> RTC */
static int cmd_sync(const char *dev)
{
	struct rtc_time tm;
	time_t now = time(NULL);
	int fd;

	epoch_to_rtc_time(now, &tm);

	fd = open_rtc(dev);
	if (ioctl(fd, RTC_SET_TIME, &tm) < 0)
		die("RTC_SET_TIME 失败");
	close(fd);

	print_rtc_time("系统时间已写入 RTC: ", &tm);
	return 0;
}

/* RTC -> 系统时间（等价 hwclock -s） */
static int cmd_sys(const char *dev)
{
	struct rtc_time tm;
	struct timespec ts = { 0 };
	int fd = open_rtc(dev);

	if (ioctl(fd, RTC_RD_TIME, &tm) < 0)
		die("RTC_RD_TIME 失败");
	close(fd);

	ts.tv_sec = rtc_time_to_epoch(&tm);

	if (clock_settime(CLOCK_REALTIME, &ts) < 0) {
		if (errno == EPERM)
			die("设置系统时间需要 root（CAP_SYS_TIME）");
		die("clock_settime 失败");
	}

	printf("系统时间已从 RTC 同步: %lld\n", (long long)ts.tv_sec);
	return 0;
}

static int cmd_alarm(const char *dev, int argc, char **argv, int start)
{
	struct rtc_wkalrm alrm;
	int fd;

	if (start >= argc || !strcmp(argv[start], "show")) {
		fd = open_rtc(dev);
		if (ioctl(fd, RTC_WKALM_RD, &alrm) < 0)
			die("RTC_WKALM_RD 失败（设备可能不支持闹钟）");
		close(fd);

		printf("闹钟状态: %s\n", alrm.enabled ? "已使能" : "未使能");
		printf("待决标志: %s\n", alrm.pending ? "是" : "否");
		if (alrm.time.tm_year + 1900 >= RTC_SIM_RANGE_MIN_YEAR)
			print_rtc_time("闹钟时间: ", &alrm.time);
		else
			printf("闹钟时间: （未设置）\n");
		return 0;
	}

	if (!strcmp(argv[start], "clear")) {
		memset(&alrm, 0, sizeof(alrm));
		alrm.enabled = 0;

		fd = open_rtc(dev);
		if (ioctl(fd, RTC_WKALM_SET, &alrm) < 0)
			die("清除闹钟失败");
		close(fd);

		printf("闹钟已清除\n");
		return 0;
	}

	if (!strcmp(argv[start], "set")) {
		time_t secs;

		if (parse_time_spec(argc, argv, start + 1, 1, &secs) < 0) {
			fprintf(stderr, "用法: alarm set +5 | @1767227400 | 2026-01-01 08:30:00\n");
			return 2;
		}

		memset(&alrm, 0, sizeof(alrm));
		alrm.enabled = 1;
		epoch_to_rtc_time(secs, &alrm.time);

		fd = open_rtc(dev);
		if (ioctl(fd, RTC_WKALM_SET, &alrm) < 0)
			die("RTC_WKALM_SET 失败（时间可能已经过去，或超出范围）");
		close(fd);

		print_rtc_time("闹钟已设置: ", &alrm.time);
		return 0;
	}

	fprintf(stderr, "未知的 alarm 子命令: %s（支持 show/set/clear）\n", argv[start]);
	return 2;
}

static int cmd_aie(const char *dev, int argc, char **argv, int start)
{
	int fd, on;

	if (start >= argc) {
		fprintf(stderr, "用法: aie on|off\n");
		return 2;
	}

	on = !strcmp(argv[start], "on");

	fd = open_rtc(dev);
	if (ioctl(fd, on ? RTC_AIE_ON : RTC_AIE_OFF) < 0)
		die("RTC_AIE_%s 失败（可能还没设置闹钟）", on ? "ON" : "OFF");
	close(fd);

	printf("闹钟中断已%s\n", on ? "打开" : "关闭");
	return 0;
}

static int cmd_uie(const char *dev, int argc, char **argv, int start)
{
	int fd, on;

	if (start >= argc) {
		fprintf(stderr, "用法: uie on|off\n");
		return 2;
	}

	on = !strcmp(argv[start], "on");

	fd = open_rtc(dev);
	if (ioctl(fd, on ? RTC_UIE_ON : RTC_UIE_OFF) < 0)
		die("RTC_UIE_%s 失败（设备可能不支持更新中断）", on ? "ON" : "OFF");
	close(fd);

	printf("1Hz 更新中断已%s\n", on ? "打开" : "关闭");
	return 0;
}

/*
 * watch：poll() 等事件，read() 把事件取出来。
 *
 * 注意 read 的长度：rtc_dev_read() 要求 count == sizeof(unsigned int) 或
 * count >= sizeof(unsigned long)，我们用 unsigned long（64 位 8 字节），
 * 和内核 aarch64 上一致。
 */
static int cmd_watch(const char *dev, int count, int seconds)
{
	struct pollfd pfd;
	int fd, got = 0;
	time_t start = time(NULL);

	fd = open_rtc(dev);
	pfd.fd = fd;
	pfd.events = POLLIN;

	printf("等待 RTC 事件（Ctrl-C 退出）...\n");

	while (count < 0 || got < count) {
		int r = poll(&pfd, 1, 1000);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			die("poll 失败");
		}

		if (r == 0) {
			if (seconds > 0 && time(NULL) - start >= seconds) {
				printf("等待 %d 秒未收到事件，退出\n", seconds);
				break;
			}
			continue;
		}

		unsigned long ev = 0;
		ssize_t n = read(fd, &ev, sizeof(ev));

		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			die("read 事件失败");
		}

		if (n == 0)
			continue;

		got++;
		printf("%s", "");
		char ts[32];
		time_t now = time(NULL);
		struct tm t;

		localtime_r(&now, &t);
		strftime(ts, sizeof(ts), "%H:%M:%S", &t);
		printf("[%s] 事件 0x%02lx\n", ts, ev);
		print_event(ev, got);
	}

	close(fd);
	return 0;
}

static int cmd_wakealarm(const char *dev, int argc, char **argv, int start)
{
	char path[160];
	char val[64];

	sysfs_attr_path(dev, "wakealarm", path, sizeof(path));

	if (start >= argc || !strcmp(argv[start], "show")) {
		if (read_file(path, val, sizeof(val)) < 0)
			die("读 %s 失败（设备可能不支持 wakealarm）", path);
		printf("wakealarm = %s\n", val[0] ? val : "（未设置）");
		return 0;
	}

	if (!strcmp(argv[start], "clear")) {
		write_file_or_die(path, "0");
		printf("wakealarm 已清除\n");
		return 0;
	}

	/* 支持 +秒 或 epoch 秒 */
	if (argv[start][0] == '+') {
		long long secs = time(NULL) + strtoll(argv[start] + 1, NULL, 10);

		snprintf(val, sizeof(val), "%lld", secs);
	} else {
		snprintf(val, sizeof(val), "%s", argv[start]);
	}

	write_file_or_die(path, val);
	printf("wakealarm 已写入 %s\n", val);
	return 0;
}

/* ------------------------------------------------------------------------- */
/* 入口                                                                       */
/* ------------------------------------------------------------------------- */

static void usage(const char *prog)
{
	printf("用法: %s [--dev /dev/rtcN] <命令> [参数...]\n", prog);
	printf("\n");
	printf("命令:\n");
	printf("  list                          列出系统里所有 RTC\n");
	printf("  info                          打印本设备的 sysfs 信息\n");
	printf("  get                           读当前时间（RTC_RD_TIME）\n");
	printf("  set <时间>                    设当前时间（RTC_SET_TIME）\n");
	printf("                                时间格式: 2026-01-01 08:30:00 或 @epoch\n");
	printf("  sync                          系统时间 -> RTC\n");
	printf("  sys                           RTC -> 系统时间（需要 root）\n");
	printf("  alarm show|set <时间>|clear   闹钟（RTC_WKALM_RD/SET）\n");
	printf("                                set 支持 +5（5 秒后）、@epoch、日期时间\n");
	printf("  aie on|off                    闹钟中断开关（RTC_AIE_ON/OFF）\n");
	printf("  uie on|off                    1Hz 更新中断开关（RTC_UIE_ON/OFF）\n");
	printf("  watch [--count N] [--seconds N]  等事件并打印\n");
	printf("  wakealarm show|+秒|epoch      读写 /sys/class/rtc/rtcN/wakealarm\n");
	printf("\n");
	printf("说明: 不指定 --dev 时，自动按 sysfs 的 name 找含 \"%s\" 的设备。\n",
	       RTC_SIM_DRIVER_NAME);
}

int main(int argc, char **argv)
{
	const char *dev = NULL;
	const char *cmd;
	char *pos[8];
	int npos = 0;
	int count = -1, seconds = 0;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--dev") && i + 1 < argc) {
			dev = argv[++i];
			continue;
		}
		if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			usage(argv[0]);
			return 0;
		}
		if (npos < (int)(sizeof(pos) / sizeof(pos[0])))
			pos[npos++] = argv[i];
	}

	if (npos == 0) {
		usage(argv[0]);
		return 2;
	}

	cmd = pos[0];

	/* list 不需要指定设备 */
	if (!strcmp(cmd, "list"))
		return cmd_list();

	/* 先做命令名合法性检查，避免"命令打错"被误报成"设备打不开" */
	static const char *const known[] = {
		"info", "get", "set", "sync", "sys", "alarm",
		"aie", "uie", "watch", "wakealarm",
	};

	int ok = 0;

	for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
		if (!strcmp(cmd, known[i])) {
			ok = 1;
			break;
		}
	}

	if (!ok) {
		fprintf(stderr, "错误: 不认识的命令 \"%s\"（用 --help 看用法）\n", cmd);
		return 2;
	}

	if (!dev) {
		dev = find_device();
		if (!dev) {
			/* 清掉扫描时 open 留下的 errno，避免报错信息里多一条无关的 errno */
			errno = 0;
			die("没找到 name 含 \"%s\" 的 RTC 设备（先 insmod rtc_sim.ko）",
			    RTC_SIM_DRIVER_NAME);
		}
	}

	if (!strcmp(cmd, "info"))
		return cmd_info(dev);
	if (!strcmp(cmd, "get"))
		return cmd_get(dev);
	if (!strcmp(cmd, "set"))
		return cmd_set(dev, npos, pos, 1);
	if (!strcmp(cmd, "sync"))
		return cmd_sync(dev);
	if (!strcmp(cmd, "sys"))
		return cmd_sys(dev);
	if (!strcmp(cmd, "alarm"))
		return cmd_alarm(dev, npos, pos, 1);
	if (!strcmp(cmd, "aie"))
		return cmd_aie(dev, npos, pos, 1);
	if (!strcmp(cmd, "uie"))
		return cmd_uie(dev, npos, pos, 1);
	if (!strcmp(cmd, "wakealarm"))
		return cmd_wakealarm(dev, npos, pos, 1);

	/* watch 的选项可以出现在命令后面 */
	if (!strcmp(cmd, "watch")) {
		for (int i = 1; i < npos; i++) {
			if (!strcmp(pos[i], "--count") && i + 1 < npos)
				count = atoi(pos[++i]);
			else if (!strcmp(pos[i], "--seconds") && i + 1 < npos)
				seconds = atoi(pos[++i]);
			else {
				fprintf(stderr, "未知的 watch 参数: %s\n", pos[i]);
				return 2;
			}
		}
		return cmd_watch(dev, count, seconds);
	}

	return 2;
}
