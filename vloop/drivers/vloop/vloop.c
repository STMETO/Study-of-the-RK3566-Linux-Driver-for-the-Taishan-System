// SPDX-License-Identifier: GPL-2.0
/*
 * vloop.c - 文件后端的虚拟块设备驱动（loop 设备的最小教学版）
 *
 * 和 vblk（内存后端）的区别只有"后端"：
 *
 *   vblk：  queue_rq -> memcpy 到 vmalloc 的内存
 *   vloop： queue_rq -> kernel_read()/kernel_write() 到普通文件
 *
 * 但就是这一点差别，引出了块设备驱动里最难也最真实的几件事：
 *
 *   1. 不能睡在 queue_rq 里
 *      文件 I/O（kernel_read/kernel_write）会睡眠（可能要读磁盘、
 *      可能要分配内存），而 queue_rq 可能在原子上下文被调用。
 *      所以真正的块驱动都是"收下请求 -> 丢给工作队列 -> 异步完成"，
 *      本驱动用 workqueue + 每个 request 自己的 PDU（cmd_size）来做。
 *
 *   2. 块设备套文件，文件又在文件系统上
 *      后端文件本身在 rootfs（ext4/ubifs/f2fs）上，而 rootfs 往往
 *      又在一个块设备上。读写 vloop 会驱动后端文件系统的写回，
 *      这就是"块设备栈嵌套"，也是 loop/zram 需要小心的地方。
 *
 *   3. 容量是动态的
 *      后端文件被 truncate 后，块设备容量要跟着变
 *      （set_capacity_and_notify），否则 /dev/vloop0 比文件大，
 *      新的写会越过 EOF——kernel_write 不会自动帮你扩展文件。
 *
 * 设备模型：
 *   platform device（设备树 compatible = "work,vloop"）
 *     -> probe 里打开/创建后端文件，注册 gendisk，得到 /dev/vloop0
 *     -> queue_rq 把 request 交给 workqueue，worker 里做真正的文件 I/O
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/falloc.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/atomic.h>
#include <linux/blkdev.h>
#include <linux/blk-mq.h>
#include <linux/bio.h>
#include <linux/highmem.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/stat.h>

#include "vloop_uapi.h"

/*
 * 每个 request 的私有数据（PDU）。
 *
 * 为什么需要它：blk-mq 的 queue_rq 只拿到 struct request，而我们要把
 * "这个请求"异步交给 worker，就必须有个地方记住 rq 指针和 priv 指针。
 * 三种常见做法：
 *   a) 在 queue_rq 里 kmalloc 一个结构体 —— 每次 I/O 都分配，不好；
 *   b) 用 rq->queuelist 把 request 串成链表 —— 会踩到块层自己用的字段；
 *   c) tag_set.cmd_size = sizeof(struct vloop_cmd)，块层为每个 tag
 *      预分配一块内存，blk_mq_rq_to_pdu(rq) 直接取到 —— 本驱动用这个。
 *
 * 这就是很多真实驱动（nvme、virtio-blk）里的 "cmd" 结构。
 */
struct vloop_cmd {
	struct work_struct work;	/* 挂到 workqueue 上执行 */
	struct vloop_dev *priv;		/* 回到驱动私有数据 */
	struct request *rq;		/* 要处理的请求 */
};

/*
 * 驱动私有结构。
 */
struct vloop_dev {
	struct device *dev;		/* platform device，用于日志 */
	struct gendisk *disk;		/* 一块盘：/dev/vloop0 */
	struct blk_mq_tag_set tag_set;	/* blk-mq 的 tag 池 */
	struct file *backing;		/* 后端文件（filp_open 打开） */
	char *backing_path;		/* 后端文件路径（sysfs 展示用） */
	loff_t size;			/* 当前容量（字节），512 对齐 */
	int major;			/* 动态申请的主设备号 */
	bool readonly;			/* 后端是否只读打开 */
	struct workqueue_struct *wq;	/* 真正干活的工作队列（单线程） */
	struct mutex lock;		/* 保护 size 与后端文件的 truncate */

	/* 统计：worker 可能并发，用原子变量 */
	atomic64_t stat_reads;
	atomic64_t stat_writes;
	atomic64_t stat_read_bytes;
	atomic64_t stat_write_bytes;
	atomic64_t stat_flushes;
	atomic64_t stat_discards;
	atomic64_t stat_zeroes;
};

/* ---------------------------------------------------------------------------
 * 模块参数
 *
 * 有设备树时优先用设备树，没有（或者想临时覆盖）就用模块参数，
 * 例如：insmod vloop.ko backing_file=/root/x.img size_mb=32
 * ------------------------------------------------------------------------- */
static char *backing_file;
module_param(backing_file, charp, 0444);
MODULE_PARM_DESC(backing_file, "Backing file path (overridden by device tree backing-file)");

static unsigned int size_mb;
module_param(size_mb, uint, 0444);
MODULE_PARM_DESC(size_mb, "Create backing file with this size (MiB) if it does not exist");

static bool readonly;
module_param(readonly, bool, 0644);
MODULE_PARM_DESC(readonly, "Open the backing file read-only and register the disk as read-only");

/* ---------------------------------------------------------------------------
 * 打开（或创建）后端文件
 *
 * 规则：
 *   - 只读模式：必须已经存在，O_RDONLY 打开；
 *   - 读写模式：先 O_RDWR 打开；不存在且给了 size_mb 就 O_CREAT 创建，
 *     然后 truncate 到 size_mb；
 *   - 已经存在但大小为 0，且给了 size_mb：truncate 到 size_mb。
 *
 * 返回值是 ERR_PTR 风格，成功时给 struct file *。
 * ------------------------------------------------------------------------- */
static struct file *vloop_open_backing(struct vloop_dev *priv, unsigned int mb)
{
	struct file *file;
	loff_t want = (loff_t)mb << 20;
	int flags = priv->readonly ? O_RDONLY : O_RDWR;

	file = filp_open(priv->backing_path, flags | O_LARGEFILE, 0);
	if (IS_ERR(file)) {
		if (PTR_ERR(file) != -ENOENT || priv->readonly || !mb)
			return file;

		/* 后端文件不存在：按 size_mb 创建一个 */
		file = filp_open(priv->backing_path,
				 flags | O_CREAT | O_LARGEFILE, 0600);
		if (IS_ERR(file))
			return file;

		dev_info(priv->dev, "created backing file %s (%u MiB)\n",
			 priv->backing_path, mb);
	} else if (i_size_read(file_inode(file)) == 0 && mb) {
		/* 文件存在但是空的：按 size_mb 扩到目标大小 */
		dev_info(priv->dev, "backing file %s is empty, truncating to %u MiB\n",
			 priv->backing_path, mb);
	}

	if (i_size_read(file_inode(file)) == 0 && mb) {
		int ret = vfs_truncate(&file->f_path, want);

		if (ret) {
			filp_close(file, NULL);
			return ERR_PTR(ret);
		}
	}

	return file;
}

/* ---------------------------------------------------------------------------
 * 小工具
 * ------------------------------------------------------------------------- */

/* 扇区号 -> 文件内字节偏移 */
static inline loff_t vloop_sector_to_off(sector_t sector)
{
	return (loff_t)((u64)sector << SECTOR_SHIFT);
}

/*
 * 请求是否完全落在当前容量内。
 * 注意：后端文件可能比容量大（truncate 扩过但容量没更新），
 * 所以这里以 priv->size 为准，而不是 i_size。
 */
static bool vloop_request_in_range(struct vloop_dev *priv, struct request *rq)
{
	u64 start = (u64)blk_rq_pos(rq) << SECTOR_SHIFT;
	u64 len = (u64)blk_rq_sectors(rq) << SECTOR_SHIFT;
	u64 size = (u64)READ_ONCE(priv->size);

	return start + len <= size;
}

/*
 * 把一段区间写成 0。DISCARD 的后端不支持 hole punch 时也用它兜底。
 * 这里演示"分页写"：分配一个零页，重复 kernel_write 直到写完。
 */
static int vloop_zero_range(struct vloop_dev *priv, loff_t pos, loff_t len)
{
	char *zero;
	int ret = 0;

	zero = kzalloc(PAGE_SIZE, GFP_KERNEL);
	if (!zero)
		return -ENOMEM;

	while (len > 0) {
		size_t chunk = min_t(loff_t, len, PAGE_SIZE);
		ssize_t n = kernel_write(priv->backing, zero, chunk, &pos);

		if (n != (ssize_t)chunk) {
			ret = n < 0 ? (int)n : -EIO;
			break;
		}
		len -= chunk;
	}

	kfree(zero);
	return ret;
}

/*
 * 一段"普通读写"：按 request 里的每个 bio_vec 逐段拷。
 *
 * rq_for_each_segment 会遍历 request 里的所有段，每段是一个
 * "页 + 页内偏移 + 长度"。段可能跨页不连续，所以必须逐段处理，
 * 不能假设整个 request 在物理内存里连续。
 *
 * kmap_local_page 是 6.x 的写法（老代码是 kmap_atomic），
 * 它把高端内存临时映射到内核地址空间，返回的地址只在当前上下文有效，
 * 用完必须 kunmap_local。
 */
static blk_status_t vloop_transfer(struct vloop_dev *priv, struct request *rq,
				   bool write)
{
	loff_t pos = vloop_sector_to_off(blk_rq_pos(rq));
	struct req_iterator iter;
	struct bio_vec bvec;

	rq_for_each_segment(bvec, rq, iter) {
		void *kaddr = kmap_local_page(bvec.bv_page);
		void *buf = kaddr + bvec.bv_offset;
		unsigned int len = bvec.bv_len;
		ssize_t n;

		if (write)
			n = kernel_write(priv->backing, buf, len, &pos);
		else
			n = kernel_read(priv->backing, buf, len, &pos);

		kunmap_local(kaddr);

		if (n != (ssize_t)len) {
			dev_err_ratelimited(priv->dev,
					    "%s failed at offset %lld: %zd/%u\n",
					    write ? "kernel_write" : "kernel_read",
					    pos - len, n, len);
			return BLK_STS_IOERR;
		}

		if (write)
			atomic64_add(len, &priv->stat_write_bytes);
		else
			atomic64_add(len, &priv->stat_read_bytes);
	}

	return BLK_STS_OK;
}

/* DISCARD：优先用 fallocate 打洞，后端不支持就退化成写 0 */
static blk_status_t vloop_discard(struct vloop_dev *priv, struct request *rq)
{
	loff_t pos = vloop_sector_to_off(blk_rq_pos(rq));
	loff_t len = (loff_t)blk_rq_sectors(rq) << SECTOR_SHIFT;
	int ret;

	ret = vfs_fallocate(priv->backing,
			    FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
			    pos, len);
	if (ret == -EOPNOTSUPP) {
		/* 后端文件系统不支持打洞（比如某些 flash 文件系统） */
		ret = vloop_zero_range(priv, pos, len);
	}

	atomic64_inc(&priv->stat_discards);
	return ret ? BLK_STS_IOERR : BLK_STS_OK;
}

/* ---------------------------------------------------------------------------
 * 请求处理：worker 里执行，可以睡眠
 * ------------------------------------------------------------------------- */
static blk_status_t vloop_handle_request(struct vloop_dev *priv,
					 struct request *rq)
{
	blk_status_t status = BLK_STS_OK;

	if (!vloop_request_in_range(priv, rq)) {
		dev_err_ratelimited(priv->dev,
				    "request out of range: sector=%llu nr=%u size=%llu\n",
				    (unsigned long long)blk_rq_pos(rq),
				    blk_rq_sectors(rq),
				    (unsigned long long)priv->size);
		return BLK_STS_IOERR;
	}

	switch (req_op(rq)) {
	case REQ_OP_READ:
		status = vloop_transfer(priv, rq, false);
		atomic64_inc(&priv->stat_reads);
		break;

	case REQ_OP_WRITE:
		if (priv->readonly) {
			status = BLK_STS_IOERR;
			break;
		}
		status = vloop_transfer(priv, rq, true);
		atomic64_inc(&priv->stat_writes);
		break;

	case REQ_OP_FLUSH:
		/*
		 * FLUSH 的语义是"把写缓存刷到介质"。
		 * 我们的"介质"是普通文件，所以 vfs_fsync() 就够了：
		 * 它会把后端文件的脏页写回它所在的文件系统。
		 * 这一句也是"块设备套文件"最直观的体现。
		 */
		if (vfs_fsync(priv->backing, 0))
			status = BLK_STS_IOERR;
		atomic64_inc(&priv->stat_flushes);
		break;

	case REQ_OP_DISCARD:
		status = vloop_discard(priv, rq);
		break;

	case REQ_OP_WRITE_ZEROES:
		if (vloop_zero_range(priv, vloop_sector_to_off(blk_rq_pos(rq)),
				     (loff_t)blk_rq_sectors(rq) << SECTOR_SHIFT))
			status = BLK_STS_IOERR;
		atomic64_inc(&priv->stat_zeroes);
		break;

	default:
		status = BLK_STS_NOTSUPP;
		break;
	}

	return status;
}

/*
 * worker：一个 cmd 对应一个请求。
 * 不管成功失败，最后都要 blk_mq_end_request()，否则请求永远不完成，
 * 上层的 dd 会一直 hang 住。
 */
static void vloop_work(struct work_struct *work)
{
	struct vloop_cmd *cmd = container_of(work, struct vloop_cmd, work);
	struct vloop_dev *priv = cmd->priv;
	struct request *rq = cmd->rq;

	blk_mq_end_request(rq, vloop_handle_request(priv, rq));
}

/*
 * queue_rq：块层把请求递过来的地方。
 *
 * 这里只做三件事：起计时、把请求挂到工作队列、立刻返回。
 * 真正的 I/O 在 vloop_work() 里做（可以睡眠）。
 * 如果你在这里直接 kernel_write，就会偶发 "BUG: scheduling while atomic"。
 */
static blk_status_t vloop_queue_rq(struct blk_mq_hw_ctx *hctx,
				   const struct blk_mq_queue_data *bd)
{
	struct request *rq = bd->rq;
	struct vloop_dev *priv = rq->q->queuedata;
	struct vloop_cmd *cmd = blk_mq_rq_to_pdu(rq);

	blk_mq_start_request(rq);

	cmd->priv = priv;
	cmd->rq = rq;
	INIT_WORK(&cmd->work, vloop_work);

	if (!queue_work(priv->wq, &cmd->work))
		return BLK_STS_RESOURCE;

	return BLK_STS_OK;
}

static const struct blk_mq_ops vloop_mq_ops = {
	.queue_rq = vloop_queue_rq,
};

/* ---------------------------------------------------------------------------
 * block_device_operations
 * ------------------------------------------------------------------------- */

static int vloop_open(struct block_device *bdev, fmode_t mode)
{
	struct vloop_dev *priv = bdev->bd_disk->private_data;

	if (priv->readonly && (mode & FMODE_WRITE))
		return -EROFS;

	return 0;
}

static void vloop_release(struct gendisk *disk, fmode_t mode)
{
	/* 没有需要释放的东西：后端文件的生命周期跟 platform device 走 */
}

static int vloop_ioctl(struct block_device *bdev, fmode_t mode,
		       unsigned int cmd, unsigned long arg)
{
	struct vloop_dev *priv = bdev->bd_disk->private_data;

	switch (cmd) {
	case VLOOP_IOC_GET_STATS: {
		struct vloop_stats st = { 0 };

		st.reads = atomic64_read(&priv->stat_reads);
		st.writes = atomic64_read(&priv->stat_writes);
		st.read_bytes = atomic64_read(&priv->stat_read_bytes);
		st.write_bytes = atomic64_read(&priv->stat_write_bytes);
		st.flushes = atomic64_read(&priv->stat_flushes);
		st.discards = atomic64_read(&priv->stat_discards);
		st.zeroes = atomic64_read(&priv->stat_zeroes);
		st.size_bytes = priv->size;
		st.backing_bytes = i_size_read(file_inode(priv->backing));
		st.readonly = priv->readonly;

		if (copy_to_user((void __user *)arg, &st, sizeof(st)))
			return -EFAULT;
		return 0;
	}

	case VLOOP_IOC_TRUNCATE: {
		u64 new_size;
		int ret;

		if (priv->readonly)
			return -EROFS;
		if (!(mode & FMODE_WRITE))
			return -EBADF;
		if (copy_from_user(&new_size, (void __user *)arg, sizeof(new_size)))
			return -EFAULT;
		if (!new_size || new_size > ((u64)VLOOP_MAX_SIZE_MB << 20))
			return -EINVAL;

		/* 块设备容量必须是 512 的整数倍 */
		new_size &= ~((u64)VLOOP_SECTOR_SIZE - 1);
		if (!new_size)
			return -EINVAL;

		mutex_lock(&priv->lock);
		ret = vfs_truncate(&priv->backing->f_path, (loff_t)new_size);
		if (!ret) {
			priv->size = (loff_t)new_size;
			/*
			 * 通知块层容量变了：内部会 revalidate + 发 uevent，
			 * udev/blkid 之类会重新读一遍，用户态看到新大小。
			 */
			set_capacity_and_notify(priv->disk,
						(sector_t)(new_size >> SECTOR_SHIFT));
		}
		mutex_unlock(&priv->lock);

		return ret;
	}

	default:
		return -ENOTTY;
	}
}

static const struct block_device_operations vloop_fops = {
	.owner		= THIS_MODULE,
	.open		= vloop_open,
	.release	= vloop_release,
	.ioctl		= vloop_ioctl,
};

/* ---------------------------------------------------------------------------
 * sysfs：/sys/block/vloop0/{backing,stats}
 * ------------------------------------------------------------------------- */

static ssize_t backing_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct gendisk *disk = dev_to_disk(dev);
	struct vloop_dev *priv = disk->private_data;

	return sysfs_emit(buf, "%s\n", priv->backing_path);
}
static DEVICE_ATTR_RO(backing);

static ssize_t stats_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct gendisk *disk = dev_to_disk(dev);
	struct vloop_dev *priv = disk->private_data;

	return sysfs_emit(buf,
			  "reads=%llu writes=%llu read_bytes=%llu write_bytes=%llu\n"
			  "flushes=%llu discards=%llu zeroes=%llu\n"
			  "size_bytes=%llu backing_bytes=%llu readonly=%u\n",
			  (unsigned long long)atomic64_read(&priv->stat_reads),
			  (unsigned long long)atomic64_read(&priv->stat_writes),
			  (unsigned long long)atomic64_read(&priv->stat_read_bytes),
			  (unsigned long long)atomic64_read(&priv->stat_write_bytes),
			  (unsigned long long)atomic64_read(&priv->stat_flushes),
			  (unsigned long long)atomic64_read(&priv->stat_discards),
			  (unsigned long long)atomic64_read(&priv->stat_zeroes),
			  (unsigned long long)priv->size,
			  (unsigned long long)i_size_read(file_inode(priv->backing)),
			  priv->readonly);
}
static DEVICE_ATTR_RO(stats);

static struct attribute *vloop_attrs[] = {
	&dev_attr_backing.attr,
	&dev_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(vloop);

/* ---------------------------------------------------------------------------
 * platform 驱动
 * ------------------------------------------------------------------------- */
static int vloop_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct vloop_dev *priv;
	struct gendisk *disk;
	struct request_queue *q;
	const char *dt_path = NULL;
	u32 dt_size_mb = 0;
	unsigned int mb;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->readonly = readonly;
	mutex_init(&priv->lock);

	/* 后端路径：设备树优先，其次模块参数 */
	if (!device_property_read_string(dev, "backing-file", &dt_path) &&
	    dt_path && *dt_path)
		priv->backing_path = kstrdup(dt_path, GFP_KERNEL);
	else if (backing_file && *backing_file)
		priv->backing_path = kstrdup(backing_file, GFP_KERNEL);

	if (!priv->backing_path) {
		dev_err(dev, "no backing file (set DT backing-file or module param backing_file)\n");
		ret = -EINVAL;
		goto err_mutex;
	}

	device_property_read_u32(dev, "size-mb", &dt_size_mb);
	mb = dt_size_mb ? dt_size_mb : size_mb;

	priv->backing = vloop_open_backing(priv, mb);
	if (IS_ERR(priv->backing)) {
		ret = PTR_ERR(priv->backing);
		dev_err(dev, "cannot open backing file %s: %d\n",
			priv->backing_path, ret);
		goto err_path;
	}

	priv->size = i_size_read(file_inode(priv->backing));
	/* 容量按 512 向下取整；太小的文件没法当磁盘用 */
	priv->size &= ~((loff_t)VLOOP_SECTOR_SIZE - 1);
	if (priv->size < VLOOP_SECTOR_SIZE) {
		dev_err(dev, "backing file too small (%lld bytes)\n",
			(long long)priv->size);
		ret = -EINVAL;
		goto err_file;
	}

	/*
	 * 单线程工作队列：保证同一个块设备的 I/O 按块层下发的顺序
	 * 落到文件里（多线程的话，同一个扇区的两次写可能乱序）。
	 */
	priv->wq = alloc_workqueue("vloop", WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!priv->wq) {
		ret = -ENOMEM;
		goto err_file;
	}

	/*
	 * 手动填 tag_set（而不是用 blk_mq_alloc_sq_tag_set），
	 * 因为要设置 cmd_size —— 块层会为每个 tag 多分配这么多字节，
	 * queue_rq 里用 blk_mq_rq_to_pdu() 取。
	 */
	memset(&priv->tag_set, 0, sizeof(priv->tag_set));
	priv->tag_set.ops = &vloop_mq_ops;
	priv->tag_set.nr_hw_queues = 1;
	priv->tag_set.queue_depth = VLOOP_DEFAULT_QUEUE_DEPTH;
	priv->tag_set.numa_node = NUMA_NO_NODE;
	priv->tag_set.flags = BLK_MQ_F_SHOULD_MERGE;
	priv->tag_set.cmd_size = sizeof(struct vloop_cmd);
	priv->tag_set.driver_data = priv;

	ret = blk_mq_alloc_tag_set(&priv->tag_set);
	if (ret) {
		dev_err(dev, "blk_mq_alloc_tag_set failed: %d\n", ret);
		goto err_wq;
	}

	disk = blk_mq_alloc_disk(&priv->tag_set, priv);
	if (IS_ERR(disk)) {
		ret = PTR_ERR(disk);
		dev_err(dev, "blk_mq_alloc_disk failed: %d\n", ret);
		goto err_tag_set;
	}
	priv->disk = disk;

	/* 动态主设备号：0 表示让内核分配，避免和 ram0/loop0 冲突 */
	priv->major = register_blkdev(0, VLOOP_DRIVER_NAME);
	if (priv->major < 0) {
		ret = priv->major;
		dev_err(dev, "register_blkdev failed: %d\n", ret);
		goto err_disk;
	}

	disk->major = priv->major;
	disk->first_minor = 0;
	disk->minors = 1;		/* 不分分区 */
	disk->fops = &vloop_fops;
	disk->private_data = priv;
	strscpy(disk->disk_name, VLOOP_DISK_NAME, DISK_NAME_LEN);

	set_capacity(disk, priv->size >> SECTOR_SHIFT);

	q = disk->queue;
	blk_queue_logical_block_size(q, VLOOP_SECTOR_SIZE);
	blk_queue_physical_block_size(q, PAGE_SIZE);
	blk_queue_max_hw_sectors(q, VLOOP_MAX_HW_SECTORS);
	blk_queue_max_segments(q, VLOOP_MAX_SEGMENTS);

	blk_queue_flag_set(QUEUE_FLAG_NONROT, q);
	blk_queue_flag_clear(QUEUE_FLAG_ADD_RANDOM, q);

	/* 声明支持 discard / write-zeroes（6.1 没有 QUEUE_FLAG_DISCARD） */
	blk_queue_max_discard_sectors(q, UINT_MAX);
	blk_queue_max_write_zeroes_sectors(q, UINT_MAX);

	/*
	 * 声明"有写缓存、需要 FLUSH"：这样 mkfs/fsync 会真的发
	 * REQ_OP_FLUSH 下来，我们才能演示 vfs_fsync。
	 */
	blk_queue_write_cache(q, true, false);

	set_disk_ro(disk, priv->readonly);

	ret = device_add_disk(dev, disk, vloop_groups);
	if (ret) {
		dev_err(dev, "device_add_disk failed: %d\n", ret);
		goto err_blkdev;
	}

	platform_set_drvdata(pdev, priv);

	dev_info(dev,
		 "vloop0 ready: %u MiB, backing=%s, major=%d, queue_depth=%d, readonly=%d\n",
		 (unsigned int)(priv->size >> 20), priv->backing_path,
		 priv->major, VLOOP_DEFAULT_QUEUE_DEPTH, priv->readonly ? 1 : 0);

	return 0;

err_blkdev:
	unregister_blkdev(priv->major, VLOOP_DRIVER_NAME);
err_disk:
	put_disk(disk);
err_tag_set:
	blk_mq_free_tag_set(&priv->tag_set);
err_wq:
	destroy_workqueue(priv->wq);
err_file:
	filp_close(priv->backing, NULL);
err_path:
	kfree(priv->backing_path);
err_mutex:
	mutex_destroy(&priv->lock);
	return ret;
}

static int vloop_remove(struct platform_device *pdev)
{
	struct vloop_dev *priv = platform_get_drvdata(pdev);

	/* 先摘盘：del_gendisk() 会冻结队列、等在途请求全部完成 */
	del_gendisk(priv->disk);
	/* 此时不会再有新的 work 进来，可以把工作队列销毁 */
	destroy_workqueue(priv->wq);
	put_disk(priv->disk);
	blk_mq_free_tag_set(&priv->tag_set);
	unregister_blkdev(priv->major, VLOOP_DRIVER_NAME);

	/* 关闭后端文件：这一步会把该文件的引用计数减到 0 */
	filp_close(priv->backing, NULL);

	mutex_destroy(&priv->lock);
	kfree(priv->backing_path);

	dev_info(&pdev->dev, "vloop0 removed\n");
	return 0;
}

static const struct of_device_id vloop_of_match[] = {
	{ .compatible = "work,vloop" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, vloop_of_match);

static struct platform_driver vloop_driver = {
	.probe		= vloop_probe,
	.remove		= vloop_remove,
	.driver		= {
		.name	= VLOOP_DRIVER_NAME,
		.of_match_table = vloop_of_match,
	},
};

/*
 * 用 module_platform_driver 宏：它展开成 module_init/module_exit，
 * 里面只是 platform_driver_register/unregister。
 * 前面几个工程里手写 module_init 是为了展示"class_create 的顺序"，
 * 这里没有 class 要建，用宏更简洁。
 */
module_platform_driver(vloop_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("fxy");
MODULE_DESCRIPTION("vloop: file-backed virtual block device (blk-mq)");
MODULE_ALIAS("platform:" VLOOP_DRIVER_NAME);
