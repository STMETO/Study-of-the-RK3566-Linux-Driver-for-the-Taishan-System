/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * vblk_uapi.h - vblk 驱动与用户态 CLI 共享的常量 / 结构体
 *
 * 块设备不像字符设备那样需要自己发明 read/write 协议：
 *   - 普通读写就是 open/read/write/pread/pwrite，由块层处理；
 *   - 容量、块大小这些信息走块层标准 ioctl（BLKGETSIZE64 / BLKSSZGET）；
 *   - 只有"驱动私有的控制"才需要在 fops->ioctl 里自定义。
 *
 * 本文件里只有一个自定义 ioctl：VBLK_IOC_GET_STATS。
 * 它演示块设备也能像字符设备一样，用 _IOR/_IOW 定义私有命令。
 */

#ifndef _VBLK_UAPI_H
#define _VBLK_UAPI_H

#include <linux/types.h>
#include <linux/ioctl.h>

/* 驱动名：platform bus 上的设备名、module 名、/proc/devices 里的名字 */
#define VBLK_DRIVER_NAME	"vblk"

/* 磁盘名：出现在 /dev/vblk0 和 /sys/block/vblk0 */
#define VBLK_DISK_NAME		"vblk0"

/* 扇区大小：块设备层里 capacity / 请求位置都以 512 字节为单位 */
#define VBLK_SECTOR_SIZE	512

/* 默认容量与上限（MiB） */
#define VBLK_DEFAULT_SIZE_MB	16
#define VBLK_MAX_SIZE_MB	1024

/* blk-mq 单队列的 tag 深度：同时最多多少个 request 在途 */
#define VBLK_DEFAULT_QUEUE_DEPTH 128

/*
 * 驱动内部统计。用户态用 ioctl(fd, VBLK_IOC_GET_STATS, &stats) 取。
 * 这些数字和 /sys/block/vblk0/stats 里的是同一份数据。
 */
struct vblk_stats {
	__u64 reads;		/* READ 请求个数 */
	__u64 writes;		/* WRITE 请求个数 */
	__u64 read_bytes;	/* 累计读出字节数 */
	__u64 write_bytes;	/* 累计写入字节数 */
	__u64 flushes;		/* FLUSH 请求个数（fsync 触发） */
	__u64 discards;		/* DISCARD 请求个数（blkdiscard 触发） */
	__u64 write_zeroes;	/* WRITE_ZEROES 请求个数（BLKZEROOUT 触发） */
	__u64 size_bytes;	/* 磁盘容量（字节） */
	__u32 readonly;		/* 1 = 只读 */
	__u32 reserved;		/* 对齐用，保证结构体 8 字节对齐 */
};

#define VBLK_IOC_MAGIC		'V'

/* 取驱动统计（_IOR：数据从内核读到用户态） */
#define VBLK_IOC_GET_STATS	_IOR(VBLK_IOC_MAGIC, 0x01, struct vblk_stats)

#endif /* _VBLK_UAPI_H */
