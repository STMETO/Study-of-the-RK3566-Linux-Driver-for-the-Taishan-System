/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vloop_cli - vloop 的用户态测试工具（C 语言）
 *
 * 和 vblk_cli 基本同构，多出来的两个东西正好对应 vloop 的特性：
 *
 *   truncate <大小>   走 VLOOP_IOC_TRUNCATE：改后端文件大小 + 更新块设备容量
 *                     （相当于 loop 的 LOOP_SET_CAPACITY，也是 loop 设备
 *                      在容器里"动态扩盘"的实现方式）
 *   backing           读 /sys/block/vloop0/backing，看后端文件到底是谁
 *
 * 其余命令用的都是块层标准接口：
 *   BLKGETSIZE64 / BLKSSZGET / BLKZEROOUT / BLKDISCARD / BLKFLSBUF
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <linux/fs.h>

#include "vloop_uapi.h"

#define DEFAULT_DEV	"/dev/vloop0"
#define IO_CHUNK	(1u << 20)	/* 一次 I/O 最大 1 MiB */

struct config {
	const char *dev;
	char sysfs[256];	/* /sys/block/vloop0 */
};

static void usage(const char *prog)
{
	fprintf(stderr,
		"用法: %s <命令> [参数] [选项]\n"
		"\n"
		"命令:\n"
		"  info                        容量、块大小、后端文件、驱动统计\n"
		"  stat                        读 /sys/block/<dev>/{stat,stats}\n"
		"  backing                     后端文件路径（来自 sysfs）\n"
		"  write  <偏移> <长度> [图案] 写图案数据（需 512 对齐）\n"
		"  read   <偏移> <长度>        读并 hexdump\n"
		"  verify <偏移> <长度>        写图案 -> 读回 -> memcmp\n"
		"  zero   <偏移> <长度>        BLKZEROOUT（-> REQ_OP_WRITE_ZEROES）\n"
		"  trim   <偏移> <长度>        BLKDISCARD（-> REQ_OP_DISCARD，打洞）\n"
		"  flush                        fsync + BLKFLSBUF\n"
		"  truncate <大小>             改后端文件大小并更新块设备容量\n"
		"  bench  [--size MiB] [--rand N]  顺序读写带宽 + 4K 随机读 IOPS\n"
		"\n"
		"大小支持 0x 前缀与 K/M/G 后缀，例如 4M。\n"
		"选项:\n"
		"  -d, --dev <路径>            设备节点（默认 " DEFAULT_DEV "）\n"
		"  -h, --help\n",
		prog);
}

static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("错误: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(EXIT_FAILURE);
}

static unsigned long long parse_size(const char *s, const char *what)
{
	unsigned long long v;
	char *end;
	unsigned long long mul = 1;

	errno = 0;
	v = strtoull(s, &end, 0);
	if (errno || end == s)
		die("%s 不是合法数字: %s", what, s);

	if (*end) {
		switch (*end) {
		case 'k': case 'K': mul = 1024ULL; break;
		case 'm': case 'M': mul = 1024ULL << 10; break;
		case 'g': case 'G': mul = 1024ULL << 20; break;
		default: die("%s 后缀不认识: %s", what, s);
		}
		if (end[1])
			die("%s 后缀不认识: %s", what, s);
	}

	return v * mul;
}

static void build_sysfs(struct config *cfg)
{
	const char *base = strrchr(cfg->dev, '/');

	base = base ? base + 1 : cfg->dev;
	if (snprintf(cfg->sysfs, sizeof(cfg->sysfs), "/sys/block/%s", base) >=
	    (int)sizeof(cfg->sysfs))
		die("设备路径太长: %s", cfg->dev);
}

static int open_dev(const struct config *cfg, int write)
{
	int fd = open(cfg->dev, write ? O_RDWR : O_RDONLY);

	if (fd < 0)
		die("打开 %s 失败: %s", cfg->dev, strerror(errno));

	return fd;
}

static int read_sysfs(const char *dir, const char *name, char *buf, size_t len)
{
	char path[512];
	int fd;
	ssize_t n;

	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path))
		return -1;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n <= 0)
		return -1;

	buf[n] = '\0';
	return 0;
}

static unsigned char pattern_at(unsigned long long off, unsigned int seed)
{
	unsigned int x = (unsigned int)(off * 131u + seed * 7u);

	return (unsigned char)((x ^ (x >> 8)) & 0xff);
}

static void fill_pattern(unsigned char *buf, size_t len, unsigned long long base,
			 unsigned int seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = pattern_at(base + i, seed);
}

static void hexdump(const unsigned char *buf, size_t len, unsigned long long base)
{
	size_t i, j;

	for (i = 0; i < len; i += 16) {
		printf("%08llx  ", base + i);
		for (j = 0; j < 16; j++) {
			if (i + j < len)
				printf("%02x ", buf[i + j]);
			else
				printf("   ");
			if (j == 7)
				putchar(' ');
		}
		printf(" |");
		for (j = 0; j < 16 && i + j < len; j++) {
			unsigned char c = buf[i + j];

			putchar((c >= 0x20 && c < 0x7f) ? c : '.');
		}
		printf("|\n");
	}
}

static void print_driver_stats(const struct config *cfg)
{
	struct vloop_stats st;
	int fd = open_dev(cfg, 0);

	if (ioctl(fd, VLOOP_IOC_GET_STATS, &st) < 0)
		die("VLOOP_IOC_GET_STATS 失败: %s", strerror(errno));
	close(fd);

	printf("驱动统计:\n");
	printf("  reads        = %llu (%llu 字节)\n",
	       (unsigned long long)st.reads, (unsigned long long)st.read_bytes);
	printf("  writes       = %llu (%llu 字节)\n",
	       (unsigned long long)st.writes, (unsigned long long)st.write_bytes);
	printf("  flushes      = %llu\n", (unsigned long long)st.flushes);
	printf("  discards     = %llu\n", (unsigned long long)st.discards);
	printf("  zeroes       = %llu\n", (unsigned long long)st.zeroes);
	printf("  size_bytes   = %llu\n", (unsigned long long)st.size_bytes);
	printf("  backing_bytes= %llu\n", (unsigned long long)st.backing_bytes);
	printf("  readonly     = %u\n", st.readonly);
}

/* ------------------------------------------------------------------------- */

static int cmd_info(const struct config *cfg)
{
	unsigned long long bytes = 0;
	unsigned long sectors = 0;
	int blksz = 0;
	int fd;
	char backing[512] = "?";

	fd = open_dev(cfg, 0);

	if (ioctl(fd, BLKGETSIZE64, &bytes) < 0)
		die("BLKGETSIZE64 失败: %s", strerror(errno));
	if (ioctl(fd, BLKSSZGET, &blksz) < 0)
		die("BLKSSZGET 失败: %s", strerror(errno));
	if (ioctl(fd, BLKGETSIZE, &sectors) < 0)
		die("BLKGETSIZE 失败: %s", strerror(errno));

	close(fd);

	read_sysfs(cfg->sysfs, "backing", backing, sizeof(backing));

	printf("设备        : %s\n", cfg->dev);
	printf("容量        : %llu 字节 (%llu MiB)\n", bytes, bytes >> 20);
	printf("扇区数      : %lu\n", sectors);
	printf("逻辑块大小  : %d 字节\n", blksz);
	printf("后端文件    : %s", backing);

	print_driver_stats(cfg);
	return 0;
}

static int cmd_stat(const struct config *cfg)
{
	char buf[1024];

	if (read_sysfs(cfg->sysfs, "stat", buf, sizeof(buf)) == 0)
		printf("块层 stat:\n  %s", buf);
	else
		printf("(读不到 %s/stat)\n", cfg->sysfs);

	if (read_sysfs(cfg->sysfs, "stats", buf, sizeof(buf)) == 0)
		printf("\n驱动 stats:\n%s", buf);
	else
		printf("\n(读不到 %s/stats，驱动没加载？)\n", cfg->sysfs);

	return 0;
}

static int cmd_backing(const struct config *cfg)
{
	char buf[512];

	if (read_sysfs(cfg->sysfs, "backing", buf, sizeof(buf)) < 0)
		die("读不到 %s/backing", cfg->sysfs);

	printf("%s", buf);
	return 0;
}

static int cmd_write(const struct config *cfg, unsigned long long off,
		     unsigned long long len, unsigned int seed)
{
	unsigned char *buf;
	unsigned long long done = 0;
	int fd;

	if (off & (VLOOP_SECTOR_SIZE - 1) || len & (VLOOP_SECTOR_SIZE - 1))
		die("偏移和长度必须是 %d 的整数倍", VLOOP_SECTOR_SIZE);

	buf = malloc(IO_CHUNK);
	if (!buf)
		die("malloc 失败");

	fd = open_dev(cfg, 1);
	while (done < len) {
		size_t chunk = (len - done > IO_CHUNK) ? IO_CHUNK : (size_t)(len - done);
		ssize_t n;

		fill_pattern(buf, chunk, off + done, seed);
		n = pwrite(fd, buf, chunk, (off_t)(off + done));
		if (n != (ssize_t)chunk)
			die("pwrite 失败 @%llu: %s", off + done,
			    n < 0 ? strerror(errno) : "短写");
		done += chunk;
	}

	if (fsync(fd) < 0)
		die("fsync 失败: %s", strerror(errno));
	close(fd);
	free(buf);

	printf("已写入 %llu 字节 @%llu（seed=%u）\n", len, off, seed);
	return 0;
}

static int cmd_read(const struct config *cfg, unsigned long long off,
		    unsigned long long len)
{
	unsigned char *buf;
	unsigned long long done = 0, show = len > 4096 ? 4096 : len;
	int fd;

	if (off & (VLOOP_SECTOR_SIZE - 1) || len & (VLOOP_SECTOR_SIZE - 1))
		die("偏移和长度必须是 %d 的整数倍", VLOOP_SECTOR_SIZE);

	buf = malloc((size_t)show);
	if (!buf)
		die("malloc 失败");

	fd = open_dev(cfg, 0);
	while (done < show) {
		ssize_t n = pread(fd, buf + done, (size_t)(show - done),
				  (off_t)(off + done));

		if (n < 0)
			die("pread 失败 @%llu: %s", off + done, strerror(errno));
		if (n == 0)
			break;
		done += (unsigned long long)n;
	}
	close(fd);

	printf("读出 %llu 字节 @%llu：\n", done, off);
	hexdump(buf, (size_t)done, off);
	free(buf);
	return 0;
}

static int cmd_verify(const struct config *cfg, unsigned long long off,
		      unsigned long long len, unsigned int seed)
{
	unsigned char *expect, *actual;
	unsigned long long done = 0;
	int fd;

	if (cmd_write(cfg, off, len, seed))
		return 1;

	expect = malloc(IO_CHUNK);
	actual = malloc(IO_CHUNK);
	if (!expect || !actual)
		die("malloc 失败");

	fd = open_dev(cfg, 0);
	while (done < len) {
		size_t chunk = (len - done > IO_CHUNK) ? IO_CHUNK : (size_t)(len - done);
		size_t i;

		if (pread(fd, actual, chunk, (off_t)(off + done)) != (ssize_t)chunk)
			die("pread 短读 @%llu", off + done);

		fill_pattern(expect, chunk, off + done, seed);
		for (i = 0; i < chunk; i++) {
			if (expect[i] != actual[i]) {
				printf("校验失败 @%llu: 期望 0x%02x 实际 0x%02x\n",
				       off + done + i, expect[i], actual[i]);
				return 1;
			}
		}
		done += chunk;
	}
	close(fd);
	free(expect);
	free(actual);

	printf("校验通过：%llu 字节一致 @%llu\n", len, off);
	return 0;
}

static int cmd_zero(const struct config *cfg, unsigned long long off,
		    unsigned long long len)
{
	uint64_t range[2] = { off, len };
	int fd = open_dev(cfg, 1);

	if (ioctl(fd, BLKZEROOUT, range) < 0)
		die("BLKZEROOUT 失败: %s", strerror(errno));
	close(fd);
	printf("已 zeroout: off=%llu len=%llu\n", off, len);
	return 0;
}

static int cmd_trim(const struct config *cfg, unsigned long long off,
		    unsigned long long len)
{
	uint64_t range[2] = { off, len };
	int fd = open_dev(cfg, 1);

	if (ioctl(fd, BLKDISCARD, range) < 0)
		die("BLKDISCARD 失败: %s（后端可能不支持打洞）", strerror(errno));
	close(fd);
	printf("已 discard: off=%llu len=%llu\n", off, len);
	return 0;
}

static int cmd_flush(const struct config *cfg)
{
	int fd = open_dev(cfg, 1);

	if (fsync(fd) < 0)
		die("fsync 失败: %s", strerror(errno));
	if (ioctl(fd, BLKFLSBUF) < 0)
		die("BLKFLSBUF 失败: %s", strerror(errno));
	close(fd);
	printf("已 fsync + BLKFLSBUF\n");
	return 0;
}

/*
 * 改容量：先打 ioctl 让驱动 truncate 后端文件，再重新读 BLKGETSIZE64 确认。
 * 注意 block device 的页缓存里可能还有旧容量的数据，
 * 所以驱动里更新完容量后还要让 udev/blkid 重新读（set_capacity_and_notify）。
 */
static int cmd_truncate(const struct config *cfg, unsigned long long new_size)
{
	__u64 size = new_size;
	unsigned long long bytes = 0;
	int fd;

	if (new_size & (VLOOP_SECTOR_SIZE - 1))
		die("新大小必须是 %d 的整数倍", VLOOP_SECTOR_SIZE);
	if (!new_size || new_size > ((unsigned long long)VLOOP_MAX_SIZE_MB << 20))
		die("新大小必须在 1 字节..%d MiB 之间", VLOOP_MAX_SIZE_MB);

	fd = open_dev(cfg, 1);
	if (ioctl(fd, VLOOP_IOC_TRUNCATE, &size) < 0)
		die("VLOOP_IOC_TRUNCATE 失败: %s", strerror(errno));
	close(fd);

	/* 重新打开读容量（TRUNCATE 之后容量应该已经变了） */
	fd = open_dev(cfg, 0);
	if (ioctl(fd, BLKGETSIZE64, &bytes) < 0)
		die("BLKGETSIZE64 失败: %s", strerror(errno));
	close(fd);

	printf("后端文件已 truncate 到 %llu 字节，块设备容量现为 %llu 字节 (%llu MiB)\n",
	       new_size, bytes, bytes >> 20);

	if (bytes != new_size)
		printf("注意：块设备容量与后端大小不一致，"
		       "可能需要 `blockdev --rereadpt /dev/vloop0` 或重新 insmod\n");

	return 0;
}

static double now_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int cmd_bench(const struct config *cfg, unsigned long long size_mb,
		     unsigned int rand_ops)
{
	unsigned long long size = size_mb << 20, done;
	unsigned char *buf;
	double t0, t1;
	int fd;

	buf = malloc(IO_CHUNK);
	if (!buf)
		die("malloc 失败");

	fd = open_dev(cfg, 1);

	t0 = now_sec();
	for (done = 0; done < size; done += IO_CHUNK) {
		size_t chunk = (size - done > IO_CHUNK) ? IO_CHUNK : (size_t)(size - done);

		fill_pattern(buf, chunk, done, 0);
		if (pwrite(fd, buf, chunk, (off_t)done) != (ssize_t)chunk)
			die("pwrite 失败 @%llu", done);
	}
	fsync(fd);
	t1 = now_sec();
	printf("顺序写: %llu MiB, %.0f MiB/s\n", size_mb, (double)size_mb / (t1 - t0));

	if (ioctl(fd, BLKFLSBUF, 0) < 0)
		die("BLKFLSBUF 失败: %s", strerror(errno));
	t0 = now_sec();
	for (done = 0; done < size; done += IO_CHUNK) {
		size_t chunk = (size - done > IO_CHUNK) ? IO_CHUNK : (size_t)(size - done);

		if (pread(fd, buf, chunk, (off_t)done) != (ssize_t)chunk)
			die("pread 失败 @%llu", done);
	}
	t1 = now_sec();
	printf("顺序读: %llu MiB, %.0f MiB/s\n", size_mb, (double)size_mb / (t1 - t0));
	close(fd);

	if (rand_ops) {
		unsigned long long blocks = size >> 12;
		char *blk = malloc(4096);
		unsigned int i;

		if (!blk)
			die("malloc 失败");

		fd = open_dev(cfg, 0);
		ioctl(fd, BLKFLSBUF, 0);
		srand(12345);
		t0 = now_sec();
		for (i = 0; i < rand_ops; i++) {
			unsigned long long b = ((unsigned long long)rand() * RAND_MAX + rand()) % blocks;

			if (pread(fd, blk, 4096, (off_t)(b << 12)) != 4096)
				die("4K pread 失败 @%llu", b << 12);
		}
		t1 = now_sec();
		printf("4K 随机读: %u 次, %.0f IOPS, %.1f MiB/s\n",
		       rand_ops, rand_ops / (t1 - t0),
		       rand_ops * 4096.0 / (t1 - t0) / 1048576.0);
		close(fd);
		free(blk);
	}

	free(buf);
	return 0;
}

/* ------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
	struct config cfg = { DEFAULT_DEV, { 0 } };
	const char *cmd;
	int i;

	if (argc < 2) {
		usage(argv[0]);
		return 2;
	}

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			usage(argv[0]);
			return 0;
		}
		if (!strcmp(argv[i], "-d") || !strcmp(argv[i], "--dev")) {
			if (++i >= argc)
				die("%s 后面要跟设备路径", argv[i - 1]);
			cfg.dev = argv[i];
			continue;
		}
		break;
	}

	if (i >= argc) {
		usage(argv[0]);
		return 2;
	}
	cmd = argv[i];

	/* 命令名先校验：打错命令时不要报成"打开设备失败" */
	if (strcmp(cmd, "info") && strcmp(cmd, "stat") && strcmp(cmd, "backing") &&
	    strcmp(cmd, "write") && strcmp(cmd, "read") && strcmp(cmd, "verify") &&
	    strcmp(cmd, "zero") && strcmp(cmd, "trim") && strcmp(cmd, "flush") &&
	    strcmp(cmd, "truncate") && strcmp(cmd, "bench")) {
		fprintf(stderr, "错误: 不认识的命令 \"%s\"\n\n", cmd);
		usage(argv[0]);
		return 2;
	}

	build_sysfs(&cfg);

	if (!strcmp(cmd, "info"))
		return cmd_info(&cfg);
	if (!strcmp(cmd, "stat"))
		return cmd_stat(&cfg);
	if (!strcmp(cmd, "backing"))
		return cmd_backing(&cfg);
	if (!strcmp(cmd, "flush"))
		return cmd_flush(&cfg);

	if (!strcmp(cmd, "truncate")) {
		if (i + 1 >= argc)
			die("truncate 需要 <大小>");
		return cmd_truncate(&cfg, parse_size(argv[i + 1], "大小"));
	}

	if (!strcmp(cmd, "bench")) {
		unsigned long long size_mb = 8;
		unsigned int rand_ops = 2000;

		for (i++; i < argc; i++) {
			if (!strcmp(argv[i], "--size") && i + 1 < argc)
				size_mb = parse_size(argv[++i], "--size");
			else if (!strcmp(argv[i], "--rand") && i + 1 < argc)
				rand_ops = (unsigned int)parse_size(argv[++i], "--rand");
			else
				die("bench 不认识的参数: %s", argv[i]);
		}
		return cmd_bench(&cfg, size_mb, rand_ops);
	}

	if (i + 2 >= argc) {
		fprintf(stderr, "错误: 命令 %s 需要 <偏移> <长度>\n\n", cmd);
		usage(argv[0]);
		return 2;
	}

	{
		unsigned long long off = parse_size(argv[i + 1], "偏移");
		unsigned long long len = parse_size(argv[i + 2], "长度");
		unsigned int seed = 1;

		if (i + 3 < argc)
			seed = (unsigned int)parse_size(argv[i + 3], "图案");

		if (!strcmp(cmd, "write"))
			return cmd_write(&cfg, off, len, seed);
		if (!strcmp(cmd, "read"))
			return cmd_read(&cfg, off, len);
		if (!strcmp(cmd, "verify"))
			return cmd_verify(&cfg, off, len, seed);
		if (!strcmp(cmd, "zero"))
			return cmd_zero(&cfg, off, len);
		if (!strcmp(cmd, "trim"))
			return cmd_trim(&cfg, off, len);
	}

	return 2;
}
