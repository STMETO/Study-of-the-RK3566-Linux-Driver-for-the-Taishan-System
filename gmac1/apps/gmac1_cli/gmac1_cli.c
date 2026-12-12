// SPDX-License-Identifier: GPL-2.0
/*
 * gmac1_cli.c —— 真实以太网网卡 & MDIO PHY 诊断工具（纯 C，静态编译）
 *
 * ============================================================================
 * 【学习要点：用户态怎么直接与真实网卡驱动（含 MDIO/PHY）对话？】
 * ============================================================================
 *   本工具演示真实以太网驱动最常用的三套标准内核接口：
 *     1. 基础网卡 ioctl（SIOCGIFFLAGS / SIOCGIFHWADDR / SIOCGIFMTU）
 *     2. ethtool ioctl（SIOCETHTOOL）：
 *        - ETHTOOL_GDRVINFO    -> 回调驱动 ethtool_ops.get_drvinfo
 *        - ETHTOOL_GLINK       -> 回调驱动 ethtool_ops.get_link
 *        - ETHTOOL_GRINGPARAM  -> 回调驱动 ethtool_ops.get_ringparam（看 DMA 环大小！）
 *        - ETHTOOL_GSTATS      -> 回调驱动 ethtool_ops.get_ethtool_stats
 *     3. MII/MDIO ioctl（SIOCGMIIPHY / SIOCGMIIREG / SIOCSMIIREG）：
 *        -> 回调驱动 net_device_ops.ndo_eth_ioctl -> phy_mii_ioctl()
 *        -> 最终调用驱动的 mii_bus.read / write 读写板载 RTL8211F PHY 寄存器！
 *
 * 【小技巧】：
 *   哪怕你不加载 gmac1.ko，也可以直接在泰山派板子上执行：
 *     gmac1_cli info eth0
 *     gmac1_cli phy-dump eth0
 *   亲眼读出板载 RTL8211F 的 PHY ID（0x001c / 0xc916）与实时协商状态！
 */

#define _GNU_SOURCE
#include <errno.h>
#include <linux/ethtool.h>
#include <linux/mii.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int open_net_sock(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	if (fd < 0)
		perror("socket(AF_INET, SOCK_DGRAM)");
	return fd;
}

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

static int read_sysfs_u64(const char *ifname, const char *file, uint64_t *out)
{
	char path[256];
	char buf[64];
	char *end = NULL;
	FILE *fp;

	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/%s",
		 ifname, file);
	fp = fopen(path, "r");
	if (!fp)
		return -1;
	if (!fgets(buf, sizeof(buf), fp)) {
		fclose(fp);
		return -1;
	}
	fclose(fp);

	errno = 0;
	*out = strtoull(buf, &end, 10);
	return (errno == 0 && end != buf) ? 0 : -1;
}

/* 通过 SIOCGMIIPHY + SIOCGMIIREG 读取指定 PHY 寄存器（16 位） */
static int mii_read_reg(int fd, const char *ifname, uint16_t reg,
			uint16_t *phy_id_out, uint16_t *val_out)
{
	struct ifreq ifr;
	struct mii_ioctl_data *mii;

	if (init_ifreq(&ifr, ifname) < 0)
		return -1;

	/* 先查询该网卡绑定的 PHY 地址（泰山派 RTL8211F 为 0） */
	if (ioctl(fd, SIOCGMIIPHY, &ifr) < 0) {
		perror("ioctl(SIOCGMIIPHY)");
		return -1;
	}

	mii = (struct mii_ioctl_data *)&ifr.ifr_data;
	if (phy_id_out)
		*phy_id_out = mii->phy_id;

	/* 再读取指定寄存器编号（0x00 ~ 0x1f） */
	mii->reg_num = reg;
	if (ioctl(fd, SIOCGMIIREG, &ifr) < 0) {
		perror("ioctl(SIOCGMIIREG)");
		return -1;
	}

	*val_out = mii->val_out;
	return 0;
}

/*
 * 子命令 1：info <ifname> —— 查看驱动信息、MAC、链路、DMA Ring 参数
 */
static int cmd_info(const char *ifname)
{
	struct ifreq ifr;
	struct ethtool_drvinfo info;
	struct ethtool_value link;
	struct ethtool_ringparam ring;
	int fd;

	fd = open_net_sock();
	if (fd < 0)
		return 1;

	if (init_ifreq(&ifr, ifname) < 0 || ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
		perror("ioctl(SIOCGIFFLAGS)");
		close(fd);
		return 1;
	}

	printf("=== 网卡 %s 概览 ===\n", ifname);
	printf("管理状态 : %s (flags=0x%x%s%s)\n",
	       (ifr.ifr_flags & IFF_UP) ? "UP" : "DOWN",
	       (unsigned int)(unsigned short)ifr.ifr_flags,
	       (ifr.ifr_flags & IFF_RUNNING) ? " RUNNING" : "",
	       (ifr.ifr_flags & IFF_PROMISC) ? " PROMISC" : "");

	if (init_ifreq(&ifr, ifname) == 0 &&
	    ioctl(fd, SIOCGIFHWADDR, &ifr) == 0) {
		const unsigned char *m = (const unsigned char *)ifr.ifr_hwaddr.sa_data;

		printf("MAC 地址 : %02x:%02x:%02x:%02x:%02x:%02x\n",
		       m[0], m[1], m[2], m[3], m[4], m[5]);
	}

	if (init_ifreq(&ifr, ifname) == 0 &&
	    ioctl(fd, SIOCGIFMTU, &ifr) == 0)
		printf("当前 MTU : %d\n", ifr.ifr_mtu);

	memset(&link, 0, sizeof(link));
	link.cmd = ETHTOOL_GLINK;
	if (init_ifreq(&ifr, ifname) == 0) {
		ifr.ifr_data = (void *)&link;
		if (ioctl(fd, SIOCETHTOOL, &ifr) == 0)
			printf("物理链路 : %s\n", link.data ? "UP (Link detected)" : "DOWN");
	}

	memset(&info, 0, sizeof(info));
	info.cmd = ETHTOOL_GDRVINFO;
	if (init_ifreq(&ifr, ifname) == 0) {
		ifr.ifr_data = (void *)&info;
		if (ioctl(fd, SIOCETHTOOL, &ifr) == 0) {
			printf("驱动名称 : %s (版本 %s)\n", info.driver, info.version);
			printf("总线设备 : %s\n", info.bus_info);
		}
	}

	/* 查询硬件 DMA 描述符环大小（触发驱动 get_ringparam） */
	memset(&ring, 0, sizeof(ring));
	ring.cmd = ETHTOOL_GRINGPARAM;
	if (init_ifreq(&ifr, ifname) == 0) {
		ifr.ifr_data = (void *)&ring;
		if (ioctl(fd, SIOCETHTOOL, &ifr) == 0) {
			printf("DMA 环长 : TX=%u (max %u), RX=%u (max %u)\n",
			       ring.tx_pending, ring.tx_max_pending,
			       ring.rx_pending, ring.rx_max_pending);
		}
	}

	close(fd);
	return 0;
}

/*
 * 子命令 2：stats <ifname> —— 查看标准收发统计 + 驱动 ethtool 扩展计数
 */
static int cmd_stats(const char *ifname)
{
	uint64_t tx_p = 0, tx_b = 0, tx_e = 0, tx_d = 0;
	uint64_t rx_p = 0, rx_b = 0, rx_e = 0, rx_d = 0;
	struct ethtool_drvinfo info;
	struct ethtool_gstrings *strings = NULL;
	struct ethtool_stats *stats = NULL;
	struct ifreq ifr;
	uint32_t i, n;
	int fd;

	if (read_sysfs_u64(ifname, "tx_packets", &tx_p) < 0) {
		fprintf(stderr, "无法读取网卡 %s 的统计信息\n", ifname);
		return 1;
	}
	read_sysfs_u64(ifname, "tx_bytes",   &tx_b);
	read_sysfs_u64(ifname, "tx_errors",  &tx_e);
	read_sysfs_u64(ifname, "tx_dropped", &tx_d);
	read_sysfs_u64(ifname, "rx_packets", &rx_p);
	read_sysfs_u64(ifname, "rx_bytes",   &rx_b);
	read_sysfs_u64(ifname, "rx_errors",  &rx_e);
	read_sysfs_u64(ifname, "rx_dropped", &rx_d);

	printf("=== %s 收发统计 ===\n", ifname);
	printf("  TX: packets=%-8llu bytes=%-10llu errors=%-4llu dropped=%llu\n",
	       (unsigned long long)tx_p, (unsigned long long)tx_b,
	       (unsigned long long)tx_e, (unsigned long long)tx_d);
	printf("  RX: packets=%-8llu bytes=%-10llu errors=%-4llu dropped=%llu\n",
	       (unsigned long long)rx_p, (unsigned long long)rx_b,
	       (unsigned long long)rx_e, (unsigned long long)rx_d);

	fd = open_net_sock();
	if (fd < 0)
		return 0;

	memset(&info, 0, sizeof(info));
	info.cmd = ETHTOOL_GDRVINFO;
	if (init_ifreq(&ifr, ifname) < 0)
		goto out;
	ifr.ifr_data = (void *)&info;
	if (ioctl(fd, SIOCETHTOOL, &ifr) < 0 || info.n_stats == 0)
		goto out;

	n = info.n_stats;
	strings = calloc(1, sizeof(*strings) + (size_t)n * ETH_GSTRING_LEN);
	stats   = calloc(1, sizeof(*stats) + (size_t)n * sizeof(uint64_t));
	if (!strings || !stats)
		goto out;

	strings->cmd = ETHTOOL_GSTRINGS;
	strings->string_set = ETH_SS_STATS;
	strings->len = n;
	init_ifreq(&ifr, ifname);
	ifr.ifr_data = (void *)strings;
	if (ioctl(fd, SIOCETHTOOL, &ifr) < 0)
		goto out;

	stats->cmd = ETHTOOL_GSTATS;
	stats->n_stats = n;
	init_ifreq(&ifr, ifname);
	ifr.ifr_data = (void *)stats;
	if (ioctl(fd, SIOCETHTOOL, &ifr) < 0)
		goto out;

	printf("\n[驱动 ethtool 扩展统计（共 %u 项，前 16 项）]\n", n);
	for (i = 0; i < n && i < 16; i++) {
		printf("  %-24.*s : %llu\n",
		       ETH_GSTRING_LEN,
		       (const char *)&strings->data[i * ETH_GSTRING_LEN],
		       (unsigned long long)stats->data[i]);
	}

out:
	free(strings);
	free(stats);
	close(fd);
	return 0;
}

/*
 * 子命令 3：phy-read <ifname> <reg> —— 读单个 IEEE 802.3 Clause 22 PHY 寄存器
 */
static int cmd_phy_read(const char *ifname, const char *reg_str)
{
	char *end = NULL;
	unsigned long reg;
	uint16_t phy_id = 0, val = 0;
	int fd;

	errno = 0;
	reg = strtoul(reg_str, &end, 0);
	if (errno != 0 || end == reg_str || *end != '\0' || reg > 31) {
		fprintf(stderr, "无效的 Clause 22 寄存器号（范围 0~31）: %s\n", reg_str);
		return 1;
	}

	fd = open_net_sock();
	if (fd < 0)
		return 1;

	if (mii_read_reg(fd, ifname, (uint16_t)reg, &phy_id, &val) < 0) {
		close(fd);
		return 1;
	}

	printf("%s (phy@%u) reg[0x%02lx] = 0x%04x\n", ifname, phy_id, reg, val);
	close(fd);
	return 0;
}

/*
 * 子命令 4：phy-dump <ifname> —— 读取标准 PHY 寄存器 0x00~0x05 并解码含义
 */
static int cmd_phy_dump(const char *ifname)
{
	static const char * const names[6] = {
		"BMCR   (基本控制寄存器)",
		"BMSR   (基本状态寄存器)",
		"PHYSID1(PHY ID 高 16 位)",
		"PHYSID2(PHY ID 低 16 位)",
		"ADVERT (本端自协商能力)",
		"LPA    (对端自协商能力)",
	};
	uint16_t phy_id = 0, regs[6] = {0};
	int fd, i;

	fd = open_net_sock();
	if (fd < 0)
		return 1;

	for (i = 0; i < 6; i++) {
		if (mii_read_reg(fd, ifname, (uint16_t)i, &phy_id, &regs[i]) < 0) {
			close(fd);
			return 1;
		}
	}
	close(fd);

	printf("=== %s 外挂 PHY (MDIO addr=%u) 标准寄存器 ===\n", ifname, phy_id);
	for (i = 0; i < 6; i++)
		printf("  reg[0x%02x] %-28s = 0x%04x\n", i, names[i], regs[i]);

	printf("\n解码摘要：\n");
	printf("  PHY 32-bit ID : 0x%04x%04x%s\n",
	       regs[2], regs[3],
	       (regs[2] == 0x001c && (regs[3] & 0xfff0) == 0xc910)
		       ? " (Realtek RTL8211F)" : "");
	printf("  链路状态(BMSR): Link=%s, AutoNeg=%s\n",
	       (regs[1] & BMSR_LSTATUS) ? "UP" : "DOWN",
	       (regs[1] & BMSR_ANEGCOMPLETE) ? "Done" : "InProgress");
	return 0;
}

/*
 * 子命令 5：phy-write <ifname> <reg> <val> —— 写 PHY 寄存器（演示 SIOCSMIIREG）
 */
static int cmd_phy_write(const char *ifname, const char *reg_str,
			 const char *val_str)
{
	struct ifreq ifr;
	struct mii_ioctl_data *mii;
	char *end = NULL;
	unsigned long reg, val;
	int fd;

	reg = strtoul(reg_str, &end, 0);
	if (end == reg_str || *end != '\0' || reg > 31) {
		fprintf(stderr, "无效的寄存器号（0~31）: %s\n", reg_str);
		return 1;
	}
	val = strtoul(val_str, &end, 0);
	if (end == val_str || *end != '\0' || val > 0xffff) {
		fprintf(stderr, "无效的 16 位写入值: %s\n", val_str);
		return 1;
	}

	fd = open_net_sock();
	if (fd < 0)
		return 1;

	if (init_ifreq(&ifr, ifname) < 0 || ioctl(fd, SIOCGMIIPHY, &ifr) < 0) {
		perror("ioctl(SIOCGMIIPHY)");
		close(fd);
		return 1;
	}

	mii = (struct mii_ioctl_data *)&ifr.ifr_data;
	mii->reg_num = (uint16_t)reg;
	mii->val_in  = (uint16_t)val;
	if (ioctl(fd, SIOCSMIIREG, &ifr) < 0) {
		perror("ioctl(SIOCSMIIREG)");
		close(fd);
		return 1;
	}

	printf("已写入 %s (phy@%u) reg[0x%02lx] = 0x%04lx\n",
	       ifname, mii->phy_id, reg, val);
	close(fd);
	return 0;
}

static void usage(const char *prog)
{
	printf("gmac1_cli —— 泰山派 RK3566 真实以太网网卡 & PHY 诊断工具\n\n"
	       "用法:\n"
	       "  %s info      <ifname>               查看驱动、MAC、链路与 DMA 环长\n"
	       "  %s stats     <ifname>               查看收发统计与驱动 ethtool 计数\n"
	       "  %s phy-dump  <ifname>               读取并解码 PHY 寄存器 0x00~0x05\n"
	       "  %s phy-read  <ifname> <reg>         读指定 PHY 寄存器 (0x00~0x1f)\n"
	       "  %s phy-write <ifname> <reg> <val>   写指定 PHY 寄存器 (慎用)\n\n"
	       "提示：无需替换 eth0 驱动，直接运行 `%s phy-dump eth0` 即可读取板上 RTL8211F！\n",
	       prog, prog, prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
	if (argc < 2 || strcmp(argv[1], "-h") == 0 ||
	    strcmp(argv[1], "--help") == 0) {
		usage(argv[0]);
		return 0;
	}

	if (strcmp(argv[1], "info") == 0 && argc == 3)
		return cmd_info(argv[2]);

	if (strcmp(argv[1], "stats") == 0 && argc == 3)
		return cmd_stats(argv[2]);

	if (strcmp(argv[1], "phy-dump") == 0 && argc == 3)
		return cmd_phy_dump(argv[2]);

	if (strcmp(argv[1], "phy-read") == 0 && argc == 4)
		return cmd_phy_read(argv[2], argv[3]);

	if (strcmp(argv[1], "phy-write") == 0 && argc == 5)
		return cmd_phy_write(argv[2], argv[3], argv[4]);

	fprintf(stderr, "参数错误！\n\n");
	usage(argv[0]);
	return 1;
}
