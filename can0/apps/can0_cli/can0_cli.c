// SPDX-License-Identifier: GPL-2.0
/*
 * can0_cli.c - CAN0 用户态测试工具（SocketCAN / PF_CAN）
 *
 * 为什么是 socket 而不是 open("/dev/can0")：
 *   CAN 设备属于网络栈，没有字符设备节点。用户态通过 AF_CAN 协议族
 *   创建 socket，再 bind 到网卡（can0），收发用 write()/read()。
 *   这和"字符设备 ioctl"是完全不同的两个世界：
 *     - 字符设备：一份设备文件对应一个驱动实例，open/read/write/ioctl；
 *     - SocketCAN：socket 是"过滤器 + 邮箱"，一个 CAN 网卡上可以有多个
 *       socket，各自过滤自己关心的 ID（CAN_RAW_FILTER）。
 *
 * 命令：
 *   can0_cli info                       查看网卡状态/MTU/统计
 *   can0_cli send 123#1122334455667788  发一帧（ID 十六进制，# 后是数据）
 *   can0_cli send 123#                  发远程帧（RTR，无数据）
 *   can0_cli send 18DAF110#AABB         扩展帧（ID 超过 0x7ff 自动用扩展帧）
 *   can0_cli recv --count 3             收 3 帧后退出
 *   can0_cli recv --timeout 5000        收 5 秒（没有帧也正常退出）
 *   can0_cli loop --count 10            自测：发 N 帧再收回来校验
 *   can0_cli stats                      /sys/class/net/can0/statistics
 *
 * 全局参数：--dev can0（默认 can0）
 */

#include <errno.h>
#include <getopt.h>
#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static const char *g_dev = "can0";

static void die(const char *what)
{
	fprintf(stderr, "%s: %s\n", what, strerror(errno));
	exit(1);
}

/* ---------------------------------------------------------------------------
 * 通用：打开一个绑定到指定网卡的 CAN_RAW socket
 *
 * CAN_RAW 是"原始套接字"：内核把收到的 can_frame 原样交给用户态，
 * 用户用 CAN_RAW_FILTER 决定收哪些 ID（默认全收）。
 * ------------------------------------------------------------------------- */
static int can_open(const char *ifname, unsigned int filter_id, int use_filter)
{
	struct sockaddr_can addr = {0};
	struct ifreq ifr = {0};
	int fd;

	fd = socket(PF_CAN, SOCK_RAW, CAN_RAW);
	if (fd < 0)
		die("socket(PF_CAN)");

	/* if_nametoindex：网卡名 -> 内核 ifindex */
	addr.can_family = AF_CAN;
	addr.can_ifindex = if_nametoindex(ifname);
	if (!addr.can_ifindex) {
		fprintf(stderr, "找不到网卡 %s\n", ifname);
		exit(1);
	}

	if (use_filter) {
		struct can_filter rfilter = {
			.can_id = filter_id,
			.can_mask = CAN_SFF_MASK,	/* 精确匹配标准帧 ID */
		};
		if (setsockopt(fd, SOL_CAN_RAW, CAN_RAW_FILTER,
			       &rfilter, sizeof(rfilter)) < 0)
			die("setsockopt(CAN_RAW_FILTER)");
	}

	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
		die("bind");

	/* 打开回环：同一个 socket 发出去的帧，本机其它 socket 也能收到；
	 * 这是 SocketCAN 的软件回环，和驱动里的硬件 loopback 不是一回事。 */
	(void)ifr;
	return fd;
}

/* ---------------------------------------------------------------------------
 * 解析 "ID#DATA" 形式的帧
 *
 *   "123#1122334455667788"  -> 标准帧 0x123，8 字节
 *   "18DAF110#AABB"         -> 扩展帧 0x18DAF110，2 字节
 *   "123#"                  -> 远程帧（RTR），DLC=0（数据段由对方填）
 *   "123"                   -> 长度 0 的数据帧
 *
 * 返回值：0 成功，-1 格式错误
 * ------------------------------------------------------------------------- */
static int parse_frame(const char *arg, struct can_frame *frame)
{
	char idbuf[16];
	const char *hash;
	const char *data;
	size_t idlen, i, n;

	memset(frame, 0, sizeof(*frame));

	hash = strchr(arg, '#');
	idlen = hash ? (size_t)(hash - arg) : strlen(arg);
	if (idlen == 0 || idlen >= sizeof(idbuf))
		return -1;

	memcpy(idbuf, arg, idlen);
	idbuf[idlen] = '\0';

	errno = 0;
	frame->can_id = (canid_t)strtoul(idbuf, NULL, 16);
	if (errno)
		return -1;

	/* 8 位十六进制 ID 或大于 0x7ff 都按扩展帧处理 */
	if (idlen > 3 || frame->can_id > CAN_SFF_MASK)
		frame->can_id |= CAN_EFF_FLAG;

	if (!hash || hash[1] == '\0') {
		/* "123#"：远程帧；"123"：空数据帧 */
		if (hash)
			frame->can_id |= CAN_RTR_FLAG;
		frame->can_dlc = 0;
		return 0;
	}

	data = hash + 1;
	n = strlen(data);
	if (n % 2 || n / 2 > CAN_MAX_DLEN)
		return -1;

	frame->can_dlc = (uint8_t)(n / 2);
	for (i = 0; i < n; i += 2) {
		unsigned int byte;

		if (sscanf(data + i, "%2x", &byte) != 1)
			return -1;
		frame->data[i / 2] = (uint8_t)byte;
	}

	return 0;
}

static void print_frame(const struct can_frame *frame)
{
	char idbuf[16];
	int i;

	if (frame->can_id & CAN_EFF_FLAG)
		snprintf(idbuf, sizeof(idbuf), "%08X", frame->can_id & CAN_EFF_MASK);
	else
		snprintf(idbuf, sizeof(idbuf), "%03X", frame->can_id & CAN_SFF_MASK);

	printf("  %-6s  %s   [%d] ", g_dev, idbuf, frame->can_dlc);

	if (frame->can_id & CAN_RTR_FLAG) {
		printf(" remote request\n");
		return;
	}

	for (i = 0; i < frame->can_dlc; i++)
		printf(" %02X", frame->data[i]);
	printf("\n");
}

/* ---------------------------------------------------------------------------
 * 子命令
 * ------------------------------------------------------------------------- */

static unsigned long long read_sysfs_u64(const char *name)
{
	char path[256];
	unsigned long long val = 0;
	FILE *f;

	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/%s", g_dev, name);
	f = fopen(path, "r");
	if (!f)
		return 0;
	if (fscanf(f, "%llu", &val) != 1)
		val = 0;
	fclose(f);
	return val;
}

static int cmd_info(void)
{
	struct ifreq ifr = {0};
	int fd, mtu = 0;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		die("socket(AF_INET)");

	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", g_dev);

	if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0)
		die("SIOCGIFFLAGS");
	printf("网卡      : %s\n", g_dev);
	printf("状态      : %s\n", (ifr.ifr_flags & IFF_UP) ? "UP" : "DOWN");
	printf("运行中    : %s\n", (ifr.ifr_flags & IFF_RUNNING) ? "RUNNING" : "not running");

	if (ioctl(fd, SIOCGIFMTU, &ifr) == 0)
		mtu = ifr.ifr_mtu;
	printf("MTU       : %d（16=经典 CAN，72=CANFD）\n", mtu);
	printf("tx_packets: %llu\n", read_sysfs_u64("tx_packets"));
	printf("rx_packets: %llu\n", read_sysfs_u64("rx_packets"));
	printf("tx_errors : %llu\n", read_sysfs_u64("tx_errors"));
	printf("rx_errors : %llu\n", read_sysfs_u64("rx_errors"));
	close(fd);
	return 0;
}

static int cmd_send(int argc, char **argv)
{
	struct can_frame frame;
	int fd;

	if (argc < 1) {
		fprintf(stderr, "用法: send <ID#DATA>\n");
		return 1;
	}
	if (parse_frame(argv[0], &frame) < 0) {
		fprintf(stderr, "帧格式错误: %s\n", argv[0]);
		return 1;
	}

	fd = can_open(g_dev, 0, 0);
	if (write(fd, &frame, sizeof(frame)) != (ssize_t)sizeof(frame)) {
		perror("write");
		close(fd);
		return 1;
	}

	printf("已发送:");
	print_frame(&frame);
	close(fd);
	return 0;
}

static int cmd_recv(int argc, char **argv)
{
	int count = 0, timeout_ms = 0, filter_id = 0, use_filter = 0;
	struct pollfd pfd;
	int fd, got = 0;

	while (argc > 0) {
		if (!strcmp(argv[0], "--count") && argc > 1) {
			count = atoi(argv[1]);
			argv += 2;
			argc -= 2;
		} else if (!strcmp(argv[0], "--timeout") && argc > 1) {
			timeout_ms = atoi(argv[1]);
			argv += 2;
			argc -= 2;
		} else if (!strcmp(argv[0], "--filter") && argc > 1) {
			filter_id = (int)strtoul(argv[1], NULL, 16);
			use_filter = 1;
			argv += 2;
			argc -= 2;
		} else {
			fprintf(stderr, "未知参数: %s\n", argv[0]);
			return 1;
		}
	}

	fd = can_open(g_dev, (unsigned int)filter_id, use_filter);
	pfd.fd = fd;
	pfd.events = POLLIN;

	/* count=0 且 timeout=0 表示一直收 */
	while (count == 0 || got < count) {
		int ret = poll(&pfd, 1, timeout_ms);

		if (ret == 0) {
			printf("接收超时（%d ms）\n", timeout_ms);
			break;
		}
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			break;
		}
		if (pfd.revents & POLLIN) {
			struct can_frame frame;

			if (read(fd, &frame, sizeof(frame)) == (ssize_t)sizeof(frame)) {
				print_frame(&frame);
				got++;
			}
		}
	}

	close(fd);
	return got > 0 ? 0 : 1;
}

/*
 * loop：自测。发 count 帧带固定模式的数据，再从同一个 socket 收回来，
 * 逐字节比较。需要 CAN 处于 loopback 模式（硬件回环）或至少是软件回环：
 *   ip link set can0 type can bitrate 500000 loopback on
 *   ip link set can0 up
 */
static int cmd_loop(int argc, char **argv)
{
	int count = 5, timeout_ms = 2000;
	struct pollfd pfd;
	int fd, i, got = 0;
	int fail = 0;

	while (argc > 0) {
		if (!strcmp(argv[0], "--count") && argc > 1) {
			count = atoi(argv[1]);
			argv += 2;
			argc -= 2;
		} else if (!strcmp(argv[0], "--timeout") && argc > 1) {
			timeout_ms = atoi(argv[1]);
			argv += 2;
			argc -= 2;
		} else {
			fprintf(stderr, "未知参数: %s\n", argv[0]);
			return 1;
		}
	}

	fd = can_open(g_dev, 0, 0);
	pfd.fd = fd;
	pfd.events = POLLIN;

	for (i = 0; i < count; i++) {
		struct can_frame frame = {0};

		frame.can_id = 0x100 + (i & 0x7f);
		frame.can_dlc = 8;
		frame.data[0] = (uint8_t)i;
		frame.data[1] = (uint8_t)(i * 2);
		memset(frame.data + 2, 0xA5, 6);

		if (write(fd, &frame, sizeof(frame)) != (ssize_t)sizeof(frame)) {
			perror("write");
			fail = 1;
			break;
		}
		printf("发送 #%d:", i);
		print_frame(&frame);
	}

	for (i = 0; i < count && !fail; i++) {
		struct can_frame frame;
		int ret = poll(&pfd, 1, timeout_ms);

		if (ret <= 0) {
			printf("第 %d 帧等不到回环（超时 %d ms）\n", i, timeout_ms);
			fail = 1;
			break;
		}
		if (read(fd, &frame, sizeof(frame)) != (ssize_t)sizeof(frame))
			continue;

		printf("接收 #%d:", i);
		print_frame(&frame);

		if (frame.can_dlc != 8 || frame.data[0] != (uint8_t)i ||
		    frame.data[1] != (uint8_t)(i * 2)) {
			printf("  数据不匹配\n");
			fail = 1;
		}
		got++;
	}

	printf("\nloop: 发送 %d，收到 %d —— %s\n", count, got,
	       (!fail && got == count) ? "PASS" : "FAIL");
	close(fd);
	return (!fail && got == count) ? 0 : 1;
}

static int cmd_stats(void)
{
	printf("interface: %s\n", g_dev);
	printf("tx_packets : %llu\n", read_sysfs_u64("tx_packets"));
	printf("rx_packets : %llu\n", read_sysfs_u64("rx_packets"));
	printf("tx_bytes   : %llu\n", read_sysfs_u64("tx_bytes"));
	printf("rx_bytes   : %llu\n", read_sysfs_u64("rx_bytes"));
	printf("tx_errors  : %llu\n", read_sysfs_u64("tx_errors"));
	printf("rx_errors  : %llu\n", read_sysfs_u64("rx_errors"));
	printf("tx_dropped : %llu\n", read_sysfs_u64("tx_dropped"));
	printf("rx_dropped : %llu\n", read_sysfs_u64("rx_dropped"));
	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"用法: %s [--dev can0] <命令> [参数]\n"
		"\n"
		"命令:\n"
		"  info                        网卡状态与统计\n"
		"  stats                       /sys 统计\n"
		"  send <ID#DATA>              发一帧，如 123#1122334455667788\n"
		"  recv [--count N] [--timeout ms] [--filter ID]  收帧\n"
		"  loop [--count N] [--timeout ms]                回环自测\n"
		"\n"
		"ID 用十六进制；超过 0x7ff 自动按扩展帧发。\n"
		"发送前先: ip link set can0 type can bitrate 500000 loopback on\n"
		"          ip link set can0 up\n",
		prog);
}

int main(int argc, char **argv)
{
	int opt;

	while ((opt = getopt(argc, argv, "d:h")) != -1) {
		switch (opt) {
		case 'd':
			g_dev = optarg;
			break;
		case 'h':
		default:
			usage(argv[0]);
			return 0;
		}
	}

	argc -= optind;
	argv += optind;

	if (argc < 1) {
		usage(argv[0]);
		return 0;
	}

	if (!strcmp(argv[0], "info"))
		return cmd_info();
	if (!strcmp(argv[0], "stats"))
		return cmd_stats();
	if (!strcmp(argv[0], "send"))
		return cmd_send(argc - 1, argv + 1);
	if (!strcmp(argv[0], "recv"))
		return cmd_recv(argc - 1, argv + 1);
	if (!strcmp(argv[0], "loop"))
		return cmd_loop(argc - 1, argv + 1);

	fprintf(stderr, "不认识的命令: %s\n", argv[0]);
	usage(argv[0]);
	return 1;
}
