/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vloop_uapi.h - vloop 驱动与用户态 CLI 共享的 ABI
 *
 * 和 vblk 一样，这个工程"几乎不需要私有接口"：
 *   - 数据读写：普通 pread/pwrite（走页缓存 -> 通用块层 -> queue_rq）
 *   - 容量/块大小：BLKGETSIZE64 / BLKSSZGET
 *   - 丢弃/清零：BLKDISCARD / BLKZEROOUT
 *
 * 私有 ioctl 只有两个，对应 loop 设备的 LOOP_SET_CAPACITY / LOOP_SET_FD 思路：
 *   - GET_STATS：读驱动统计
 *   - TRUNCATE ：改后端文件大小并同步块设备容量（相当于 LOOP_SET_CAPACITY）
 */

#ifndef _VLOOP_UAPI_H
#define _VLOOP_UAPI_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define VLOOP_DRIVER_NAME	"vloop"
#define VLOOP_DISK_NAME		"vloop0"

/* 块设备的最小寻址单位，块层硬约定 */
#define VLOOP_SECTOR_SIZE	512

/* 一次请求最多多少个扇区 / 多少个 bio_vec 段 */
#define VLOOP_MAX_HW_SECTORS	1024
#define VLOOP_MAX_SEGMENTS	128

/* 队列深度：同一时刻最多多少个 request 在途 */
#define VLOOP_DEFAULT_QUEUE_DEPTH 128

/* 后端文件大小上限（MiB），防止手滑 truncate 出一个巨大的文件 */
#define VLOOP_MAX_SIZE_MB	4096

/*
 * 驱动统计。
 * size_bytes 是"当前容量"，backing_bytes 是"后端文件实际大小"——
 * 正常情况下两者相等；TRUNCATE 之后如果块设备还没重新扫描，
 * 可能短暂不一致，这个字段就是给用户态对照用的。
 */
struct vloop_stats {
	__u64 reads;
	__u64 writes;
	__u64 read_bytes;
	__u64 write_bytes;
	__u64 flushes;
	__u64 discards;
	__u64 zeroes;
	__u64 size_bytes;
	__u64 backing_bytes;
	__u32 readonly;
	__u32 reserved;
};

#define VLOOP_IOC_MAGIC 'L'

/* 读统计 */
#define VLOOP_IOC_GET_STATS	_IOR(VLOOP_IOC_MAGIC, 0x01, struct vloop_stats)

/*
 * 调整后端文件大小（参数是 __u64，单位字节，需 512 对齐）。
 * 驱动会 vfs_truncate() 后端文件，然后 set_capacity_and_notify() 更新容量。
 * 效果等价于 loop 的 LOOP_SET_CAPACITY。
 */
#define VLOOP_IOC_TRUNCATE	_IOW(VLOOP_IOC_MAGIC, 0x02, __u64)

#endif /* _VLOOP_UAPI_H */
