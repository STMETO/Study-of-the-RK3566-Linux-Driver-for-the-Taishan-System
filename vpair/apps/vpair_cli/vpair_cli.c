// SPDX-License-Identifier: GPL-2.0
/*
 * vpair_cli.c —— vpair 虚拟网卡的命令行小工具
 *
 * 为什么网卡驱动需要 CLI？
 *   字符设备的应用层靠 /dev 节点，网卡设备的“应用层”是内核自带的
 *   网络栈：ip / ping / tcpdump / ethtool 都能直接用。这个 CLI 只是
 *   把最常用的一小部分操作（看状态、改 MTU、开关、看 ethtool 信息）
 *   包起来，方便验证驱动，也演示用户态是怎么和 netdev 打交道的：
 *     - ioctl(SIOCGIFCONF / SIOCGIFFLAGS / SIOCSIFMTU)  -> 网卡属性
 *     - /sys/class/net/<if>/statistics/...             -> 统计
 *     - ioctl(SIOCETHTOOL)                              -> ethtool_ops
 *
 * 编译：交叉 gcc -O2 -Wall -Wextra -static -s -o vpair_cli vpair_cli.c
 * 用法：vpair_cli <命令> [参数]
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <limits.h>

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <net/if.h>
#include <netinet/in.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>

#define PATHBUF	(PATH_MAX + 64)

static int die_errno(const char *what)
{
	fprintf(stderr, "%s: %s\n", what, strerror(errno));
	return 1;
}

/* ------------------------------ 小工具 ------------------------------ */

static int open_sock(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	if (fd < 0)
		die_errno("socket");
	return fd;
}

/* 读 sysfs 里的一个整数值；读不到返回 -1 */
static long read_sysfs_long(const char *ifname, const char *attr)
{
	char path[PATHBUF];
	char buf[64] = {0};
	FILE *fp;

	snprintf(path, sizeof(path), "/sys/class/net/%s/%s", ifname, attr);
	fp = fopen(path, "r");
	if (!fp)
		return -1;
	if (!fgets(buf, sizeof(buf), fp)) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	return strtol(buf, NULL, 0);
}

/* 读字符串（MAC 地址、operstate 之类），去掉行尾换行 */
static const char *read_sysfs_str(const char *ifname, const char *attr,
				  char *out, size_t outlen)
{
	char path[PATHBUF];
	FILE *fp;

	snprintf(path, sizeof(path), "/sys/class/net/%s/%s", ifname, attr);
	fp = fopen(path, "r");
	if (!fp) {
		snprintf(out, outlen, "-");
		return out;
	}
	if (!fgets(out, outlen, fp))
		snprintf(out, outlen, "-");
	fclose(fp);
	out[strcspn(out, "\n")] = '\0';
	return out;
}

static void print_stat_line(const char *ifname)
{
	static const char *const attrs[] = {
		"rx_packets", "rx_bytes", "rx_errors", "rx_dropped",
		"tx_packets", "tx_bytes", "tx_errors", "tx_dropped",
	};
	size_t i;

	for (i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
		long v = read_sysfs_long(ifname, attrs[i]);

		printf("    %-12s %ld\n", attrs[i], v);
	}
}

/* ------------------------------ 命令 ------------------------------ */

/* 列出所有 vpair 网卡 */
static int cmd_list(void)
{
	struct dirent *de;
	DIR *dir;
	int n = 0;

	dir = opendir("/sys/class/net");
	if (!dir)
		return die_errno("opendir /sys/class/net");

	printf("%-12s %-8s %-6s %-18s %-12s %-12s\n",
	       "IFACE", "STATE", "MTU", "MAC", "RX_PKTS", "TX_PKTS");

	while ((de = readdir(dir)) != NULL) {
		char mac[32], state[32];

		if (strncmp(de->d_name, "vpair", 5) != 0)
			continue;

		read_sysfs_str(de->d_name, "address", mac, sizeof(mac));
		read_sysfs_str(de->d_name, "operstate", state, sizeof(state));
		printf("%-12s %-8s %-6ld %-18s %-12ld %-12ld\n",
		       de->d_name, state,
		       read_sysfs_long(de->d_name, "mtu"), mac,
		       read_sysfs_long(de->d_name, "statistics/rx_packets"),
		       read_sysfs_long(de->d_name, "statistics/tx_packets"));
		n++;
	}
	closedir(dir);

	if (!n)
		printf("\n（没有找到 vpair 网卡：insmod vpair.ko 或挂 overlay 了吗？）\n");
	return 0;
}

/* 详细状态：flags + 统计 */
static int cmd_show(const char *ifname)
{
	struct ifreq ifr;
	int fd = open_sock();
	char mac[32], state[32];

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
		close(fd);
		return die_errno("SIOCGIFFLAGS");
	}

	read_sysfs_str(ifname, "address", mac, sizeof(mac));
	read_sysfs_str(ifname, "operstate", state, sizeof(state));

	printf("网卡        : %s\n", ifname);
	printf("状态        : %s (%s)\n", state,
	       (ifr.ifr_flags & IFF_UP) ? "UP" : "DOWN");
	printf("运行/链路   : %s\n",
	       (ifr.ifr_flags & IFF_RUNNING) ? "running" : "stopped");
	printf("MTU         : %ld\n", read_sysfs_long(ifname, "mtu"));
	printf("MAC         : %s\n", mac);
	printf("统计:\n");
	print_stat_line(ifname);

	close(fd);
	return 0;
}

static int cmd_up_down(const char *ifname, int up)
{
	struct ifreq ifr;
	int fd = open_sock();
	int ret = 0;

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);
	if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
		ret = die_errno("SIOCGIFFLAGS");
		goto out;
	}

	if (up)
		ifr.ifr_flags |= IFF_UP;
	else
		ifr.ifr_flags &= ~IFF_UP;

	if (ioctl(fd, SIOCSIFFLAGS, &ifr) < 0) {
		ret = die_errno("SIOCSIFFLAGS");
		goto out;
	}

	/* 等内核把 operstate 刷新一下，方便紧接着观察 */
	usleep(100 * 1000);
	printf("%s: %s\n", ifname, up ? "up" : "down");
out:
	close(fd);
	return ret;
}

static int cmd_mtu(const char *ifname, int mtu)
{
	struct ifreq ifr;
	int fd = open_sock();
	int ret = 0;

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);
	ifr.ifr_mtu = mtu;

	if (ioctl(fd, SIOCSIFMTU, &ifr) < 0) {
		ret = die_errno("SIOCSIFMTU");
		goto out;
	}

	printf("%s: mtu = %d\n", ifname, mtu);
out:
	close(fd);
	return ret;
}

/* ethtool：GLINK + GDRVINFO，验证驱动里的 ethtool_ops 真的被调到 */
static int cmd_link(const char *ifname)
{
	struct ethtool_value eval;
	struct ethtool_drvinfo drvinfo;
	struct ifreq ifr;
	int fd = open_sock();
	int ret = 0;

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);

	/* 驱动信息：driver/version/bus_info 来自 vpair_get_drvinfo() */
	memset(&drvinfo, 0, sizeof(drvinfo));
	drvinfo.cmd = ETHTOOL_GDRVINFO;
	ifr.ifr_data = (void *)&drvinfo;
	if (ioctl(fd, SIOCETHTOOL, &ifr) < 0) {
		ret = die_errno("SIOCETHTOOL GDRVINFO");
		goto out;
	}
	printf("%s: driver=%s version=%s bus=%s\n",
	       ifname, drvinfo.driver, drvinfo.version, drvinfo.bus_info);

	/* 链路状态：来自 vpair_get_link() */
	memset(&eval, 0, sizeof(eval));
	eval.cmd = ETHTOOL_GLINK;
	ifr.ifr_data = (void *)&eval;
	if (ioctl(fd, SIOCETHTOOL, &ifr) < 0) {
		ret = die_errno("SIOCETHTOOL GLINK");
		goto out;
	}
	printf("%s: link %s\n", ifname, eval.data ? "up" : "down");
out:
	close(fd);
	return ret;
}

/* ------------------------------ 入口 ------------------------------ */

static void usage(const char *prog)
{
	printf("用法: %s <命令> [参数]\n\n", prog);
	printf("命令:\n");
	printf("  list                列出所有 vpair 网卡\n");
	printf("  show <iface>        显示网卡状态与统计\n");
	printf("  up <iface>          启用网卡（ip link set up）\n");
	printf("  down <iface>        停用网卡（ip link set down）\n");
	printf("  mtu <iface> <n>     设置 MTU\n");
	printf("  link <iface>        用 ethtool ioctl 看驱动/链路信息\n");
	printf("  stats <iface>       打印 /sys 统计\n\n");
	printf("例: %s list\n", prog);
	printf("    %s up vpair0a && %s show vpair0a\n", prog, prog);
}

int main(int argc, char **argv)
{
	if (argc > 0 && !argv[0])
		argv[0] = "vpair_cli";

	if (argc < 2) {
		usage(argv[0]);
		return 2;
	}

	if (!strcmp(argv[1], "list"))
		return cmd_list();

	/* 先判断命令名对不对，再判断参数够不够，这样未知命令的提示更准确 */
	if (strcmp(argv[1], "show") && strcmp(argv[1], "up") &&
	    strcmp(argv[1], "down") && strcmp(argv[1], "link") &&
	    strcmp(argv[1], "stats") && strcmp(argv[1], "mtu")) {
		fprintf(stderr, "不认识的命令: %s\n", argv[1]);
		usage(argv[0]);
		return 2;
	}

	if (argc < 3) {
		fprintf(stderr, "缺少网卡名，试 %s list\n", argv[0]);
		return 2;
	}

	if (!strcmp(argv[1], "show"))
		return cmd_show(argv[2]);
	if (!strcmp(argv[1], "up"))
		return cmd_up_down(argv[2], 1);
	if (!strcmp(argv[1], "down"))
		return cmd_up_down(argv[2], 0);
	if (!strcmp(argv[1], "link"))
		return cmd_link(argv[2]);
	if (!strcmp(argv[1], "stats")) {
		printf("%s:\n", argv[2]);
		print_stat_line(argv[2]);
		return 0;
	}
	if (!strcmp(argv[1], "mtu")) {
		if (argc < 4) {
			fprintf(stderr, "用法: %s mtu <iface> <n>\n", argv[0]);
			return 2;
		}
		return cmd_mtu(argv[2], atoi(argv[3]));
	}

	fprintf(stderr, "不认识的命令: %s\n", argv[1]);
	usage(argv[0]);
	return 2;
}
