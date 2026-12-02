/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vblk_cli - vblk 虚拟块设备的用户态测试工具
 *
 * 和前面几个工程的 CLI 最大的不同：这里没有 open("/dev/vblk0") 之后的
 * 自定义 ioctl 协议。块设备的读写就是普通的 pread/pwrite，容量和块大小
 * 用块层标准 ioctl 取：
 *
 *   BLKGETSIZE64  -> 容量（字节）
 *   BLKSSZGET     -> 逻辑块大小（字节）
 *   BLKGETSIZE    -> 容量（512 字节扇区）
 *   BLKZEROOUT    -> 把一段区间写成 0（块层翻译成 REQ_OP_WRITE_ZEROES）
 *   BLKDISCARD    -> 丢弃一段区间（块层翻译成 REQ_OP_DISCARD）
 *   BLKFLSBUF     -> 丢弃页缓存，强制下次读回落到驱动
 *
 * 唯一"私有"的 ioctl 是 VBLK_IOC_GET_STATS，用来演示块设备也能有
 * 自己的 fops->ioctl。
 *
 * 编译：见 Makefile（交叉编译 + -static）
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
#include <linux/hdreg.h>

#include "vblk_uapi.h"

#define DEFAULT_DEV	"/dev/vblk0"
#define IO_CHUNK	(1u << 20)	/* 一次 I/O 最大 1 MiB */

struct config {
	const char *dev;
	const char *sysfs;	/* /sys/block/<名字> */
};

static void usage(const char *prog)
{
	fprintf(stderr,
		"用法: %s <命令> [参数] [选项]\n"
		"\n"
		"命令:\n"
		"  info                       容量、块大小、设备名、驱动统计\n"
		"  stat                       读 /sys/block/<dev>/stat 与 stats\n"
		"  write <偏移> <长度> [图案]  写一段数据（偏移/长度按字节，需 512 对齐）\n"
		"  read  <偏移> <长度>        读一段数据并 hexdump\n"
		"  verify <偏移> <长度>       写图案 -> 读回 -> memcmp\n"
		"  zero  <偏移> <长度>        BLKZEROOUT（驱动收到 WRITE_ZEROES）\n"
		"  trim  <偏移> <长度>        BLKDISCARD（驱动收到 DISCARD）\n"
		"  flush                       fsync + BLKFLSBUF\n"
		"  bench [--size MiB] [--rand N]  顺序写/读带宽 + 4K 随机读 IOPS\n"
		"\n"
		"选项:\n"
		"  -d, --dev <路径>            设备节点（默认 " DEFAULT_DEV "）\n"
		"  -h, --help                  显示帮助\n"
		"\n"
		"偏移/长度支持 0x 前缀与 K/M/G 后缀，例如 0x1000、4M。\n",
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

/* 解析 "4096" / "0x1000" / "4M" 这种写法 */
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
		case 'm': case 'M': mul = 1024ULL * 1024; break;
		case 'g': case 'G': mul = 1024ULL * 1024 * 1024; break;
		default:
			die("%s 后缀不认识: %s", what, s);
		}
		if (end[1])
			die("%s 后缀不认识: %s", what, s);
	}

	return v * mul;
}

/* 由 /dev/vblk0 推出 /sys/block/vblk0 的路径，失败返回 NULL（stat 命令会提示） */
static const char *sysfs_dir(const char *dev, char *buf, size_t buflen)
{
	const char *base = strrchr(dev, '/');

	base = base ? base + 1 : dev;
	if (snprintf(buf, buflen, "/sys/block/%s", base) >= (int)buflen)
		return NULL;

	return buf;
}

static int open_dev(const struct config *cfg, int write)
{
	int fd = open(cfg->dev, write ? O_RDWR : O_RDONLY);

	if (fd < 0)
		die("打开 %s 失败: %s", cfg->dev, strerror(errno));

	return fd;
}

/* 读 sysfs 小文件（例如 /sys/block/vblk0/stat） */
static int read_sysfs(const char *dir, const char *name, char *buf, size_t buflen)
{
	char path[512];
	int fd;
	ssize_t n;

	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path))
		return -1;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;

	n = read(fd, buf, buflen - 1);
	close(fd);
	if (n <= 0)
		return -1;

	buf[n] = '\0';
	return 0;
}

/*
 * 图案生成：同一个偏移永远得到同一个字节，这样 verify 时不需要保存原数据。
 * 用乘法和异或混一下，避免全是 0 或全是 0xAA 这种"看不出错误"的图案。
 */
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

static void print_stats(const struct config *cfg)
{
	struct vblk_stats st;
	int fd;

	fd = open_dev(cfg, 0);
	if (ioctl(fd, VBLK_IOC_GET_STATS, &st) < 0)
		die("VBLK_IOC_GET_STATS 失败: %s", strerror(errno));
	close(fd);

	printf("驱动统计:\n");
	printf("  reads        = %llu\n", (unsigned long long)st.reads);
	printf("  writes       = %llu\n", (unsigned long long)st.writes);
	printf("  read_bytes   = %llu\n", (unsigned long long)st.read_bytes);
	printf("  write_bytes  = %llu\n", (unsigned long long)st.write_bytes);
	printf("  flushes      = %llu\n", (unsigned long long)st.flushes);
	printf("  discards     = %llu\n", (unsigned long long)st.discards);
	printf("  write_zeroes = %llu\n", (unsigned long long)st.write_zeroes);
	printf("  size_bytes   = %llu\n", (unsigned long long)st.size_bytes);
	printf("  readonly     = %u\n", st.readonly);
}

/* ------------------------------------------------------------------------- */
/* 命令实现                                                                   */
/* ------------------------------------------------------------------------- */

static int cmd_info(const struct config *cfg)
{
	unsigned long long bytes = 0;
	unsigned long sectors = 0;
	int blksz = 0;
	int fd;
	char name[256] = "?";

	fd = open_dev(cfg, 0);

	if (ioctl(fd, BLKGETSIZE64, &bytes) < 0)
		die("BLKGETSIZE64 失败: %s", strerror(errno));
	if (ioctl(fd, BLKSSZGET, &blksz) < 0)
		die("BLKSSZGET 失败: %s", strerror(errno));
	if (ioctl(fd, BLKGETSIZE, &sectors) < 0)
		die("BLKGETSIZE 失败: %s", strerror(errno));

	/* /sys/block/vblk0/device 这类信息不一定有，读不到就算了 */
	read_sysfs(cfg->sysfs, "dev", name, sizeof(name));

	close(fd);

	printf("设备        : %s\n", cfg->dev);
	printf("sysfs       : %s\n", cfg->sysfs);
	printf("容量        : %llu 字节 (%llu MiB)\n",
	       bytes, bytes >> 20);
	printf("扇区数      : %lu (512 字节/扇区)\n", sectors);
	printf("逻辑块大小  : %d 字节\n", blksz);
	printf("设备号      : %s", name);

	print_stats(cfg);
	return 0;
}

static int cmd_stat(const struct config *cfg)
{
	char buf[1024];

	printf("/sys/block/*/stat 字段: 读完成次数 读扇区数 写完成次数 写扇区数 ...\n");

	if (read_sysfs(cfg->sysfs, "stat", buf, sizeof(buf)) == 0) {
		printf("\nstat:\n  %s", buf);
	} else {
		printf("\n(读不到 %s/stat)\n", cfg->sysfs);
	}

	if (read_sysfs(cfg->sysfs, "stats", buf, sizeof(buf)) == 0) {
		printf("\n驱动 stats:\n");
		printf("%s", buf);
	} else {
		printf("\n(读不到 %s/stats，驱动没加载？)\n", cfg->sysfs);
	}

	return 0;
}

static int cmd_write(const struct config *cfg, unsigned long long off,
		     unsigned long long len, unsigned int seed)
{
	unsigned char *buf;
	unsigned long long done = 0;
	int fd;

	if (off & (VBLK_SECTOR_SIZE - 1) || len & (VBLK_SECTOR_SIZE - 1))
		die("偏移和长度必须是 %d 的整数倍", VBLK_SECTOR_SIZE);

	buf = malloc(IO_CHUNK);
	if (!buf)
		die("malloc 失败");

	fd = open_dev(cfg, 1);

	while (done < len) {
		size_t chunk = (len - done > IO_CHUNK) ? IO_CHUNK : (size_t)(len - done);
		ssize_t n;

		fill_pattern(buf, chunk, off + done, seed);
		n = pwrite(fd, buf, chunk, (off_t)(off + done));
		if (n < 0)
			die("pwrite 失败 @%llu: %s", off + done, strerror(errno));
		if (n == 0)
			die("pwrite 返回 0 @%llu", off + done);
		done += (unsigned long long)n;
	}

	if (fsync(fd) < 0)
		die("fsync 失败: %s", strerror(errno));

	close(fd);
	free(buf);

	printf("已写入 %llu 字节 @%llu（图案 seed=%u）\n", len, off, seed);
	return 0;
}

static int cmd_read(const struct config *cfg, unsigned long long off,
		    unsigned long long len)
{
	unsigned char *buf;
	unsigned long long done = 0;
	unsigned long long show = len > 4096 ? 4096 : len;
	int fd;

	if (off & (VBLK_SECTOR_SIZE - 1) || len & (VBLK_SECTOR_SIZE - 1))
		die("偏移和长度必须是 %d 的整数倍", VBLK_SECTOR_SIZE);

	buf = malloc((size_t)show);
	if (!buf)
		die("malloc 失败");

	fd = open_dev(cfg, 0);

	/* 只读前 4 KiB 用于展示，但把整段读完以确认范围合法 */
	while (done < len) {
		size_t chunk = (len - done > IO_CHUNK) ? IO_CHUNK : (size_t)(len - done);
		ssize_t n = pread(fd, buf, done < show ? (size_t)show : chunk,
				  (off_t)(off + done));

		if (n < 0)
			die("pread 失败 @%llu: %s", off + done, strerror(errno));
		if (n == 0)
			break;
		done += (unsigned long long)n;
		if (done >= show)
			break;
	}

	close(fd);

	printf("读出 %llu 字节 @%llu，前 %llu 字节：\n", done, off, done);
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

	if (cmd_write(cfg, off, len, seed) != 0)
		return 1;

	expect = malloc(IO_CHUNK);
	actual = malloc(IO_CHUNK);
	if (!expect || !actual)
		die("malloc 失败");

	fd = open_dev(cfg, 0);

	while (done < len) {
		size_t chunk = (len - done > IO_CHUNK) ? IO_CHUNK : (size_t)(len - done);
		ssize_t n = pread(fd, actual, chunk, (off_t)(off + done));
		size_t i;

		if (n != (ssize_t)chunk)
			die("pread 短读 @%llu: %zd/%zu", off + done, n, chunk);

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

	printf("校验通过：%llu 字节全部一致 @%llu\n", len, off);
	return 0;
}

static int cmd_zero(const struct config *cfg, unsigned long long off,
		    unsigned long long len)
{
	uint64_t range[2] = { off, len };
	int fd;

	fd = open_dev(cfg, 1);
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
	int fd;

	fd = open_dev(cfg, 1);
	if (ioctl(fd, BLKDISCARD, range) < 0)
		die("BLKDISCARD 失败: %s（设备可能不支持 discard）", strerror(errno));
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

static double now_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int cmd_bench(const struct config *cfg, unsigned long long size_mb,
		     unsigned int rand_ops)
{
	unsigned long long size = size_mb << 20;
	unsigned char *buf;
	double t0, t1;
	unsigned long long done;
	int fd;

	buf = malloc(IO_CHUNK);
	if (!buf)
		die("malloc 失败");

	/* 顺序写 */
	fd = open_dev(cfg, 1);
	t0 = now_sec();
	for (done = 0; done < size; done += IO_CHUNK) {
		size_t chunk = (size - done > IO_CHUNK) ? IO_CHUNK : (size_t)(size - done);

		fill_pattern(buf, chunk, done, 0);
		if (pwrite(fd, buf, chunk, (off_t)done) != (ssize_t)chunk)
			die("pwrite 失败 @%llu: %s", done, strerror(errno));
	}
	fsync(fd);
	t1 = now_sec();
	printf("顺序写: %llu MiB, %.0f MiB/s\n", size_mb,
	       (double)size_mb / (t1 - t0));

	/* 顺序读（先清页缓存，保证真的落到驱动） */
	if (ioctl(fd, BLKFLSBUF, 0) < 0)
		die("BLKFLSBUF 失败: %s", strerror(errno));
	t0 = now_sec();
	for (done = 0; done < size; done += IO_CHUNK) {
		size_t chunk = (size - done > IO_CHUNK) ? IO_CHUNK : (size_t)(size - done);

		if (pread(fd, buf, chunk, (off_t)done) != (ssize_t)chunk)
			die("pread 失败 @%llu: %s", done, strerror(errno));
	}
	t1 = now_sec();
	printf("顺序读: %llu MiB, %.0f MiB/s\n", size_mb,
	       (double)size_mb / (t1 - t0));
	close(fd);

	/* 4 KiB 随机读 */
	if (rand_ops) {
		unsigned int i;
		unsigned long long blocks = size >> 12;
		char *blk = malloc(4096);

		if (!blk)
			die("malloc 失败");

		fd = open_dev(cfg, 0);
		/* 清缓存，避免全打在页缓存上 */
		ioctl(fd, BLKFLSBUF, 0);
		srand(12345);
		t0 = now_sec();
		for (i = 0; i < rand_ops; i++) {
			unsigned long long b = ((unsigned long long)rand() * RAND_MAX + rand()) % blocks;

			if (pread(fd, blk, 4096, (off_t)(b << 12)) != 4096)
				die("4K pread 失败 @%llu", b << 12);
		}
		t1 = now_sec();
		printf("4K 随机读: %u 次, %.0f IOPS, %.1f MiB/s\n", rand_ops,
		       rand_ops / (t1 - t0), rand_ops * 4096.0 / (t1 - t0) / 1048576.0);
		close(fd);
		free(blk);
	}

	free(buf);
	return 0;
}

/* ------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
	struct config cfg = { DEFAULT_DEV, NULL };
	char sysbuf[256];
	const char *cmd;
	int i;

	if (argc < 2) {
		usage(argv[0]);
		return 2;
	}

	/* 先剥掉全局选项，命令和参数按位置解析 */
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
	cfg.sysfs = sysfs_dir(cfg.dev, sysbuf, sizeof(sysbuf));
	if (!cfg.sysfs)
		die("设备路径太长: %s", cfg.dev);

	/* 命令名先校验，避免打错命令时报成"打开设备失败" */
	if (strcmp(cmd, "info") && strcmp(cmd, "stat") && strcmp(cmd, "write") &&
	    strcmp(cmd, "read") && strcmp(cmd, "verify") && strcmp(cmd, "zero") &&
	    strcmp(cmd, "trim") && strcmp(cmd, "flush") && strcmp(cmd, "bench")) {
		fprintf(stderr, "错误: 不认识的命令 \"%s\"\n\n", cmd);
		usage(argv[0]);
		return 2;
	}

	if (!strcmp(cmd, "info"))
		return cmd_info(&cfg);

	if (!strcmp(cmd, "stat"))
		return cmd_stat(&cfg);

	if (!strcmp(cmd, "flush"))
		return cmd_flush(&cfg);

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

	/* write/read/verify/zero/trim 都需要 <偏移> <长度> */
	if (i + 2 >= argc) {
		fprintf(stderr, "错误: 命令 %s 需要 <偏移> <长度>\n\n", cmd);
		usage(argv[0]);
		return 2;
	}

	{
		unsigned long long off = parse_size(argv[i + 1], "偏移");
		unsigned long long len = parse_size(argv[i + 2], "长度");
		unsigned int seed = 1;

		if (!strcmp(cmd, "write") && i + 3 < argc)
			seed = (unsigned int)parse_size(argv[i + 3], "图案");
		if (!strcmp(cmd, "verify") && i + 3 < argc)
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
