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
#define VBLK_MAX_HW_SECTORS 1024
/* 一次请求最多 128 个段（bio_vec），每个段一段物理内存 */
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

/* 把"扇区号"换算成后端内存里的字节偏移 */
static inline unsigned long vblk_sector_to_off(sector_t sector)
{
	return (unsigned long)((u64)sector << SECTOR_SHIFT);
}

/*
 * 检查一个请求的扇区区间是否落在容量内。
 * 注意 blk_rq_pos() 返回起始扇区，blk_rq_sectors() 返回扇区个数；
 * 两者都是以 512 字节为单位，这是块设备层的硬约定。
 */
static bool vblk_request_in_range(struct vblk_dev *priv, struct request *rq)
{
	sector_t start = blk_rq_pos(rq);
	unsigned int nr = blk_rq_sectors(rq);
	sector_t end = start + nr;

	/* 起点溢出也当成越界（整数回绕的防御） */
	if (end < start)
		return false;

	return end <= get_capacity(priv->disk);
}

/*
 * 把后端内存清 0。
 * DISCARD 和 WRITE_ZEROES 在 RAM 盘上没有"真擦除"可言，清 0 是最直观的语义：
 * 用户执行 blkdiscard / BLKZEROOUT 之后，读回来就是 0。
 */
static void vblk_zero_range(struct vblk_dev *priv, sector_t sector,
			    unsigned int nr_sectors)
{
	unsigned long off = vblk_sector_to_off(sector);
	size_t len = (size_t)nr_sectors << SECTOR_SHIFT;

	if (off >= priv->size)
		return;
	if (off + len > priv->size)
		len = priv->size - off;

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
static void vblk_transfer(struct vblk_dev *priv, struct request *rq, bool write)
{
	struct req_iterator iter;
	struct bio_vec bvec;
	sector_t sector = blk_rq_pos(rq);
	unsigned long off = vblk_sector_to_off(sector);

	rq_for_each_segment(bvec, rq, iter) {
		unsigned int len = bvec.bv_len;
		void *page_addr = kmap_local_page(bvec.bv_page);
		void *buf = page_addr + bvec.bv_offset;

		if (write) {
			memcpy(priv->data + off, buf, len);
			atomic64_add(len, &priv->stat_write_bytes);
		} else {
			memcpy(buf, priv->data + off, len);
			atomic64_add(len, &priv->stat_read_bytes);
		}

		kunmap_local(page_addr);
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
static blk_status_t vblk_queue_rq(struct blk_mq_hw_ctx *hctx,
				  const struct blk_mq_queue_data *bd)
{
	struct request *rq = bd->rq;
	struct vblk_dev *priv = rq->q->queuedata;
	blk_status_t status = BLK_STS_OK;

	/*
	 * 告诉块层"这个请求开始执行了"：启动超时计时、更新统计。
	 * 每个 request 都必须配对调用，否则会触发 blk-mq 的告警。
	 */
	blk_mq_start_request(rq);

	if (!vblk_request_in_range(priv, rq)) {
		dev_err_ratelimited(priv->dev,
				    "request out of range: sector=%llu nr=%u capacity=%llu\n",
				    (unsigned long long)blk_rq_pos(rq),
				    blk_rq_sectors(rq),
				    (unsigned long long)get_capacity(priv->disk));
		status = BLK_STS_IOERR;
		goto out;
	}

	/*
	 * request 的操作码。块层把 FLUSH / DISCARD / WRITE_ZEROES 这些
	 * "非普通读写"也编码成 request，驱动必须逐个处理，否则会被当成错误。
	 */
	switch (req_op(rq)) {
	case REQ_OP_READ:
		vblk_transfer(priv, rq, false);
		atomic64_inc(&priv->stat_reads);
		break;

	case REQ_OP_WRITE:
		/*
		 * 正常情况下到不了这里：set_disk_ro() 之后块层会直接拒绝写。
		 * 但还是防御一下，返回 IOERR 让上层看到失败而不是"写成功"。
		 * （6.1 没有 BLK_STS_READ_ONLY 这个值）
		 */
		if (priv->readonly) {
			status = BLK_STS_IOERR;
			break;
		}
		vblk_transfer(priv, rq, true);
		atomic64_inc(&priv->stat_writes);
		break;

	case REQ_OP_FLUSH:
		/*
		 * FLUSH 是"把写缓存刷到介质"。内存盘本来就没有缓存，
		 * 直接成功即可；这里只记一笔，方便在 sysfs 里看到它确实来过。
		 */
		atomic64_inc(&priv->stat_flushes);
		break;

	case REQ_OP_DISCARD:
		/* blkdiscard / BLKDISCARD 走这里 */
		vblk_zero_range(priv, blk_rq_pos(rq), blk_rq_sectors(rq));
		atomic64_inc(&priv->stat_discards);
		break;

	case REQ_OP_WRITE_ZEROES:
		/* BLKZEROOUT / mkfs 前的清盘走这里 */
		vblk_zero_range(priv, blk_rq_pos(rq), blk_rq_sectors(rq));
		atomic64_inc(&priv->stat_write_zeroes);
		break;

	default:
		status = BLK_STS_NOTSUPP;
		break;
	}

out:
	blk_mq_end_request(rq, status);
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
static int vblk_open(struct block_device *bdev, fmode_t mode)
{
	struct vblk_dev *priv = bdev->bd_disk->private_data;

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

	priv->size = (size_t)mb << 20;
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
	 * 队列参数：
	 *   logical_block_size：用户态能看到的最小访问单位（/sys/block/vblk0/queue/logical_block_size）
	 *   physical_block_size：物理对齐单位，内存页按 4K 对齐
	 *   max_hw_sectors / max_segments：单个请求的上限，防止一次 memcpy 太久
	 */
	blk_queue_logical_block_size(q, VBLK_SECTOR_SIZE);
	blk_queue_physical_block_size(q, PAGE_SIZE);
	blk_queue_max_hw_sectors(q, VBLK_MAX_HW_SECTORS);
	blk_queue_max_segments(q, VBLK_MAX_SEGMENTS);

	/* 内存盘不是机械盘：告诉块层不要按"旋转盘"做调度和随机性统计 */
	blk_queue_flag_set(QUEUE_FLAG_NONROT, q);
	blk_queue_flag_clear(QUEUE_FLAG_ADD_RANDOM, q);

	/*
	 * 声明支持 discard 与 write-zeroes，并给出最大长度。
	 * 6.1 里已经没有 QUEUE_FLAG_DISCARD：直接把 max_discard_sectors
	 * 设成非 0，块层就认为这块盘支持 discard。
	 */
	blk_queue_max_discard_sectors(q, UINT_MAX);
	blk_queue_max_write_zeroes_sectors(q, UINT_MAX);

	/* 声明"有写缓存、需要 flush"，这样 fsync 才会真的发 FLUSH 下来 */
	blk_queue_write_cache(q, true, false);

	/* 只读标志：同时影响块层（拒绝写打开）和驱动（写请求返回 READ_ONLY） */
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

	del_gendisk(priv->disk);
	put_disk(priv->disk);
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
