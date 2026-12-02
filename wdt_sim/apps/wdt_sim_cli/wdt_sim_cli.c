// SPDX-License-Identifier: GPL-2.0
/*
 * wdt_sim_cli.c - wdt_sim 虚拟看门狗的用户态命令行工具
 *
 * 这个工具只用标准 watchdog 接口和 sysfs：
 *   - open("/dev/watchdogN") 之后，watchdog 核心会在 open 时启动设备
 *   - ioctl WDIOC_* 由核心分发到驱动的 watchdog_ops
 *   - write(fd, "V", 1) 再 close 是"magic close"，核心会调用 ops->stop
 *     （如果驱动没设 nowayout）。本工具的所有命令默认都会写 V 再关闭，
 *      避免一条命令跑完狗还在叫。
 *   - sysfs 上我们额外挂了 sim_identity / sim_pings / sim_timeouts 等属性，
 *     所以 list、stat 命令不需要打开设备（不会误启动别人的看门狗）。
 *
 * 用法：wdt_sim <命令> [参数...] [--dev /dev/watchdogN]
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <linux/watchdog.h>

#include "wdt_sim_uapi.h"

/*
 * sysfs 路径拼接的缓冲区，按层分开定义：
 *   DIRBUF  = /sys/class/watchdog/<name>（<name> 最长 255 字节，够用）
 *   PATHBUF = 在上面再拼一层属性名
 * 分开是为了让 gcc 能证明 snprintf 不会截断（否则 -Wformat-truncation 会报）。
 */
#define DIRBUF  320
#define PATHBUF 512

/* 全局 -d/--dev 覆盖自动探测 */
static const char *g_dev;

/* ---------------------------------------------------------------------------
 * 小工具
 * ------------------------------------------------------------------------- */
static void usage(FILE *out)
{
	fprintf(out,
		"用法: wdt_sim <命令> [参数...] [--dev /dev/watchdogN]\n"
		"\n"
		"命令:\n"
		"  list                      列出 /sys/class/watchdog 下所有看门狗（不打开设备）\n"
		"  info                      读 WDIOC_GETSUPPORT：identity / firmware / 能力位\n"
		"  status                    读 WDIOC_GETSTATUS 的状态位\n"
		"  timeout [秒]              不带参数=读超时；带参数=设置超时\n"
		"  timeleft                  读 WDIOC_GETTIMELEFT（剩余秒数）\n"
		"  ping                      喂一次狗（WDIOC_KEEPALIVE）\n"
		"  keepalive [-i 秒] [-d 秒] 按间隔持续喂狗，默认 1 秒一次、共 30 秒\n"
		"  test-timeout [-w 秒]      打开后不喂狗，等它超时（默认等 15 秒）\n"
		"  magic-off                 写 'V' 再 close，演示 MAGICCLOSE 正常关闭\n"
		"  stat                      读自定义 sysfs 统计（pings/timeouts/running 等）\n"
		"\n"
		"选项:\n"
		"  -d, --dev PATH            指定设备节点（默认自动找 name 含 wdt_sim 的那个）\n"
		"  -h, --help                显示本帮助\n"
		"\n"
		"示例:\n"
		"  insmod wdt_sim.ko\n"
		"  wdt_sim list\n"
		"  wdt_sim info\n"
		"  wdt_sim timeout 5\n"
		"  wdt_sim keepalive -i 1 -d 10\n"
		"  wdt_sim test-timeout -w 5     # 不喂狗，5 秒后看 dmesg / 是否重启\n");
}

static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("wdt_sim: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(1);
}

/* 从文件读第一行（去掉换行），失败返回 -1 */
static int read_one_line(const char *path, char *buf, size_t len)
{
	FILE *fp;
	size_t n;

	fp = fopen(path, "r");
	if (!fp)
		return -1;
	if (!fgets(buf, (int)len, fp)) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	n = strlen(buf);
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
	return 0;
}

/*
 * 自动找我们的设备：扫 /sys/class/watchdog/watchdogN/sim_identity。
 * 只读 sysfs、不 open 设备——open 会启动看门狗，误 open 到 dw_wdt
 * 可能会在 close 之前让真狗开始计时，所以探测必须无副作用。
 */
static int find_sim_device(char *dev, size_t len)
{
	DIR *dir;
	struct dirent *de;
	char path[PATHBUF];
	char identity[128];

	dir = opendir(WDT_SIM_CLASS_DIR);
	if (!dir)
		return -1;

	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "watchdog", 8) != 0)
			continue;
		snprintf(path, sizeof(path), "%s/%s/%s",
			 WDT_SIM_CLASS_DIR, de->d_name,
			 WDT_SIM_ATTR_IDENTITY);
		if (read_one_line(path, identity, sizeof(identity)) != 0)
			continue;
		if (strstr(identity, WDT_SIM_IDENTITY) == NULL)
			continue;
		snprintf(dev, len, "%s/%s", WDT_SIM_DEV_PREFIX, de->d_name);
		closedir(dir);
		return 0;
	}

	closedir(dir);
	return -1;
}

/* 找设备失败时用兜底节点，并提示 */
static void resolve_dev(char *dev, size_t len)
{
	if (g_dev) {
		snprintf(dev, len, "%s", g_dev);
		return;
	}
	if (find_sim_device(dev, len) == 0)
		return;

	die("没找到 wdt_sim 设备（先 insmod wdt_sim.ko，或用 --dev 指定）");
}

static int open_dev(const char *dev)
{
	int fd = open(dev, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		die("打开 %s 失败: %s（先 insmod wdt_sim.ko）",
		    dev, strerror(errno));
	return fd;
}

/* magic close：写 'V' 让核心调 ops->stop，再关闭 */
static void magic_close(int fd)
{
	if (write(fd, "V", 1) < 0) {
		/* 不是致命错误，只提示 */
		fprintf(stderr, "wdt_sim: 写 magic 字符失败: %s\n",
			strerror(errno));
	}
	close(fd);
}

/* 把 WDIOF_* 能力位翻译成字符串 */
static void options_to_string(unsigned int options, char *buf, size_t len)
{
	static const struct {
		unsigned int bit;
		const char *name;
	} table[] = {
		{ WDIOF_OVERHEAT,      "OVERHEAT" },
		{ WDIOF_FANFAULT,      "FANFAULT" },
		{ WDIOF_EXTERN1,       "EXTERN1" },
		{ WDIOF_EXTERN2,       "EXTERN2" },
		{ WDIOF_POWERUNDER,    "POWERUNDER" },
		{ WDIOF_CARDRESET,     "CARDRESET" },
		{ WDIOF_POWEROVER,     "POWEROVER" },
		{ WDIOF_SETTIMEOUT,    "SETTIMEOUT" },
		{ WDIOF_MAGICCLOSE,    "MAGICCLOSE" },
		{ WDIOF_PRETIMEOUT,    "PRETIMEOUT" },
		{ WDIOF_ALARMONLY,     "ALARMONLY" },
		{ WDIOF_KEEPALIVEPING, "KEEPALIVEPING" },
	};
	size_t i;
	size_t used = 0;

	buf[0] = '\0';
	for (i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
		if (!(options & table[i].bit))
			continue;
		if (used)
			used += (size_t)snprintf(buf + used, len - used, "|");
		used += (size_t)snprintf(buf + used, len - used, "%s",
					 table[i].name);
		if (used >= len)
			break;
	}
	if (!buf[0])
		snprintf(buf, len, "(none)");
}

/* 读一个 sysfs 属性，失败打印占位符 */
static void print_attr(const char *dir, const char *name)
{
	char path[PATHBUF];
	char val[128];

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	if (read_one_line(path, val, sizeof(val)) == 0)
		printf("  %-14s : %s\n", name, val);
	else
		printf("  %-14s : (读不到)\n", name);
}

/* 由 /dev/watchdogN 得到 /sys/class/watchdog/watchdogN */
static void dev_to_sysfs(const char *dev, char *dir, size_t len)
{
	const char *base = strrchr(dev, '/');
	char name[256];

	base = base ? base + 1 : dev;
	/* 先收进定长 name（最多 255 字节），gcc 才知道后面拼接不会超过 dir 容量 */
	snprintf(name, sizeof(name), "%.*s", (int)sizeof(name) - 1, base);
	snprintf(dir, len, "%s/%s", WDT_SIM_CLASS_DIR, name);
}

/* ---------------------------------------------------------------------------
 * 各命令
 * ------------------------------------------------------------------------- */
static int cmd_list(void)
{
	DIR *dir;
	struct dirent *de;
	char base[DIRBUF];
	char devno[64];
	char path[PATHBUF];
	char idbuf[128];

	dir = opendir(WDT_SIM_CLASS_DIR);
	if (!dir)
		die("打不开 %s: %s", WDT_SIM_CLASS_DIR, strerror(errno));

	printf("%-14s %-8s %s\n", "设备", "dev", "identity");
	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "watchdog", 8) != 0)
			continue;

		snprintf(base, sizeof(base), "%s/%s",
			 WDT_SIM_CLASS_DIR, de->d_name);

		/* /sys/class/watchdog/watchdogN/dev = "主设备号:次设备号" */
		snprintf(path, sizeof(path), "%s/dev", base);
		if (read_one_line(path, devno, sizeof(devno)) != 0)
			snprintf(devno, sizeof(devno), "?");

		/* 我们自己的属性：有它才是 wdt_sim，没有就是别的看门狗 */
		snprintf(path, sizeof(path), "%s/%s", base,
			 WDT_SIM_ATTR_IDENTITY);
		if (read_one_line(path, idbuf, sizeof(idbuf)) != 0)
			snprintf(idbuf, sizeof(idbuf), "(非 wdt_sim)");

		printf("%-14s %-8s %s\n", de->d_name, devno, idbuf);
	}
	closedir(dir);
	return 0;
}

static int cmd_info(const char *dev)
{
	struct watchdog_info info;
	char opts[256];
	int fd;

	fd = open_dev(dev);
	if (ioctl(fd, WDIOC_GETSUPPORT, &info) < 0) {
		int err = errno;

		close(fd);
		die("WDIOC_GETSUPPORT 失败: %s", strerror(err));
	}

	options_to_string(info.options, opts, sizeof(opts));
	printf("设备        : %s\n", dev);
	printf("identity    : %s\n", info.identity);
	printf("firmware    : %u\n", info.firmware_version);
	printf("options     : 0x%08x (%s)\n", info.options, opts);

	magic_close(fd);
	return 0;
}

static int cmd_status(const char *dev)
{
	unsigned int status;
	char opts[256];
	int fd;

	fd = open_dev(dev);
	if (ioctl(fd, WDIOC_GETSTATUS, &status) < 0) {
		int err = errno;

		close(fd);
		die("WDIOC_GETSTATUS 失败: %s", strerror(err));
	}

	options_to_string(status, opts, sizeof(opts));
	printf("status      : 0x%08x (%s)\n", status, opts);

	magic_close(fd);
	return 0;
}

static int cmd_timeout(const char *dev, int argc, char **argv)
{
	unsigned int timeout;
	int fd;

	fd = open_dev(dev);

	if (argc > 0) {
		timeout = (unsigned int)strtoul(argv[0], NULL, 0);
		if (ioctl(fd, WDIOC_SETTIMEOUT, &timeout) < 0) {
			int err = errno;

			magic_close(fd);
			die("WDIOC_SETTIMEOUT %u 失败: %s",
			    timeout, strerror(err));
		}
		printf("已设置超时: %u 秒\n", timeout);
	}

	if (ioctl(fd, WDIOC_GETTIMEOUT, &timeout) < 0) {
		int err = errno;

		magic_close(fd);
		die("WDIOC_GETTIMEOUT 失败: %s", strerror(err));
	}
	printf("当前超时  : %u 秒\n", timeout);

	magic_close(fd);
	return 0;
}

static int cmd_timeleft(const char *dev)
{
	unsigned int left;
	int fd;

	fd = open_dev(dev);
	if (ioctl(fd, WDIOC_GETTIMELEFT, &left) < 0) {
		int err = errno;

		magic_close(fd);
		die("WDIOC_GETTIMELEFT 失败: %s", strerror(err));
	}
	printf("剩余时间  : %u 秒\n", left);

	magic_close(fd);
	return 0;
}

static int cmd_ping(const char *dev)
{
	int fd = open_dev(dev);

	if (ioctl(fd, WDIOC_KEEPALIVE, 0) < 0) {
		int err = errno;

		magic_close(fd);
		die("WDIOC_KEEPALIVE 失败: %s", strerror(err));
	}
	printf("已喂狗（WDIOC_KEEPALIVE）\n");

	magic_close(fd);
	return 0;
}

static int cmd_keepalive(const char *dev, int argc, char **argv)
{
	unsigned int interval = 1;
	unsigned int duration = 30;
	unsigned int timeout;
	unsigned int elapsed;
	int fd;
	int i;

	for (i = 0; i < argc; i++) {
		if ((!strcmp(argv[i], "-i") || !strcmp(argv[i], "--interval")) &&
		    i + 1 < argc)
			interval = (unsigned int)strtoul(argv[++i], NULL, 0);
		else if ((!strcmp(argv[i], "-d") || !strcmp(argv[i], "--duration")) &&
			 i + 1 < argc)
			duration = (unsigned int)strtoul(argv[++i], NULL, 0);
		else
			die("keepalive: 不认识的参数 %s", argv[i]);
	}
	if (interval == 0)
		die("keepalive: 间隔必须大于 0");

	fd = open_dev(dev);

	/* 超时太小时先调大，避免还没喂上就已经超时 */
	if (ioctl(fd, WDIOC_GETTIMEOUT, &timeout) == 0 &&
	    timeout <= interval) {
		timeout = interval * 2 + 1;
		if (ioctl(fd, WDIOC_SETTIMEOUT, &timeout) == 0)
			printf("超时太短，已调到 %u 秒\n", timeout);
	}

	printf("开始喂狗：每 %u 秒一次，共 %u 秒\n", interval, duration);
	for (elapsed = 0; elapsed < duration; elapsed += interval) {
		sleep(interval);
		if (ioctl(fd, WDIOC_KEEPALIVE, 0) < 0) {
			int err = errno;

			magic_close(fd);
			die("喂狗失败: %s", strerror(err));
		}
		printf("  ping %u/%u\n", elapsed + interval, duration);
		fflush(stdout);
	}

	printf("喂狗结束\n");
	magic_close(fd);
	return 0;
}

static int cmd_test_timeout(const char *dev, int argc, char **argv)
{
	unsigned int wait = 15;
	unsigned int timeout;
	unsigned int left;
	unsigned int i;
	int fd;
	int j;

	for (j = 0; j < argc; j++) {
		if ((!strcmp(argv[j], "-w") || !strcmp(argv[j], "--wait")) &&
		    j + 1 < argc)
			wait = (unsigned int)strtoul(argv[++j], NULL, 0);
		else
			die("test-timeout: 不认识的参数 %s", argv[j]);
	}
	if (wait == 0)
		die("test-timeout: 等待时间必须大于 0");

	fd = open_dev(dev);

	timeout = wait;
	if (ioctl(fd, WDIOC_SETTIMEOUT, &timeout) < 0)
		die("设置超时 %u 秒失败: %s", wait, strerror(errno));

	printf("已把超时设为 %u 秒，现在开始不喂狗……\n", timeout);
	printf("（默认 reset_on_timeout=0，只会看到 dmesg 和统计变化；\n");
	printf("  如果 insmod 时带了 reset_on_timeout=1，板子会真的重启！）\n");

	for (i = 0; i < wait + 3; i++) {
		sleep(1);
		if (ioctl(fd, WDIOC_GETTIMELEFT, &left) < 0)
			break;
		printf("  T+%u 秒，剩余 %u 秒\n", i + 1, left);
		fflush(stdout);
		if (left == 0)
			break;
	}

	printf("\n如果驱动超时了，现在应该能看到：\n");
	printf("  dmesg | tail            # 找 \"the dog is barking\"\n");
	printf("  wdt_sim stat            # timeouts 变成 1，expired=1\n");

	/* 超时后设备状态是 expired；这里 close 时不再写 V，让它保持"已咬"的现场 */
	close(fd);
	return 0;
}

static int cmd_magic_off(const char *dev)
{
	int fd = open_dev(dev);

	/* 先 ping 一下证明设备活着，再写 magic 字符关闭 */
	ioctl(fd, WDIOC_KEEPALIVE, 0);
	printf("已喂狗，接着写 'V' 关闭（MAGICCLOSE）……\n");
	if (write(fd, "V", 1) < 0)
		die("写 'V' 失败: %s", strerror(errno));
	close(fd);
	printf("关闭完成；驱动 dmesg 里应该出现 stopped，running 属性变 0\n");
	return 0;
}

static int cmd_stat(void)
{
	char dev[PATHBUF];
	char dir[DIRBUF];
	char path[PATHBUF];
	char idbuf[128];

	resolve_dev(dev, sizeof(dev));
	dev_to_sysfs(dev, dir, sizeof(dir));

	snprintf(path, sizeof(path), "%s/%s", dir, WDT_SIM_ATTR_IDENTITY);
	if (read_one_line(path, idbuf, sizeof(idbuf)) != 0)
		die("%s 下没有 %s（这不是 wdt_sim 设备？）",
		    dir, WDT_SIM_ATTR_IDENTITY);

	printf("设备        : %s\n", dev);
	printf("sysfs       : %s\n", dir);
	print_attr(dir, WDT_SIM_ATTR_IDENTITY);
	print_attr(dir, WDT_SIM_ATTR_RUNNING);
	print_attr(dir, WDT_SIM_ATTR_PINGS);
	print_attr(dir, WDT_SIM_ATTR_TIMEOUTS);
	print_attr(dir, WDT_SIM_ATTR_EXPIRED);
	print_attr(dir, WDT_SIM_ATTR_LAST_PING);
	return 0;
}

/* ---------------------------------------------------------------------------
 * main
 * ------------------------------------------------------------------------- */
int main(int argc, char **argv)
{
	const char *cmd;
	char dev[PATHBUF];
	char *args[64];
	int nargs = 0;
	int cmd_index = -1;
	int i;

	if (argc < 2) {
		usage(stderr);
		return 2;
	}

	/*
	 * 先把全局选项剥出来：
	 *   -d/--dev 允许出现在命令前后，剩下的参数才是命令自己的参数。
	 * 同时记住第一个非选项的位置，它就是命令名。
	 */
	for (i = 1; i < argc; i++) {
		if ((!strcmp(argv[i], "-d") || !strcmp(argv[i], "--dev")) &&
		    i + 1 < argc) {
			g_dev = argv[++i];
			continue;
		}
		if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			usage(stdout);
			return 0;
		}
		if (cmd_index < 0)
			cmd_index = i;
		else if (nargs < (int)(sizeof(args) / sizeof(args[0])))
			args[nargs++] = argv[i];
	}

	if (cmd_index < 0) {
		usage(stderr);
		return 2;
	}
	cmd = argv[cmd_index];

	/* 校验命令名：打错命令时不要先去找设备，否则报错会误导 */
	if (strcmp(cmd, "list") && strcmp(cmd, "info") && strcmp(cmd, "status") &&
	    strcmp(cmd, "timeout") && strcmp(cmd, "timeleft") &&
	    strcmp(cmd, "ping") && strcmp(cmd, "keepalive") &&
	    strcmp(cmd, "test-timeout") && strcmp(cmd, "magic-off") &&
	    strcmp(cmd, "stat")) {
		fprintf(stderr, "wdt_sim: 不认识的命令 \"%s\"\n\n", cmd);
		usage(stderr);
		return 2;
	}

	if (!strcmp(cmd, "list"))
		return cmd_list();

	if (!strcmp(cmd, "stat"))
		return cmd_stat();

	/* 其余命令都需要设备节点 */
	resolve_dev(dev, sizeof(dev));

	if (!strcmp(cmd, "info"))
		return cmd_info(dev);
	if (!strcmp(cmd, "status"))
		return cmd_status(dev);
	if (!strcmp(cmd, "timeout"))
		return cmd_timeout(dev, nargs, args);
	if (!strcmp(cmd, "timeleft"))
		return cmd_timeleft(dev);
	if (!strcmp(cmd, "ping"))
		return cmd_ping(dev);
	if (!strcmp(cmd, "keepalive"))
		return cmd_keepalive(dev, nargs, args);
	if (!strcmp(cmd, "test-timeout"))
		return cmd_test_timeout(dev, nargs, args);
	if (!strcmp(cmd, "magic-off"))
		return cmd_magic_off(dev);

	return 0;
}
