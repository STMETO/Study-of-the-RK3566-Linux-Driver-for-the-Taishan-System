// SPDX-License-Identifier: GPL-2.0
/*
 * vnet_cli.c —— 虚拟网卡驱动 vnet 的用户态管理工具（纯 C，静态编译）
 *
 * ============================================================================
 * 【学习要点：用户态怎么操作网络设备？为什么不是 open("/dev/vnet0")？】
 * ============================================================================
 *   字符设备驱动会在 /dev/ 下建节点，用户态用：
 *       fd = open("/dev/led8", O_RDWR);
 *       ioctl(fd, LED_IOC_SET, &arg);
 *
 *   而网络设备驱动【没有 /dev/ 节点】！用户态管理网卡的标准方式有三种：
 *     1. socket ioctl（本工具演示）：
 *        先随便建一个 UDP 套接字 fd = socket(AF_INET, SOCK_DGRAM, 0)，
 *        把网卡名（如 "vnet0a"）填进 struct ifreq 的 ifr_name 字段，
 *        再调用 ioctl(fd, SIOCGIFFLAGS / SIOCSIFMTU / SIOCETHTOOL, &ifr)。
 *        内核会根据 ifr_name 找到对应的 struct net_device 并回调驱动！
 *     2. sysfs 文件系统（本工具用于枚举网卡与读取标准统计）：
 *        /sys/class/net/<网卡名>/ 下暴露了 address、mtu、operstate、
 *        carrier、statistics/{rx_packets,tx_packets,...} 等只读属性。
 *     3. Netlink（rtnetlink，即 `ip link` / `ip addr` 底层用的协议，适合复杂配置）。
 *
 * 支持子命令：
 *   vnet_cli list                 列出当前系统中所有 vnet* 虚拟网卡
 *   vnet_cli show  <ifname>       查看网卡标志、链路、MAC、MTU 及 ethtool 驱动信息
 *   vnet_cli up    <ifname>       启动网卡（触发驱动 ndo_open）
 *   vnet_cli down  <ifname>       关闭网卡（触发驱动 ndo_stop）
 *   vnet_cli mtu   <ifname> <N>   修改 MTU（触发驱动 ndo_change_mtu）
 *   vnet_cli stats <ifname>       查看标准收发统计 + 驱动 ethtool 扩展计数
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

/*
 * 打开一个用于网络 ioctl 的控制套接字。
 * 注意：这个 socket 不发任何网络包，只是给 ioctl() 提供一个网络子系统句柄。
 */
static int open_net_sock(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	if (fd < 0)
		perror("socket(AF_INET, SOCK_DGRAM)");
	return fd;
}

/* 将网卡名安全填进 struct ifreq（内核就是靠 ifr_name 查找目标 net_device） */
static int init_ifreq(struct ifreq *ifr, const char *ifname)
{
	memset(ifr, 0, sizeof(*ifr));
	if (strlen(ifname) >= IFNAMSIZ) {
		fprintf(stderr, "网卡名过长（最大 %d 字节）: %s\n",
			IFNAMSIZ - 1, ifname);
		return -1;
	}
	strncpy(ifr->ifr_name, ifname, IFNAMSIZ - 1);
	return 0;
}

/* 读取 sysfs 单行文本（去掉末尾换行符），成功返回 0 */
static int read_sysfs_str(const char *path, char *buf, size_t size)
{
	FILE *fp = fopen(path, "r");
	size_t n;

	if (!fp)
		return -1;
	if (!fgets(buf, (int)size, fp)) {
		fclose(fp);
		return -1;
	}
	fclose(fp);

	n = strlen(buf);
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
	return 0;
}

/* 读取 sysfs 中的无符号 64 位整数（例如 statistics/tx_packets） */
static int read_sysfs_u64(const char *ifname, const char *file, uint64_t *out)
{
	char path[256];
	char buf[64];
	char *end = NULL;

	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/%s",
		 ifname, file);
	if (read_sysfs_str(path, buf, sizeof(buf)) < 0)
		return -1;

	errno = 0;
	*out = strtoull(buf, &end, 10);
	if (errno != 0 || end == buf)
		return -1;
	return 0;
}

/* 通过 SIOCETHTOOL 查询 ethtool_drvinfo（触发驱动 vnet_get_drvinfo） */
static int query_drvinfo(int fd, const char *ifname,
			 struct ethtool_drvinfo *info)
{
	struct ifreq ifr;

	if (init_ifreq(&ifr, ifname) < 0)
		return -1;

	memset(info, 0, sizeof(*info));
	info->cmd = ETHTOOL_GDRVINFO;
	ifr.ifr_data = (void *)info;

	if (ioctl(fd, SIOCETHTOOL, &ifr) < 0)
		return -1;
	return 0;
}

/* 通过 SIOCETHTOOL 查询物理链路载波（触发驱动 ethtool_op_get_link） */
static int query_link(int fd, const char *ifname, uint32_t *link_up)
{
	struct ifreq ifr;
	struct ethtool_value ev;

	if (init_ifreq(&ifr, ifname) < 0)
		return -1;

	memset(&ev, 0, sizeof(ev));
	ev.cmd = ETHTOOL_GLINK;
	ifr.ifr_data = (void *)&ev;

	if (ioctl(fd, SIOCETHTOOL, &ifr) < 0)
		return -1;

	*link_up = ev.data;
	return 0;
}

/*
 * 子命令 1：list —— 遍历 /sys/class/net 列出所有 vnet* 虚拟网卡
 */
static int cmd_list(void)
{
	DIR *dir = opendir("/sys/class/net");
	struct dirent *ent;
	int fd, found = 0;

	if (!dir) {
		perror("opendir(/sys/class/net)");
		return 1;
	}

	fd = open_net_sock();
	if (fd < 0) {
		closedir(dir);
		return 1;
	}

	printf("%-10s %-8s %-6s %-18s %-6s %s\n",
	       "IFNAME", "STATE", "LINK", "MAC", "MTU", "INFO");

	while ((ent = readdir(dir)) != NULL) {
		struct ifreq ifr;
		struct ethtool_drvinfo info;
		char mac[32] = "-";
		char path[512];
		uint32_t link = 0;
		int mtu = 0;
		const char *state = "DOWN";

		/* 只筛选以 "vnet" 开头的网卡 */
		if (strncmp(ent->d_name, "vnet", 4) != 0)
			continue;

		found++;

		if (init_ifreq(&ifr, ent->d_name) == 0 &&
		    ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) {
			if (ifr.ifr_flags & IFF_UP)
				state = "UP";
		}

		if (init_ifreq(&ifr, ent->d_name) == 0 &&
		    ioctl(fd, SIOCGIFMTU, &ifr) == 0)
			mtu = ifr.ifr_mtu;

		snprintf(path, sizeof(path), "/sys/class/net/%s/address",
			 ent->d_name);
		read_sysfs_str(path, mac, sizeof(mac));

		query_link(fd, ent->d_name, &link);

		if (query_drvinfo(fd, ent->d_name, &info) == 0) {
			printf("%-10s %-8s %-6s %-18s %-6d %s v%s (%s)\n",
			       ent->d_name, state, link ? "yes" : "no",
			       mac, mtu, info.driver, info.version,
			       info.bus_info);
		} else {
			printf("%-10s %-8s %-6s %-18s %-6d -\n",
			       ent->d_name, state, link ? "yes" : "no",
			       mac, mtu);
		}
	}

	if (!found)
		printf("(未找到 vnet* 网卡，请先 insmod vnet.ko)\n");

	close(fd);
	closedir(dir);
	return 0;
}

/*
 * 子命令 2：show <ifname> —— 演示多种标准网卡查询 ioctl
 */
static int cmd_show(const char *ifname)
{
	struct ifreq ifr;
	struct ethtool_drvinfo info;
	uint32_t link = 0;
	int fd;

	fd = open_net_sock();
	if (fd < 0)
		return 1;

	/* 1. SIOCGIFFLAGS：读取网卡标志位（IFF_UP / IFF_RUNNING / IFF_BROADCAST 等） */
	if (init_ifreq(&ifr, ifname) < 0 || ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
		perror("ioctl(SIOCGIFFLAGS)");
		close(fd);
		return 1;
	}

	printf("网卡名称 : %s\n", ifname);
	printf("管理状态 : %s (flags=0x%x%s%s)\n",
	       (ifr.ifr_flags & IFF_UP) ? "UP" : "DOWN",
	       (unsigned int)(unsigned short)ifr.ifr_flags,
	       (ifr.ifr_flags & IFF_RUNNING) ? " RUNNING" : "",
	       (ifr.ifr_flags & IFF_BROADCAST) ? " BROADCAST" : "");

	/* 2. SIOCGIFHWADDR：读取 6 字节以太网 MAC 地址 */
	if (init_ifreq(&ifr, ifname) == 0 &&
	    ioctl(fd, SIOCGIFHWADDR, &ifr) == 0) {
		const unsigned char *m = (const unsigned char *)ifr.ifr_hwaddr.sa_data;

		printf("MAC 地址 : %02x:%02x:%02x:%02x:%02x:%02x\n",
		       m[0], m[1], m[2], m[3], m[4], m[5]);
	}

	/* 3. SIOCGIFMTU：读取当前 MTU */
	if (init_ifreq(&ifr, ifname) == 0 &&
	    ioctl(fd, SIOCGIFMTU, &ifr) == 0) {
		printf("当前 MTU : %d\n", ifr.ifr_mtu);
	}

	/* 4. SIOCETHTOOL (ETHTOOL_GLINK)：读取物理载波状态 */
	if (query_link(fd, ifname, &link) == 0)
		printf("链路连通 : %s\n", link ? "yes (对端已 UP)" : "no (本端或对端未 UP)");

	/* 5. SIOCETHTOOL (ETHTOOL_GDRVINFO)：读取驱动名、版本、对端信息 */
	if (query_drvinfo(fd, ifname, &info) == 0) {
		printf("驱动名称 : %s (版本 %s)\n", info.driver, info.version);
		printf("配对信息 : %s\n", info.bus_info);
	}

	close(fd);
	return 0;
}

/*
 * 子命令 3 & 4：up / down <ifname> —— 读-改-写 IFF_UP 标志位
 * 置位 IFF_UP 会让内核回调驱动的 ndo_open()；清零则会回调 ndo_stop()。
 */
static int cmd_set_up(const char *ifname, int up)
{
	struct ifreq ifr;
	int fd;

	fd = open_net_sock();
	if (fd < 0)
		return 1;

	if (init_ifreq(&ifr, ifname) < 0 || ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
		perror("ioctl(SIOCGIFFLAGS)");
		close(fd);
		return 1;
	}

	if (up)
		ifr.ifr_flags |= IFF_UP;
	else
		ifr.ifr_flags &= ~IFF_UP;

	if (ioctl(fd, SIOCSIFFLAGS, &ifr) < 0) {
		perror("ioctl(SIOCSIFFLAGS)");
		close(fd);
		return 1;
	}

	printf("%s 已切换为 %s\n", ifname, up ? "UP" : "DOWN");
	close(fd);
	return 0;
}

/*
 * 子命令 5：mtu <ifname> <val> —— 通过 SIOCSIFMTU 修改网卡 MTU
 * 内核会先校验 min_mtu <= val <= max_mtu，再调用驱动的 ndo_change_mtu()。
 */
static int cmd_set_mtu(const char *ifname, const char *val_str)
{
	struct ifreq ifr;
	char *end = NULL;
	long mtu;
	int fd;

	errno = 0;
	mtu = strtol(val_str, &end, 10);
	if (errno != 0 || end == val_str || *end != '\0' || mtu <= 0) {
		fprintf(stderr, "无效的 MTU 数值: %s\n", val_str);
		return 1;
	}

	fd = open_net_sock();
	if (fd < 0)
		return 1;

	if (init_ifreq(&ifr, ifname) < 0) {
		close(fd);
		return 1;
	}

	ifr.ifr_mtu = (int)mtu;
	if (ioctl(fd, SIOCSIFMTU, &ifr) < 0) {
		perror("ioctl(SIOCSIFMTU)");
		close(fd);
		return 1;
	}

	printf("%s 的 MTU 已设置为 %ld\n", ifname, mtu);
	close(fd);
	return 0;
}

/*
 * 通过 SIOCETHTOOL 三步法读取驱动自定义统计项（等价于 `ethtool -S <ifname>`）：
 *   1. ETHTOOL_GDRVINFO 取 n_stats（自定义统计项个数）
 *   2. ETHTOOL_GSTRINGS 取每一项的字符串名称（每项固定 ETH_GSTRING_LEN=32 字节）
 *   3. ETHTOOL_GSTATS   取每一项对应的 u64 数值
 */
static void print_ethtool_stats(int fd, const char *ifname)
{
	struct ethtool_drvinfo info;
	struct ethtool_gstrings *strings = NULL;
	struct ethtool_stats *stats = NULL;
	struct ifreq ifr;
	uint32_t i, n;

	if (query_drvinfo(fd, ifname, &info) < 0 || info.n_stats == 0)
		return;

	n = info.n_stats;
	strings = calloc(1, sizeof(*strings) + (size_t)n * ETH_GSTRING_LEN);
	stats   = calloc(1, sizeof(*stats) + (size_t)n * sizeof(uint64_t));
	if (!strings || !stats)
		goto out;

	strings->cmd = ETHTOOL_GSTRINGS;
	strings->string_set = ETH_SS_STATS;
	strings->len = n;
	if (init_ifreq(&ifr, ifname) < 0)
		goto out;
	ifr.ifr_data = (void *)strings;
	if (ioctl(fd, SIOCETHTOOL, &ifr) < 0)
		goto out;

	stats->cmd = ETHTOOL_GSTATS;
	stats->n_stats = n;
	if (init_ifreq(&ifr, ifname) < 0)
		goto out;
	ifr.ifr_data = (void *)stats;
	if (ioctl(fd, SIOCETHTOOL, &ifr) < 0)
		goto out;

	printf("\n[驱动 ethtool 扩展计数]\n");
	for (i = 0; i < n; i++) {
		printf("  %-18.*s : %llu\n",
		       ETH_GSTRING_LEN,
		       (const char *)&strings->data[i * ETH_GSTRING_LEN],
		       (unsigned long long)stats->data[i]);
	}

out:
	free(strings);
	free(stats);
}

/*
 * 子命令 6：stats <ifname> —— 显示标准收发计数 + 驱动内部 NAPI/队列计数
 */
static int cmd_stats(const char *ifname)
{
	uint64_t tx_pkts = 0, tx_bytes = 0, tx_drop = 0;
	uint64_t rx_pkts = 0, rx_bytes = 0, rx_drop = 0;
	int fd;

	if (read_sysfs_u64(ifname, "tx_packets", &tx_pkts) < 0) {
		fprintf(stderr, "无法读取 %s 的统计信息（网卡不存在？）\n", ifname);
		return 1;
	}
	read_sysfs_u64(ifname, "tx_bytes",   &tx_bytes);
	read_sysfs_u64(ifname, "tx_dropped", &tx_drop);
	read_sysfs_u64(ifname, "rx_packets", &rx_pkts);
	read_sysfs_u64(ifname, "rx_bytes",   &rx_bytes);
	read_sysfs_u64(ifname, "rx_dropped", &rx_drop);

	printf("=== %s 统计信息 ===\n", ifname);
	printf("[标准网络统计 (/sys/class/net/%s/statistics)]\n", ifname);
	printf("  TX: packets=%-8llu bytes=%-10llu dropped=%llu\n",
	       (unsigned long long)tx_pkts,
	       (unsigned long long)tx_bytes,
	       (unsigned long long)tx_drop);
	printf("  RX: packets=%-8llu bytes=%-10llu dropped=%llu\n",
	       (unsigned long long)rx_pkts,
	       (unsigned long long)rx_bytes,
	       (unsigned long long)rx_drop);

	fd = open_net_sock();
	if (fd >= 0) {
		print_ethtool_stats(fd, ifname);
		close(fd);
	}
	return 0;
}

static void usage(const char *prog)
{
	printf("vnet_cli —— 虚拟网卡驱动 vnet 用户态管理工具\n\n"
	       "用法:\n"
	       "  %s list                   列出所有 vnet* 虚拟网卡\n"
	       "  %s show  <ifname>         查看状态、MAC、MTU、链路与驱动信息\n"
	       "  %s up    <ifname>         启用网卡 (触发 ndo_open)\n"
	       "  %s down  <ifname>         关闭网卡 (触发 ndo_stop)\n"
	       "  %s mtu   <ifname> <val>   修改 MTU (触发 ndo_change_mtu)\n"
	       "  %s stats <ifname>         查看收发统计与 NAPI/流控计数\n",
	       prog, prog, prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
	if (argc < 2 || strcmp(argv[1], "-h") == 0 ||
	    strcmp(argv[1], "--help") == 0) {
		usage(argv[0]);
		return 0;
	}

	if (strcmp(argv[1], "list") == 0)
		return cmd_list();

	if (strcmp(argv[1], "show") == 0 && argc == 3)
		return cmd_show(argv[2]);

	if (strcmp(argv[1], "up") == 0 && argc == 3)
		return cmd_set_up(argv[2], 1);

	if (strcmp(argv[1], "down") == 0 && argc == 3)
		return cmd_set_up(argv[2], 0);

	if (strcmp(argv[1], "mtu") == 0 && argc == 4)
		return cmd_set_mtu(argv[2], argv[3]);

	if (strcmp(argv[1], "stats") == 0 && argc == 3)
		return cmd_stats(argv[2]);

	fprintf(stderr, "参数错误！\n\n");
	usage(argv[0]);
	return 1;
}
