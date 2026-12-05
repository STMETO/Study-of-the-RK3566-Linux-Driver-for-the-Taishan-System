/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vblk - 虚拟 RAM 块设备（blk-mq 教学驱动）
 *
 * 这个驱动不属于任何"总线"，它不操作任何硬件寄存器、不接任何中断线，
 * 而是用内核里的一块内存（vmalloc）假装成一块磁盘。
 *
 * 为什么要写它：
 *   字符设备驱动里，用户 read()/write() 会直接进到你写的 fops->read/write，
 *   中间几乎没有别人插手。块设备完全不一样：用户 read()/write() 先被 VFS
 *   和页缓存接住，再被"通用块层"打包成 bio、request 排队，最后才交到驱动
 *   手里。驱动看到的是"扇区区间 + 内存页"，不是用户缓冲区指针。
 *
 *   所以块设备驱动的入口不是 read/write，而是 queue_rq。这个文件就是用来
 *   把这条链路跑通的最小样本。
 *
 * 和内核自带 brd（/dev/ram0）的区别：
 *   - brd 用的是 bio-based 老接口（block_device_operations.submit_bio），
 *     收到的是 struct bio；
 *   - 本驱动用的是 blk-mq 新接口（blk_mq_ops.queue_rq），收到的是
 *     struct request，和 eMMC / NVMe / virtio-blk 驱动是同一套模型。
 *
 * 结构体关系（看代码时对照着看）：
 *
 *   struct vblk_dev
 *     ├── struct blk_mq_tag_set  每个队列有多少 tag（能同时有多少个在途请求）
 *     ├── struct gendisk *      "一块盘"，对应 /dev/vblk0 与 /sys/block/vblk0
 *     └── u8 *data              vmalloc 出来的后端内存，就是"磁盘内容"
 *
 *   申请顺序：vmalloc → tag_set → blk_mq_alloc_disk → register_blkdev
 *            → 填 gendisk → device_add_disk
 *   释放顺序：del_gendisk → put_disk → blk_mq_free_tag_set
 *            → unregister_blkdev → vfree
 */

#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/atomic.h>
#include <linux/blkdev.h>
#include <linux/blk-mq.h>
#include <linux/bio.h>
#include <linux/highmem.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/of.h>

#include "vblk_uapi.h"

/* 一次请求最多 1024 个扇区（512 KiB），够大又不至于让单次 memcpy 太久 */
// 单个普通读写请求允许包含的最大扇区数
#define VBLK_MAX_HW_SECTORS 1024
/* 一次请求最多 128 个段（bio_vec），每个段一段物理内存 */
// 本设备一个 request 最多能接受 128 个离散物理内存片段
#define VBLK_MAX_SEGMENTS 128

/*
 * 驱动的私有结构，platform probe 里申请，挂在 platform device 上。
 */
struct vblk_dev {
	struct device *dev;		/* platform device，用于 dev_err() 等日志 */
	struct gendisk *disk;		/* 一块盘：/dev/vblk0 + /sys/block/vblk0 */
	struct blk_mq_tag_set tag_set;	/* blk-mq 的 tag 池（队列深度） */
	u8 *data;			/* 后端内存，就是"磁盘内容" */
	size_t size;			/* 后端大小（字节） */
	int major;			/* 动态申请到的块设备主设备号 */
	bool readonly;			/* 是否只读（来自模块参数） */

	/* 统计信息：queue_rq 可能被多个 CPU 同时调用，所以用原子变量 */
	atomic64_t stat_reads;
	atomic64_t stat_writes;
	atomic64_t stat_read_bytes;
	atomic64_t stat_write_bytes;
	atomic64_t stat_flushes;
	atomic64_t stat_discards;
	atomic64_t stat_write_zeroes;
};

/* ---------------------------------------------------------------------------
 * 模块参数
 *
 * size_mb：磁盘大小（MiB），0 表示"优先用设备树 size-mb，再回落到默认值"
 * readonly：1 表示这块盘只读，写请求直接返回 BLK_STS_READ_ONLY
 * ------------------------------------------------------------------------- */
static unsigned int size_mb;
module_param(size_mb, uint, 0444);
MODULE_PARM_DESC(size_mb, "RAM disk size in MiB (0 = device tree size-mb, default 16)");

static bool readonly;
module_param(readonly, bool, 0644);
MODULE_PARM_DESC(readonly, "Register the disk as read-only (default 0)");

/* ---------------------------------------------------------------------------
 * 小工具函数
 * ------------------------------------------------------------------------- */

/*
 * vblk_sector_to_off - 将块层扇区号换算成后端内存的字节偏移
 * @sector：块层标准扇区号，sector_t 是无符号类型
 *
 * 返回：对应的字节偏移，用于定位 priv->data 里面的位置
 */
static inline unsigned long vblk_sector_to_off(sector_t sector)
{
	/*
	* SECTOR_SHIFT：内核宏，代表一个扇区占多少 bit 的移位。
	* 标准值是 9，也就是 2^9 = 512 字节，对应块设备标准扇区大小。
	* sector << SECTOR_SHIFT 等价于 sector * 512。
	*
	* (u64)sector：先强转成 64 位无符号整数，防止 sector 左移时溢出；
	* 再转成 unsigned long 返回，作为内存偏移。
	*/
	return (unsigned long)((u64)sector << SECTOR_SHIFT);
}
 

/*
 * 检查一个请求的扇区区间是否落在容量内。
 * 注意 blk_rq_pos() 返回起始扇区，blk_rq_sectors() 返回扇区个数；
 * 两者都是以 512 字节为单位，这是块设备层的硬约定。
 */
/*
 * vblk_request_in_range - 校验一个块请求的扇区范围是否在磁盘容量之内
 * @priv: 驱动私有设备上下文，包含 disk、容量等信息
 * @rq: 待校验的块 I/O 请求
 *
 * 返回 true：请求全部扇区都在盘容量范围内；false：越界，不能执行
 */
static bool vblk_request_in_range(struct vblk_dev *priv, struct request *rq)
{
	// blk_rq_pos(rq)：拿到这个请求的起始扇区号，sector_t 是无符号类型
	sector_t start = blk_rq_pos(rq);
	// blk_rq_sectors(rq)：这个请求一共要访问多少个扇区
	unsigned int nr = blk_rq_sectors(rq);
	// 计算请求的结束边界：start + 扇区数量
	sector_t end = start + nr;

	/*
	* 无符号数溢出防御：
	* sector_t 是无符号整型。如果 start 很大，加上 nr 之后发生回绕，
	* 结果会变成一个很小的值，此时 end < start。
	* 这种情况属于非法范围，直接判定越界。
	*/
	if (end < start)
		return false;

	/*
	* get_capacity() 返回整块盘的总扇区数（同样以 512 字节扇区为单位）。
	* 约定：合法扇区范围是 [0, capacity)，end 是“最后一个扇区 + 1”，
	* 所以只要 end <= 总容量，整个请求就落在盘内。
	*/
	return end <= get_capacity(priv->disk);
}
 
/*
 * 把后端内存清 0。
 * DISCARD 和 WRITE_ZEROES 在 RAM 盘上没有"真擦除"可言，清 0 是最直观的语义：
 * 用户执行 blkdiscard / BLKZEROOUT 之后，读回来就是 0。
 */
/*
 * vblk_zero_range - 把 vblk 后端内存中指定扇区范围清零
 * @priv: vblk 设备私有上下文
 * @sector: 起始扇区号（块层标准，512 字节为一个扇区）
 * @nr_sectors: 需要清零的连续扇区数量
 *
 * 用途：处理 REQ_OP_DISCARD、REQ_OP_WRITE_ZEROES，在这个虚拟盘上实现“清零”语义。
 * 注意：真实 SSD/eMMC 的 discard 一般不是主机主动清零内存，而是通知闪存回收；
 *       write-zeroes 才是要求读出为 0，vblk 这里统一用 memset 模拟。
 */
 static void vblk_zero_range(struct vblk_dev *priv, sector_t sector,
	unsigned int nr_sectors)
{
	// 将起始扇区换算成后端内存 priv->data 内的字节偏移
	unsigned long off = vblk_sector_to_off(sector);
	// 计算一共要清零多少字节：扇区数量 × 512
	size_t len = (size_t)nr_sectors << SECTOR_SHIFT;

	// 如果起始偏移已经超出盘总大小，直接返回，无需处理
	if (off >= priv->size)
		return;
	/*
	* 边界裁剪：如果范围末尾超过磁盘容量，截断长度，
	* 防止 memset 越界访问 vmalloc 内存，造成内存破坏。
	*/
	if (off + len > priv->size)
		len = priv->size - off;

	// 从 priv->data + off 开始，连续 len 字节填充 0
	memset(priv->data + off, 0, len);
}


/*
 * 真正的数据搬运：把请求里的每个段（bio_vec）和内存里的对应区间对拷。
 *
 * 一个 request 可能包含多个段，每段是"某个物理页 + 页内偏移 + 长度"。
 * 内核之所以不直接给用户缓冲区指针，是因为数据可能来自页缓存、文件系统
 * 的页、或者 DMA 缓冲区——统一用页来描述，驱动就不用关心它们从哪来。
 *
 * kmap_local_page() 在 64 位架构上通常只是空操作（highmem 不存在），
 * 但写法必须这样，否则 32 位带 highmem 的架构上会拿到空指针。
 */
/*
 * vblk_transfer - 完成 request 内全部段的数据搬运
 * @priv: vblk 设备私有数据，包含后端内存
 * @rq: 当前正在处理的块 I/O 请求
 * @write: true = 写（从 bio 页拷贝到 vblk 后端内存）；false = 读（从 vblk 后端拷贝到 bio 页）
 *
 * 一个 request 可能由多个 bio_vec（段）组成，每一段对应一个物理页 + 页内偏移 + 长度；
 * 本函数遍历所有段，依次做内存拷贝，同时移动后端内存偏移。
 */
static void vblk_transfer(struct vblk_dev *priv, struct request *rq, bool write)
{
	// req_iterator：rq_for_each_segment 遍历器的迭代上下文
	struct req_iterator iter;
	// bio_vec：描述一段离散内存：page、页内偏移 bv_offset、长度 bv_len
	struct bio_vec bvec;
	// 该请求起始扇区号
	sector_t sector = blk_rq_pos(rq);
	// 把起始扇区换算成 vblk 后端内存的字节偏移
	unsigned long off = vblk_sector_to_off(sector);

	/*
	* rq_for_each_segment：遍历 request 里所有 bio_vec
	* 不管这个 request 是由一个还是多个 bio 合并而来，都会把所有内存段依次吐出
	* bvec 是当前段，iter 保存遍历状态
	*/
	rq_for_each_segment(bvec, rq, iter) {
		// 当前这一段的字节长度
		unsigned int len = bvec.bv_len;
		/*
		* kmap_local_page：把这个 page 映射到内核虚拟地址
		* 64 位无 highmem 场景下通常只是简单返回 page 的虚拟地址；
		* 32 位 highmem 场景下会建立临时映射。
		* local 版本绑定当前上下文，必须配对 kunmap_local，不能跨上下文使用。
		*/
		void *page_addr = kmap_local_page(bvec.bv_page);
		// 定位到这段数据在 page 内部的起始地址
		void *buf = page_addr + bvec.bv_offset;

		if (write) {
			// 写：来自块层页缓存的数据 → 拷贝到 vblk 的后端内存
			// void *memcpy(void *dest, const void *src, size_t n);
			memcpy(priv->data + off, buf, len);
			// 累加写字节统计，原子变量，多 CPU 并发安全
			atomic64_add(len, &priv->stat_write_bytes);
		} else {
			// 读：vblk 后端内存 → 拷贝到块层提供的页缓存
			memcpy(buf, priv->data + off, len);
			// 累加读字节统计
			atomic64_add(len, &priv->stat_read_bytes);
		}

		// 释放本次 kmap_local_page 建立的映射，必须成对
		kunmap_local(page_addr);
		// 偏移向后推进，处理下一个内存段
		off += len;
	}
}
 

/* ---------------------------------------------------------------------------
 * blk-mq 的请求处理入口
 *
 * 通用块层把合并、排队、调度都做完之后，会调用 queue_rq 把 request 交给驱动。
 * 我们这个"设备"是内存，没有真正的异步，所以直接在函数里处理完并
 * blk_mq_end_request()，不需要中断、不需要完成回调。
 *
 * queue_rq 的返回值含义：返回 BLK_STS_OK 表示"请求已接收/已处理完"；
 * 返回其它 blk_status 表示"这个请求我收下了但失败了"，块层会用这个状态
 * 结束请求。只有自己重新入队/异步完成时才需要特殊的返回。
 * ------------------------------------------------------------------------- */
/*
 * vblk_queue_rq - blk-mq 驱动的核心 I/O 下发回调
 * @hctx: 硬件队列上下文（hardware queue context），代表一个 blk-mq 硬件队列
 * @bd: 队列下发描述符，里面包含待处理的 request 以及下发标记
 *
 * 返回值：blk_status_t，返回 BLK_STS_OK 代表驱动收下这个请求；
 *        注意：不是 I/O 成功与否的状态，I/O 结果由 blk_mq_end_request 的第二个参数带回。
 *
 * 整体流程：
 * 1. 从 bd 取出 request，从 request 队列拿到驱动私有数据 vblk_dev
 * 2. 标记请求开始执行（启动超时、统计）
 * 3. 校验请求扇区范围是否在磁盘容量之内，越界标记 IOERR
 * 4. 根据 req_op(rq) 判断请求类型，分别处理读、写、flush、discard、write-zeroes
 * 5. 调用 blk_mq_end_request 通知块层本次 I/O 完成，带上成功/失败状态
 */
 static blk_status_t vblk_queue_rq(struct blk_mq_hw_ctx *hctx,
	const struct blk_mq_queue_data *bd)
{
	// 从下发描述符取出块层封装好的 I/O 请求
	struct request *rq = bd->rq;
	// rq->q 是该请求对应的 request_queue；queuedata 是我们在 blk_mq_alloc_disk 传入的私有指针
	struct vblk_dev *priv = rq->q->queuedata;
	// 初始化 I/O 状态，默认成功
	blk_status_t status = BLK_STS_OK;

	/*
	* blk_mq_start_request：通知块层，这个请求正式开始处理
	* 作用：
	*   - 开启这个 request 的超时计时器，如果驱动迟迟不结束，块层会触发超时处理
	*   - 更新块层内部 I/O 统计、时间戳
	* 契约：只要请求被驱动收下，必须配对调用 blk_mq_end_request，否则会超时告警、资源泄漏
	*/
	blk_mq_start_request(rq);

	/*
	* 校验请求访问范围：起始扇区 + 扇区数量不能超出磁盘总容量
	* 防止上层下发越界访问，造成 vmalloc 内存越界访问
	*/
	if (!vblk_request_in_range(priv, rq)) {
		// 限速打印错误，避免大量并发越界刷屏
		dev_err_ratelimited(priv->dev,
			"request out of range: sector=%llu nr=%u capacity=%llu\n",
			(unsigned long long)blk_rq_pos(rq),
			blk_rq_sectors(rq),
			(unsigned long long)get_capacity(priv->disk));
		// 标记 I/O 为 IO 错误，后续传给 blk_mq_end_request
		status = BLK_STS_IOERR;
		goto out;
	}

	/*
	* req_op(rq)：取出 request 的操作类型
	* 块设备层把各类块操作统一封装成 request，不再只有普通 read/write
	* 常见：读、写、刷缓存、丢弃、写零；驱动必须显式处理，不认识的返回不支持
	*/
	switch (req_op(rq)) {
	case REQ_OP_READ:
		// 数据从 vblk 后端内存拷贝到请求提供的页缓存
		vblk_transfer(priv, rq, false);
		// 原子计数：读请求次数 +1，多 CPU 并发安全
		atomic64_inc(&priv->stat_reads);
		break;

	case REQ_OP_WRITE:
		/*
		* 虽然前面 set_disk_ro 会让块层提前拦截写打开，但做防御：
		* 如果是只读盘，直接返回 IOERR，避免篡改后端内存
		* 备注：部分内核版本没有 BLK_STS_READ_ONLY，这里统一用 IOERR
		*/
		if (priv->readonly) {
			status = BLK_STS_IOERR;
			break;
		}
		// 数据从请求页缓存拷贝到 vblk 后端内存
		vblk_transfer(priv, rq, true);
		atomic64_inc(&priv->stat_writes);
		break;

	case REQ_OP_FLUSH:
		/*
		* FLUSH：刷写缓存命令，对应 fsync / sync 触发的刷盘
		* 真实磁盘：把设备内部缓存持久化到介质
		* vblk 是内存盘，没有独立硬件缓存，本身就是持久的，无需实际动作
		* 只计数，方便调试观察上层是否下发 flush
		*/
		atomic64_inc(&priv->stat_flushes);
		break;

	case REQ_OP_DISCARD:
		/*
		* DISCARD：丢弃范围，用户工具 blkdiscard、文件系统 trim 会下发
		* 真实 SSD：通知闪存该范围可以擦除回收
		* vblk 语义：把这段内存清零，后续读返回 0
		*/
		vblk_zero_range(priv, blk_rq_pos(rq), blk_rq_sectors(rq));
		atomic64_inc(&priv->stat_discards);
		break;

	case REQ_OP_WRITE_ZEROES:
		/*
		* WRITE_ZEROES：批量写零，对应 BLKZEROOUT ioctl、mkfs 快速清零
		* 和 discard 语义区分：业务明确要求该范围读出来是 0；
		* 在本驱动里实现一样是 memset 清零
		*/
		vblk_zero_range(priv, blk_rq_pos(rq), blk_rq_sectors(rq));
		atomic64_inc(&priv->stat_write_zeroes);
		break;

	default:
		// 驱动不认识的操作码，标记不支持
		status = BLK_STS_NOTSUPP;
		break;
	}

	out:
	/*
	* blk_mq_end_request：通知 blk-mq 框架 I/O 完成
	* 第二个参数 status：本次 I/O 的结果（成功 / IOERR / NOTSUPP 等）
	* 框架内部：释放 tag、清除超时计时器、向上通知 bio 完成，回调 VFS
	*/
	blk_mq_end_request(rq, status);
	/*
	* 返回 BLK_STS_OK：含义是【驱动成功接收并处理了这个请求】
	* 不是 I/O 成功；哪怕 I/O 失败，只要驱动正常收尾，这里依然返回 OK
	* 如果返回非 OK，代表驱动暂时无法处理，块层可能重新排队重试
	*/
	return BLK_STS_OK;
}


/* blk-mq 的操作集：本驱动只需要 queue_rq 一个回调 */
static const struct blk_mq_ops vblk_mq_ops = {
	.queue_rq = vblk_queue_rq,
};

/* ---------------------------------------------------------------------------
 * block_device_operations
 *
 * 注意这里没有 read/write！普通读写走的是 queue_rq。
 * 这里只放"打开/关闭/ioctl"这类不涉及数据搬运的杂事。
 * ------------------------------------------------------------------------- */
/*
 * vblk_open - 块设备 open 回调函数
 * @bdev: 块设备实例，代表本次打开的块设备
 * @mode: 打开模式标志，FMODE_READ / FMODE_WRITE 等
 *
 * 返回值：0 代表打开成功；负错误码代表打开失败
 *
 * 注册方式：放在 gendisk 的 fops，也就是 disk->fops->open
 * 当用户或者内核打开这个块设备时，块层会调用这个回调
 */
static int vblk_open(struct block_device *bdev, fmode_t mode)
{
	// 从 block_device 拿到 gendisk，再取出我们之前挂上去的私有设备指针
	struct vblk_dev *priv = bdev->bd_disk->private_data;

	/*
	* 如果设备标记为只读，并且本次打开请求带写权限，直接返回 EROFS（只读文件系统）
	*
	* 补充：前面还有 set_disk_ro()，它是块层层面的标记；
	* 这里是驱动自己再做一层拦截，属于双重防护。
	*/
	if (priv->readonly && (mode & FMODE_WRITE))
		return -EROFS;

	return 0;
}


static void vblk_release(struct gendisk *disk, fmode_t mode)
{
	/* 没有引用计数要维护，留个空实现便于阅读 */
}

/*
 * 块设备的 ioctl：块层先处理 BLK* 标准命令，遇到不认识的才转给这里。
 * 我们自定义一个 VBLK_IOC_GET_STATS，演示"块设备也能有私有 ioctl"。
 */
static int vblk_ioctl(struct block_device *bdev, fmode_t mode,
		      unsigned int cmd, unsigned long arg)
{
	struct vblk_dev *priv = bdev->bd_disk->private_data;
	struct vblk_stats stats;

	switch (cmd) {
	case VBLK_IOC_GET_STATS:
		memset(&stats, 0, sizeof(stats));
		stats.reads = atomic64_read(&priv->stat_reads);
		stats.writes = atomic64_read(&priv->stat_writes);
		stats.read_bytes = atomic64_read(&priv->stat_read_bytes);
		stats.write_bytes = atomic64_read(&priv->stat_write_bytes);
		stats.flushes = atomic64_read(&priv->stat_flushes);
		stats.discards = atomic64_read(&priv->stat_discards);
		stats.write_zeroes = atomic64_read(&priv->stat_write_zeroes);
		stats.size_bytes = priv->size;
		stats.readonly = priv->readonly ? 1 : 0;

		if (copy_to_user((void __user *)arg, &stats, sizeof(stats)))
			return -EFAULT;
		return 0;

	default:
		return -ENOTTY;
	}
}

static const struct block_device_operations vblk_fops = {
	.owner = THIS_MODULE,
	.open = vblk_open,
	.release = vblk_release,
	.ioctl = vblk_ioctl,
};

/* ---------------------------------------------------------------------------
 * sysfs 属性
 *
 * 块层自己会在 /sys/block/vblk0/ 下维护 stat（读写次数/扇区/耗时），
 * 我们额外加一个 stats 文件，把驱动内部计数暴露出来，方便板上观察。
 * ------------------------------------------------------------------------- */
static ssize_t stats_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct gendisk *disk = dev_to_disk(dev);
	struct vblk_dev *priv = disk->private_data;

	return sysfs_emit(buf,
			  "reads=%llu\n"
			  "writes=%llu\n"
			  "read_bytes=%llu\n"
			  "write_bytes=%llu\n"
			  "flushes=%llu\n"
			  "discards=%llu\n"
			  "write_zeroes=%llu\n"
			  "size_bytes=%zu\n"
			  "readonly=%u\n",
			  (unsigned long long)atomic64_read(&priv->stat_reads),
			  (unsigned long long)atomic64_read(&priv->stat_writes),
			  (unsigned long long)atomic64_read(&priv->stat_read_bytes),
			  (unsigned long long)atomic64_read(&priv->stat_write_bytes),
			  (unsigned long long)atomic64_read(&priv->stat_flushes),
			  (unsigned long long)atomic64_read(&priv->stat_discards),
			  (unsigned long long)atomic64_read(&priv->stat_write_zeroes),
			  priv->size, priv->readonly ? 1 : 0);
}
static DEVICE_ATTR_RO(stats);

static struct attribute *vblk_attrs[] = {
	&dev_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(vblk);

/* ---------------------------------------------------------------------------
 * platform 驱动：probe 里"造一块盘"
 * ------------------------------------------------------------------------- */
static int vblk_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct vblk_dev *priv;
	struct gendisk *disk;
	struct request_queue *q;
	unsigned int mb = VBLK_DEFAULT_SIZE_MB;
	u32 dt_size = 0;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;

	/* 容量优先级：设备树 size-mb > 模块参数 size_mb > 默认 16 MiB */
	if (!device_property_read_u32(dev, "size-mb", &dt_size) && dt_size)
		mb = dt_size;
	else if (size_mb)
		mb = size_mb;

	if (mb < 1 || mb > VBLK_MAX_SIZE_MB) {
		dev_err(dev, "invalid size %u MiB (allowed 1..%d)\n",
			mb, VBLK_MAX_SIZE_MB);
		return -EINVAL;
	}

	priv->size = (size_t)mb << 20;	// 左移 20 位，等价于乘以2^20, 16 << 20 = 16 MiB
	priv->readonly = readonly;

	/*
	 * 后端内存。vmalloc 分配的是虚拟连续、物理可以不连续的内存，
	 * 适合大块分配（kmalloc 最大只有几 MB）。内容不需要清零——
	 * 真实的磁盘刚拿到手也是"垃圾数据"，需要用户自己 mkfs。
	 */
	priv->data = vmalloc(priv->size);
	if (!priv->data) {
		dev_err(dev, "vmalloc(%zu) failed\n", priv->size);
		return -ENOMEM;
	}

	/*
	 * 第一步：申请 blk-mq 的 tag 池。
	 * 单队列 + 深度 128：意味着同时最多有 128 个 request 在途。
	 * 我们这个"设备"是同步内存拷贝，128 足够，也不至于占太多内存。
	 * BLK_MQ_F_SHOULD_MERGE这个队列允许块层做 I/O 合并（bio/request 合并）
	 */
	ret = blk_mq_alloc_sq_tag_set(&priv->tag_set, &vblk_mq_ops,
				      VBLK_DEFAULT_QUEUE_DEPTH,
				      BLK_MQ_F_SHOULD_MERGE);
	if (ret) {
		dev_err(dev, "blk_mq_alloc_sq_tag_set failed: %d\n", ret);
		goto err_vfree;
	}

	/*
	 * 第二步：分配 gendisk 和它的 request_queue。
	 * 第二个参数 queuedata 会原样出现在 queue_rq 的 rq->q->queuedata 里，
	 * 这是驱动拿到自己私有数据最常用的路径。
	 */
	// lk_mq_alloc_disk 内部会分配一个 request_queue
	// 把这个队列赋值给 `disk->queue`；
	// 同时把你传入的 `tag_set` 关联到这个队列；
	// 你之前传的 `queuedata` 也会挂在这个 queue 上
	disk = blk_mq_alloc_disk(&priv->tag_set, priv);
	if (IS_ERR(disk)) {
		ret = PTR_ERR(disk);
		dev_err(dev, "blk_mq_alloc_disk failed: %d\n", ret);
		goto err_tag_set;
	}
	priv->disk = disk;

	/*
	 * 第三步：申请主设备号。
	 * register_blkdev(0, ...) 中第一个参数传 0 表示"让内核动态分配"，
	 * 避免和 brd(1)、loop(7)、sd(8) 这些固定号冲突。
	 */
	priv->major = register_blkdev(0, VBLK_DRIVER_NAME);
	if (priv->major < 0) {
		ret = priv->major;
		dev_err(dev, "register_blkdev failed: %d\n", ret);
		goto err_disk;
	}

	/* 第四步：把 gendisk 填满 */
	disk->major = priv->major;
	disk->first_minor = 0;
	disk->minors = 1;		/* 1 = 不支持分区表（要分区就设成 16） */
	disk->fops = &vblk_fops;
	disk->private_data = priv;
	strscpy(disk->disk_name, VBLK_DISK_NAME, DISK_NAME_LEN);

	/*
	 * 容量单位是"512 字节扇区"，不是字节。
	 * 16 MiB = 32768 个扇区。
	 */
	set_capacity(disk, priv->size >> SECTOR_SHIFT);

	q = disk->queue;

	/*
	* 队列参数配置：
	* q 就是 disk->queue，也就是 blk-mq 的 request_queue。
	* 块层会拿这些参数做 I/O 校验、合并、对齐、调度。
	*/

	/*
	* 设置逻辑块大小 logical_block_size
	* 逻辑块：上层 VFS、用户态、文件系统看到的最小可寻址单元。
	* 对应 /sys/block/vblk0/queue/logical_block_size
	* 这里一般设为 512，也可以 4096；块层的 sector 计数基准依然是 512。
	*/
	blk_queue_logical_block_size(q, VBLK_SECTOR_SIZE);

	/*
	* 设置物理块大小 physical_block_size
	* 物理块：推荐的对齐/写入粒度。文件系统分区、块分配会尽量对齐到这个值，减少跨物理块写。
	* 这里设 PAGE_SIZE（4K）模拟“设备喜欢 4K 对齐”，只是给块层一个提示，不是硬件强制。
	*/
	blk_queue_physical_block_size(q, PAGE_SIZE);

	/*
	* max_hw_sectors：单个请求最多允许多少扇区。
	* 块层在合并 request 时不会造出超过这个上限的 I/O，防止驱动一次拷贝量太大。
	*/
	blk_queue_max_hw_sectors(q, VBLK_MAX_HW_SECTORS);

	/*
	* max_segments：单个 request 最多允许多少个离散 bio_vec 段。
	* 块层合并时控制散列表数量，避免驱动一次性遍历太多碎片。
	*/
	blk_queue_max_segments(q, VBLK_MAX_SEGMENTS);

	/*
	* QUEUE_FLAG_NONROT：非旋转设备（SSD/RAM 盘）。
	* 块层看到这个标记，就不会用机械盘的 IO 调度算法（比如传统 deadline 的寻道优化），
	* 也不会做旋转延迟相关统计。内存盘、SSD 都要开这个。
	*/
	blk_queue_flag_set(QUEUE_FLAG_NONROT, q);

	/*
	* QUEUE_FLAG_ADD_RANDOM：旧内核用来把磁盘 IO 时序噪声喂给内核随机池。
	* 内存盘 IO 没有真实硬件随机性，关掉，避免浪费 CPU。
	*/
	blk_queue_flag_clear(QUEUE_FLAG_ADD_RANDOM, q);

	/*
	* max_discard_sectors：单次 discard 最大扇区数。
	* 6.1 不再依靠 QUEUE_FLAG_DISCARD，只要这个值非 0，块层就认为设备支持 discard。
	* 设 UINT_MAX 表示不限制单次 discard 长度。
	*/
	blk_queue_max_discard_sectors(q, UINT_MAX);

	/*
	* max_write_zeroes_sectors：单次 WRITE_ZEROES 最大扇区。
	* 告诉块层我们支持批量写零，上层可以下发 WRITE_ZEROES 请求。
	*/
	blk_queue_max_write_zeroes_sectors(q, UINT_MAX);

	/*
	* blk_queue_write_cache(q, has_write_cache, needs_flush)
	* 参数含义：
	*   1. has_write_cache = true：设备存在写缓存（回写缓存）
	*   2. needs_flush     = false：这里简化：虽然声明有缓存，但不需要单独 FLUSH 命令才能持久化
	* 作用：块层会根据这个标记决定 fsync / sync 是否下发 FLUSH 请求。
	* 真实 eMMC：如果开启内部回写缓存，needs_flush 一般为 true，fsync 会发 FLUSH 给硬件。
	*/
	blk_queue_write_cache(q, true, false);

	/*
	* set_disk_ro：设置整块 disk 只读。
	* 块层在 open 阶段就拦截写打开，同时影响块层策略；
	* 驱动里面再做一层防御，双重保险。
	*/
	set_disk_ro(disk, priv->readonly);


	/*
	 * 第五步：把盘注册进块层，设备节点 /dev/vblk0 就此出现。
	 * 第三个参数是 sysfs 属性组，会出现在 /sys/block/vblk0/ 下。
	 */
	ret = device_add_disk(dev, disk, vblk_groups);
	if (ret) {
		dev_err(dev, "device_add_disk failed: %d\n", ret);
		goto err_blkdev;
	}

	platform_set_drvdata(pdev, priv);

	dev_info(dev,
		 "vblk0 ready: %u MiB, %llu sectors, major=%d, queue_depth=%d, readonly=%d\n",
		 mb, (unsigned long long)get_capacity(disk), priv->major,
		 VBLK_DEFAULT_QUEUE_DEPTH, priv->readonly ? 1 : 0);

	return 0;

err_blkdev:
	unregister_blkdev(priv->major, VBLK_DRIVER_NAME);
err_disk:
	put_disk(priv->disk);
err_tag_set:
	blk_mq_free_tag_set(&priv->tag_set);
err_vfree:
	vfree(priv->data);
	return ret;
}

/*
 * 卸载。顺序很重要，和 probe 严格相反：
 *   1. del_gendisk()：从块层摘掉这块盘，等所有在途 I/O 结束、/dev 节点消失
 *   2. put_disk()：释放 gendisk 和它的 queue
 *   3. blk_mq_free_tag_set()：释放 tag 池
 *   4. unregister_blkdev()：还回主设备号
 *   5. vfree()：释放后端内存
 *
 * 如果盘还挂着文件系统（umount 之前 rmmod），del_gendisk 会失败/卡住，
 * 所以板上一定要先 umount 再 rmmod。
 */
static int vblk_remove(struct platform_device *pdev)
{
	struct vblk_dev *priv = platform_get_drvdata(pdev);

	dev_info(&pdev->dev,
		 "vblk0 removing: reads=%llu writes=%llu discards=%llu flushes=%llu\n",
		 (unsigned long long)atomic64_read(&priv->stat_reads),
		 (unsigned long long)atomic64_read(&priv->stat_writes),
		 (unsigned long long)atomic64_read(&priv->stat_discards),
		 (unsigned long long)atomic64_read(&priv->stat_flushes));

	del_gendisk(priv->disk);// 将磁盘从 Linux 块设备子系统中注销，使其不再作为正常可访问的磁盘对外提供服务
	put_disk(priv->disk);	// 减少 gendisk 对象的引用计数，当最后一个引用被释放时，才真正释放相关对象资源
	blk_mq_free_tag_set(&priv->tag_set);
	unregister_blkdev(priv->major, VBLK_DRIVER_NAME);
	vfree(priv->data);

	return 0;
}

static const struct of_device_id vblk_of_match[] = {
	{ .compatible = "work,vblk" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, vblk_of_match);

static struct platform_driver vblk_driver = {
	.probe = vblk_probe,
	.remove = vblk_remove,
	.driver = {
		.name = VBLK_DRIVER_NAME,
		.of_match_table = vblk_of_match,
	},
};
module_platform_driver(vblk_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("fxy");
MODULE_DESCRIPTION("Virtual RAM block device (blk-mq teaching driver)");
MODULE_ALIAS("platform:" VBLK_DRIVER_NAME);
