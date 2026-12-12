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
 *   1. 不能睡在 queue_rq 里（不能在 `queue_rq` 回调函数执行过程中睡眠）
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
// struct vloop_cmd:绑定在 blk-mq tag 上、随 request 生命周期一起的私有控制块，用来异步转发请求给 workqueue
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
/*
* vloop_open_backing - 打开后端文件，按需新建或扩容空文件
* @priv: vloop 设备私有实例
* @mb: 期望目标大小，单位 MiB
* 返回：成功返回 struct file *；失败返回 ERR_PTR 包装的错误码
*/
static struct file *vloop_open_backing(struct vloop_dev *priv, unsigned int mb)
{
	struct file *file;
	// 把 MiB 转成字节：mb << 20，强转 loff_t 防止溢出，得到目标字节数
	loff_t want = (loff_t)mb << 20;
	// 只读标记决定打开标志：只读模式 O_RDONLY，否则 O_RDWR
	int flags = priv->readonly ? O_RDONLY : O_RDWR;

	// 尝试打开后端文件路径，带上 O_LARGEFILE 支持大文件
	file = filp_open(priv->backing_path, flags | O_LARGEFILE, 0);
	if (IS_ERR(file)) {
		/*
		* 打开失败，判断能不能走“新建文件”分支：
		* 条件不满足任意一条就直接返回错误：
		* 1. 错误不是 -ENOENT（不是文件不存在）
		* 2. 设备配置为只读（不能创建新文件）
		* 3. mb == 0，没有指定要创建的大小
		*/
		if (PTR_ERR(file) != -ENOENT || priv->readonly || !mb)
			return file;

		/* 走到这里：文件不存在、可写、mb>0，创建文件 */
		file = filp_open(priv->backing_path,
				flags | O_CREAT | O_LARGEFILE, 0600);
		// 创建也失败，直接返回错误指针
		if (IS_ERR(file))
			return file;

		dev_info(priv->dev, "created backing file %s (%u MiB)\n",
				priv->backing_path, mb);
	} else if (i_size_read(file_inode(file)) == 0 && mb) {
		// 文件打开成功，并且：文件当前长度为 0、mb 大于 0，打印提示
		dev_info(priv->dev, "backing file %s is empty, truncating to %u MiB\n",
				priv->backing_path, mb);
	}

	/*
	* 统一判断：inode 大小是 0 并且 mb>0，执行截断扩容
	* 这条分支覆盖两种场景：
	*   ① 刚刚新建出来的文件（新建文件初始大小为 0）
	*   ② 原本就存在、但是是空文件，并且传了 mb
	*/
	if (i_size_read(file_inode(file)) == 0 && mb) {
		int ret = vfs_truncate(&file->f_path, want);

		// truncate 失败：关闭刚打开的文件，返回错误
		if (ret) {
			filp_close(file, NULL);
			return ERR_PTR(ret);
		}
	}

	// 一切正常，返回打开好的 file 结构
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
/*
 * 普通读写传输函数：遍历 request 内部所有散列段（bio_vec）逐段完成数据拷贝。
 *
 * rq_for_each_segment 遍历 request 里的每一个 segment；
 * 每个 segment 描述：一页、页内偏移、该段长度。
 * 这些段在物理内存上不连续，所以不能当成一块连续缓冲区一次性读写，必须循环逐个处理。
 *
 * kmap_local_page 是 Linux 6.x 推荐的高端内存映射接口（替代旧的 kmap_atomic）：
 * 把 bvec 对应的 page 临时映射到内核虚拟地址，映射只在当前上下文有效；
 * 使用完成后必须配对 kunmap_local 解除映射，防止映射资源泄漏。
 */
 static blk_status_t vloop_transfer(struct vloop_dev *priv, struct request *rq,
	bool write)
{
	// 将请求起始扇区换算成后端文件的字节偏移 loff_t
	loff_t pos = vloop_sector_to_off(blk_rq_pos(rq));
	// req_iterator：rq_for_each_segment 循环的迭代器，用来遍历 request 的 bio 链
	struct req_iterator iter;
	// bio_vec：一个散列段，{page, offset inside page, length}
	struct bio_vec bvec;

	// 循环取出 request 中每一个数据段 bvec
	rq_for_each_segment(bvec, rq, iter) {
		// 把这个 bvec 对应的 page 做本地临时内核映射，得到内核虚拟地址
		void *kaddr = kmap_local_page(bvec.bv_page);
		// 加上页内偏移，得到本段数据真正开始的地址
		void *buf = kaddr + bvec.bv_offset;
		// 当前这一段的数据长度
		unsigned int len = bvec.bv_len;
		ssize_t n;

		if (write)
			// 写路径：把 buf 的数据写入 backing 文件，pos 会被 kernel_write 自动推进
			n = kernel_write(priv->backing, buf, len, &pos);
		else
			// 读路径：从 backing 文件读到 buf，pos 同样自动后移
			n = kernel_read(priv->backing, buf, len, &pos);

		// 解除本次 page 映射，和 kmap_local_page 配对
		kunmap_local(kaddr);

		/*
		* 校验：必须读到/写入全部 len 字节才算成功。
		* kernel_read / kernel_write 返回小于 len 一般代表错误、文件末尾、IO 失败。
		* pos - len 就是本次操作尝试的起始偏移。
		*/
		if (n != (ssize_t)len) {
			dev_err_ratelimited(priv->dev,
			"%s failed at offset %lld: %zd/%u\n",
			write ? "kernel_write" : "kernel_read",
			pos - len, n, len);
			return BLK_STS_IOERR;
		}

		// 累加统计字节数，原子加法，支持并发 IO
		if (write)
			atomic64_add(len, &priv->stat_write_bytes);
		else
			atomic64_add(len, &priv->stat_read_bytes);
	}

	// 所有段全部处理完成，返回成功状态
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
 * 请求处理：在 worker 中执行，处于进程上下文，允许睡眠
 * ------------------------------------------------------------------------- */
 static blk_status_t vloop_handle_request(struct vloop_dev *priv,
	struct request *rq)
{
	// 初始化返回状态，默认成功
	blk_status_t status = BLK_STS_OK;

	/*
	* vloop_request_in_range：校验这个 IO 请求是否落在虚拟盘有效容量范围内
	* 防止访问盘外面的非法扇区
	*/
	if (!vloop_request_in_range(priv, rq)) {
		/*
		* dev_err_ratelimited：限速打印错误，避免大量非法 IO 瞬间刷屏打满日志
		* blk_rq_pos(rq)：请求起始扇区号
		* blk_rq_sectors(rq)：本次请求一共多少扇区
		* priv->size：虚拟盘总字节大小
		*/
		dev_err_ratelimited(priv->dev,
			"request out of range: sector=%llu nr=%u size=%llu\n",
			(unsigned long long)blk_rq_pos(rq),
			blk_rq_sectors(rq),
			(unsigned long long)priv->size);
			// 范围越界，返回 IO 错误
		return BLK_STS_IOERR;
	}

	// req_op(rq)：取出 request 的操作类型（读、写、flush、discard 等）
	switch (req_op(rq)) {
	case REQ_OP_READ:
		// false 代表不是写，执行读传输：把后端文件数据读到请求的 bio 页
		status = vloop_transfer(priv, rq, false);
		// 原子计数：读请求统计 +1
		atomic64_inc(&priv->stat_reads);
		break;

	case REQ_OP_WRITE:
		// 如果设备标记为只读，直接返回 IO 错误，拒绝写
		if (priv->readonly) {
			status = BLK_STS_IOERR;
			break;
		}
		// true 代表写：把请求 bio 的数据写入后端文件
		status = vloop_transfer(priv, rq, true);
		atomic64_inc(&priv->stat_writes);
		break;

	case REQ_OP_FLUSH:
		/*
		* FLUSH 语义：把设备缓存的数据持久化到介质。
		* 本驱动的“介质”是普通文件，vfs_fsync 将后端文件的脏页刷盘，
		* 把数据落到后端文件所在文件系统。
		* 这就是虚拟块设备包装普通文件的典型体现。
		*/
		if (vfs_fsync(priv->backing, 0))
			status = BLK_STS_IOERR;
		atomic64_inc(&priv->stat_flushes);
		break;

	case REQ_OP_DISCARD:
		// 丢弃（释放）指定范围，交给 vloop_discard 实现
		status = vloop_discard(priv, rq);
		break;

	case REQ_OP_WRITE_ZEROES:
		/*
		* vloop_sector_to_off：起始扇区转为后端文件字节偏移
		* blk_rq_sectors(rq) << SECTOR_SHIFT：扇区数量转成字节长度
		* 调用范围置零接口，成功返回 0，失败置 IOERR
		*/
		if (vloop_zero_range(priv, vloop_sector_to_off(blk_rq_pos(rq)),
			(loff_t)blk_rq_sectors(rq) << SECTOR_SHIFT))
			status = BLK_STS_IOERR;
		atomic64_inc(&priv->stat_zeroes);
		break;

	default:
		// 块层下发了驱动没有实现的操作类型，返回“不支持”
		status = BLK_STS_NOTSUPP;
		break;
	}

	return status;
}


/*
 * worker：工作队列回调，一个 cmd 对应一个块 IO 请求。
 * 重点约束：无论 IO 处理成功还是失败，最终必须调用 blk_mq_end_request()；
 * 如果漏掉，块层认为这个 request 一直 inflight，上层应用（dd、文件系统等）会阻塞 hang 住。
 */
static void vloop_work(struct work_struct *work)
{
	/*
	* container_of：根据 work_struct 成员地址，反向算出外层 vloop_cmd 结构体首地址
	* 原理：成员在结构体里的偏移固定，用地址减去偏移得到容器起始地址
	* 前面 INIT_WORK 挂的就是 &cmd->work，所以这里可以还原出整个 cmd
	*/
	struct vloop_cmd *cmd = container_of(work, struct vloop_cmd, work);
	// 从 cmd 取出设备私有上下文
	struct vloop_dev *priv = cmd->priv;
	// 取出本次要处理的块请求
	struct request *rq = cmd->rq;

	/*
	* vloop_handle_request：真正执行 IO 逻辑的函数，返回 blk_status_t
	* blk_mq_end_request：块层标准收尾接口
	* 作用：标记 request 完成、上报状态、归还 tag / request 回块层 tag 池，唤醒等待的上层
	*/
	blk_mq_end_request(rq, vloop_handle_request(priv, rq));
}
 

/*
 * queue_rq：blk‑mq 驱动回调，块层向下推送 IO 请求的入口。
 *
 * 设计原则：这个回调上下文不允许随意睡眠。
 * 这里只做轻量打包、投递，真正会睡眠的 VFS 文件读写放到 work 中延后执行。
 * 如果直接在这里调用 kernel_read / kernel_write，有可能触发 scheduling while atomic 崩溃。
 */
/*
 * queue_rq：blk‑mq 驱动回调，块层向下推送 IO 请求的入口。
 *
 * 设计原则：这个回调上下文不允许随意睡眠。
 * 这里只做轻量打包、投递，真正会睡眠的 VFS 文件读写放到 work 中延后执行。
 * 如果直接在这里调用 kernel_read / kernel_write，有可能触发 scheduling while atomic 崩溃。
 */
static blk_status_t vloop_queue_rq(struct blk_mq_hw_ctx *hctx,
	const struct blk_mq_queue_data *bd)
{
	// 从 blk_mq_queue_data 取出本次下发的块请求
	struct request *rq = bd->rq;
	// 从请求对应的队列取出我们预先挂好的私有设备指针 vloop_dev
	struct vloop_dev *priv = rq->q->queuedata;
	// 拿到和这个 request 绑定的私有 PDU（前面 cmd_size 预留的 vloop_cmd）
	struct vloop_cmd *cmd = blk_mq_rq_to_pdu(rq);

	// 标记请求开始：更新请求时间戳、通知块层该请求已经正式开始处理
	blk_mq_start_request(rq);

	// 填充私有控制块：绑定设备实例、当前 request
	cmd->priv = priv;
	cmd->rq = rq;
	// 初始化 work_struct，指定 worker 回调函数 vloop_work
	INIT_WORK(&cmd->work, vloop_work);

	// 将 work 提交到 vloop 专属串行工作队列
	// queue_work 返回 false 代表 work 已经在队列/正在运行，提交失败
	if (!queue_work(priv->wq, &cmd->work))
		return BLK_STS_RESOURCE;

	// 提交成功，返回正常状态码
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

/*
 * vloop_ioctl：块设备的 ioctl 回调，对应 vloop_fops 里的 unlocked_ioctl
 * 用户态通过 ioctl(fd, cmd, arg) 下发控制命令到这个函数
 * @bdev：块设备对象
 * @mode：打开该块设备时的访问模式（FMODE_READ / FMODE_WRITE 等）
 * @cmd：ioctl 命令码
 * @arg：用户态传进来的参数（用户空间指针或数值）
 */
 static int vloop_ioctl(struct block_device *bdev, fmode_t mode,
	unsigned int cmd, unsigned long arg)
{
	// 从 block_device -> gendisk -> private_data 取回 vloop 设备私有实例
	struct vloop_dev *priv = bdev->bd_disk->private_data;

	switch (cmd) {
	case VLOOP_IOC_GET_STATS: {
		// 本地统计结构体清零，准备拷贝给用户
		struct vloop_stats st = { 0 };

		/*
		* atomic64_read：原子读取 64 位统计计数
		* 统计变量是在 IO 处理路径上原子递增的，无锁安全读取
		*/
		st.reads = atomic64_read(&priv->stat_reads);
		st.writes = atomic64_read(&priv->stat_writes);
		st.read_bytes = atomic64_read(&priv->stat_read_bytes);
		st.write_bytes = atomic64_read(&priv->stat_write_bytes);
		st.flushes = atomic64_read(&priv->stat_flushes);
		st.discards = atomic64_read(&priv->stat_discards);
		st.zeroes = atomic64_read(&priv->stat_zeroes);

		// 虚拟盘对外暴露的容量（priv->size，不是后端文件原始大小）
		st.size_bytes = priv->size;
		// 后端 backing 文件本身的 inode 大小
		st.backing_bytes = i_size_read(file_inode(priv->backing));
		// 是否只读标记
		st.readonly = priv->readonly;

		// copy_to_user：把内核态 st 拷贝到 arg 指向的用户态缓冲区
		// 失败返回 -EFAULT（地址非法、不可访问）
		if (copy_to_user((void __user *)arg, &st, sizeof(st)))
			return -EFAULT;
		return 0;
	}

	case VLOOP_IOC_TRUNCATE: {
		u64 new_size;
		int ret;

		// 设备本身配置为只读，拒绝扩容/缩容
		if (priv->readonly)
			return -EROFS;
		// 打开块设备时没有写权限，不允许修改大小
		if (!(mode & FMODE_WRITE))
			return -EBADF;
		// 从用户空间读出新大小 new_size
		if (copy_from_user(&new_size, (void __user *)arg, sizeof(new_size)))
			return -EFAULT;
		// 校验范围：不能为 0，不能超过驱动规定最大容量
		if (!new_size || new_size > ((u64)VLOOP_MAX_SIZE_MB << 20))
			return -EINVAL;

		/*
		* 对齐处理：块设备容量必须是逻辑块大小（VLOOP_SECTOR_SIZE）整数倍
		* 清除低位，向下对齐；对齐后变成 0 也是非法
		*/
		new_size &= ~((u64)VLOOP_SECTOR_SIZE - 1);
		if (!new_size)
			return -EINVAL;

		// 拿互斥锁，防止并发 truncate、并发 IO 修改 size
		mutex_lock(&priv->lock);
		// 修改后端 backing 文件的大小
		ret = vfs_truncate(&priv->backing->f_path, (loff_t)new_size);
		if (!ret) {
			// 修改成功，更新虚拟盘记录的对外容量
			priv->size = (loff_t)new_size;
			/*
			* set_capacity_and_notify：
			* 1. 更新 gendisk 块设备容量（扇区计数）
			* 2. 内部触发设备 revalidate，发送 uevent 到用户态
			*    udev、blkid、lsblk 会感知磁盘大小变更
			*/
			set_capacity_and_notify(priv->disk,
			(sector_t)(new_size >> SECTOR_SHIFT));
		}
		mutex_unlock(&priv->lock);

		return ret;
	}

	default:
		// 不认识的 ioctl 命令，标准返回 -ENOTTY（Inappropriate ioctl for device）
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

	/*
	* 从设备树属性 "size-mb" 读取一个 u32 数值。
	* device_property_read_u32 是统一设备属性接口，同时支持 OF(设备树) + ACPI。
	* 成功读到属性值时返回 0，属性不存在 / 类型不匹配 返回非 0。
	* 读到的值存入 dt_size_mb：设备树里配置的后端文件大小，单位 MiB。
	*/
	device_property_read_u32(dev, "size-mb", &dt_size_mb);

	/*
	* 优先级逻辑：
	* 如果设备树里拿到了 size-mb（dt_size_mb 非 0），就用设备树的值；
	* 否则回退到模块参数 size_mb（insmod 时传入的参数）。
	*
	* 注意这里有个隐含局限：如果设备树显式写 size-mb = <0>，判断 dt_size_mb ? ...
	* 会判定为假，继续走模块参数。如果要严格区分“属性存在且等于0”和“属性不存在”，
	* 需要判断 device_property_read_u32 的返回值，而不是只判断变量是否为 0。
	*/
	mb = dt_size_mb ? dt_size_mb : size_mb;
	
	/*
	* 打开/创建后端文件，mb 是上面选出来的目标大小（MiB），传给 vloop_open_backing。
	* vloop_open_backing 逻辑回顾：
	*   1. 只读模式：只打开已有文件，不创建、不扩容；
	*   2. 读写模式：文件不存在且 mb>0 → 创建文件；文件存在但是空 → truncate 到 mb 大小；
	* 返回值是 struct file*，失败返回 ERR_PTR 包装的错误码。
	*/
	priv->backing = vloop_open_backing(priv, mb);
	
	/*
	* 判断打开后端文件是否失败。
	* IS_ERR() 内核标准宏：判断指针是不是错误指针范围。
	*/
	if (IS_ERR(priv->backing)) {
		/* 用 PTR_ERR 从错误指针里取出负数错误码，保存到 ret */
		ret = PTR_ERR(priv->backing);
	
		/* 打印错误日志：打印设备、后端文件路径、具体错误码 */
		dev_err(dev, "cannot open backing file %s: %d\n",
				priv->backing_path, ret);
	
		/* 跳转到 err_path 标签，按顺序执行清理：释放 backing_path，后续资源回滚 */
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
	// alloc_workqueue：内核接口，创建一个 workqueue
	// 参数1："vloop" → 工作队列名字，用于 proc、debug 里识别
	// 参数2：flags 标志：
	//   WQ_UNBOUND：不绑定到固定 CPU，worker 线程可以在任意 CPU 上调度；
	//   WQ_MEM_RECLAIM：这个队列可以参与内存回收路径，防止内存紧张时死锁；
	// 参数3：max_active = 1：这个队列最多同时运行 1 个 work，也就是串行执行。
	priv->wq = alloc_workqueue("vloop", WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	// 判断创建是否失败，分配失败返回 NULL
	if (!priv->wq) {
		ret = -ENOMEM;   // 错误码：内存不足
		goto err_file;   // 跳转到清理分支，关闭已经打开的后端文件等资源
	}


	/*
	* 手动初始化 tag_set（tag 集合），不使用 blk_mq_alloc_sq_tag_set 这类封装函数。
	* 核心原因：我们需要自定义 cmd_size。块层会为每一个 tag 对应的 request
	* 额外分配 cmd_size 大小的私有内存，后续在 queue_rq 回调中通过
	* blk_mq_rq_to_pdu() 拿到这块私有区域（也就是我们的 vloop_cmd）。
	*/
	memset(&priv->tag_set, 0, sizeof(priv->tag_set));
	// 绑定 blk-mq 的操作函数表：包含 queue_rq、init_hctx、exit_hctx 等驱动回调
	priv->tag_set.ops = &vloop_mq_ops;
	// 硬件队列数量：这里设为 1，代表只有 1 个 hw_ctx
	// 多队列设备可以配置大于 1，用来分发到不同 CPU，这里简单实现单硬件队列
	priv->tag_set.nr_hw_queues = 1;
	// queue_depth：tag 池深度，也就是这个 tag_set 最多同时可以有多少个 in-flight 的 request
	// 同时代表能拿到的 tag 数量上限，由宏 VLOOP_DEFAULT_QUEUE_DEPTH 定义
	priv->tag_set.queue_depth = VLOOP_DEFAULT_QUEUE_DEPTH;
	// numa_node：NUMA 节点编号，NUMA_NO_NODE 表示不指定具体 NUMA 节点，由内核自动分配内存
	priv->tag_set.numa_node = NUMA_NO_NODE;
	// 标志 BLK_MQ_F_SHOULD_MERGE：允许块层对相邻、兼容的 IO 做 bio 合并
	// 块层会尝试把相邻 IO 合并进同一个 request，提升效率
	priv->tag_set.flags = BLK_MQ_F_SHOULD_MERGE;
	// cmd_size：关键字段！每个 request 附带的驱动私有 PDU 大小
	// 块层分配 request 时一并预留这块内存，后续 blk_mq_rq_to_pdu(rq) 取出
	priv->tag_set.cmd_size = sizeof(struct vloop_cmd);
	// driver_data：驱动私有附属数据，这里把 vloop 设备实例 priv 挂上去
	// 在 hctx 回调等地方，可以从 tag_set 取回这个 priv，拿到设备上下文
	priv->tag_set.driver_data = priv;
 
	/*
	* blk_mq_alloc_tag_set：向块层正式分配 tag_set 对应的 tag 池资源
	* 前面只是手动填充 tag_set 结构体字段，这一步才是真正内核资源分配：
	* 分配 hw_ctx、tag 数组、request 池（连带我们设置的 cmd_size 私有空间）
	* 返回 0 成功，非 0 为错误码
	*/
	ret = blk_mq_alloc_tag_set(&priv->tag_set);
	if (ret) {
		dev_err(dev, "blk_mq_alloc_tag_set failed: %d\n", ret);
		goto err_wq; // 分配失败，跳转到清理工作队列的分支
	}
	
	/*
	* blk_mq_alloc_disk：分配一个 gendisk（块设备磁盘对象）
	* 第一个参数绑定刚才分配好的 tag_set；第二个参数是 disk->private_data，传入 priv
	* 后续块设备回调里可以从 disk 拿到 priv 设备实例
	* 它会把 gendisk 和 blk-mq 队列绑定在一起
	*/
	disk = blk_mq_alloc_disk(&priv->tag_set, priv);
	if (IS_ERR(disk)) {
		ret = PTR_ERR(disk);
		dev_err(dev, "blk_mq_alloc_disk failed: %d\n", ret);
		goto err_tag_set; // disk 分配失败，需要释放已经成功分配的 tag_set
	}
	priv->disk = disk; // 保存 gendisk 指针到设备私有结构体，后续 add_disk 使用
 

	/* 动态主设备号：0 表示让内核分配，避免和 ram0/loop0 冲突 */
	priv->major = register_blkdev(0, VLOOP_DRIVER_NAME);
	if (priv->major < 0) {
		ret = priv->major;
		dev_err(dev, "register_blkdev failed: %d\n", ret);
		goto err_disk;
	}

	// 设置块设备主设备号，是驱动注册拿到的 major
	disk->major = priv->major;
	// 次设备号从 0 开始
	disk->first_minor = 0;
	// 只分配 1 个次设备号，不支持分区（如果要分区，minors 需要更大）
	disk->minors = 1;
	// 块设备的文件操作回调：open/release 等
	disk->fops = &vloop_fops;
	// 把私有设备实例挂到 disk，在 fops 回调里可以取回来
	disk->private_data = priv;
	// 安全拷贝设备名称到 disk_name，防止越界
	strscpy(disk->disk_name, VLOOP_DISK_NAME, DISK_NAME_LEN);

	/*
	* set_capacity：设置磁盘容量，单位是扇区（sector，一般 512B）
	* priv->size 是后端文件总字节数，右移 SECTOR_SHIFT 转成扇区数量
	* SECTOR_SHIFT 通常等于 9，对应 2^9 = 512 字节一扇区
	*/
	set_capacity(disk, priv->size >> SECTOR_SHIFT);

	// 取出这个 gendisk 对应的块请求队列 request_queue
	q = disk->queue;
	// 设置逻辑块大小：最小可读写原子粒度，这里是 VLOOP_SECTOR_SIZE（一般 512）
	blk_queue_logical_block_size(q, VLOOP_SECTOR_SIZE);
	// 设置物理块大小，这里设为 PAGE_SIZE；是存储硬件更优对齐单元
	blk_queue_physical_block_size(q, PAGE_SIZE);
	// 单个 IO 请求最多允许多少个扇区
	blk_queue_max_hw_sectors(q, VLOOP_MAX_HW_SECTORS);
	// 一个 request 最多允许多少个不连续的散列段（bio_vec 数量上限）
	blk_queue_max_segments(q, VLOOP_MAX_SEGMENTS);

	// 标记为非旋转介质（SSD / 虚拟盘，没有寻道延迟），块层调度会优化
	blk_queue_flag_set(QUEUE_FLAG_NONROT, q);
	// 清除“贡献随机熵”标记：不再把这个盘的 IO 时序喂给内核随机数发生器
	blk_queue_flag_clear(QUEUE_FLAG_ADD_RANDOM, q);

	/*
	* 声明支持 discard 和 write-zeroes
	* 新版内核不再依赖 QUEUE_FLAG_DISCARD 标志位，改用这两个接口上报能力
	* UINT_MAX 代表不限制上限，告诉块层这个设备可以接收很大范围的 discard / write zero
	*/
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
