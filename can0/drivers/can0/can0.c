// SPDX-License-Identifier: GPL-2.0
/*
 * can0.c - 泰山派 RK3568 板载 CAN0 控制器驱动（经典 CAN，学习版）
 *
 * ===========================================================================
 * 一、这个驱动在 Linux 里属于哪一层
 * ===========================================================================
 *
 * CAN 不是字符设备，它属于【网络设备】。所以这里既不会出现 cdev/ioctl，
 * 也不会出现 create_class；驱动注册的核心数据结构是：
 *
 *     struct net_device    —— 内核网络栈眼里的"一块网卡"（can0）
 *     struct can_priv      —— CAN 子系统挂在 net_device 私有区的扩展，
 *                             放在我们自己的私有结构体第一个成员里
 *
 * 用户态看到的东西（都不是本驱动直接创造的）：
 *
 *     ip link show can0                  —— netdev 的 netlink 接口
 *     ip link set can0 type can ...      —— CAN 子系统提供的 netlink 配置
 *     candump/cansend（或我们的 can0_cli）—— PF_CAN / CAN_RAW socket
 *     /sys/class/net/can0/...            —— netdev 的 sysfs 视图
 *     /sys/class/net/can0/can_bittiming  —— CAN 子系统提供的 sysfs
 *
 * 所以"设备文件"这一课在 CAN 上不存在；你要对照字符设备工程看的是：
 *   字符设备：cdev + file_operations + ioctl，自己实现读写语义；
 *   CAN 设备：net_device_ops + can_priv，读写在 netdev 层被 socket 取代。
 *
 * ===========================================================================
 * 二、驱动要实现的四件事
 * ===========================================================================
 *
 *   1) 生命周期：probe 里 alloc_candev()/register_candev()，
 *      remove 里 unregister_candev()/free_candev()；
 *   2) 开关：ndo_open / ndo_stop 里 open_candev()/close_candev()，
 *      并真正让控制器进入工作模式（WORK_MODE）；
 *   3) 发送：ndo_start_xmit 把 skb 里的 can_frame 写进硬件 TX 寄存器，
 *      调 can_put_echo_skb() 把 skb 存进 priv->can.echo_skb[]；
 *      发送完成中断里用 can_get_echo_skb() 取出并归还给网络栈；
 *   4) 接收：中断里把硬件 RX FIFO 里的帧读出来，alloc_can_skb() 组包，
 *      统计 rx_packets/rx_bytes 后 netif_rx() 交给网络栈。
 *
 * 另外三个"CAN 子系统帮你做了一半"的钩子：
 *   can_priv.do_set_bittiming —— ip link set can0 type can bitrate 500000 时被调用，
 *                                你只负责把 bittiming 换算成寄存器值；
 *   can_priv.do_set_mode     —— 总线关闭后 ip link set can0 type can restart 时被调用；
 *   can_priv.do_get_berr_counter —— ip -d link show can0 / 错误统计时读计数器。
 *
 * ===========================================================================
 * 三、和 BSP 原版 rockchip_canfd.c 的关系（重要）
 * ===========================================================================
 *
 * 寄存器定义、bittiming 换算、TX/RX FIFO 的读法，全部照抄
 * drivers/net/can/rockchip/rockchip_canfd.c（RK 原厂驱动），不做任何"重新推导"。
 *
 * 本驱动是它的"经典 CAN 精简版"，刻意去掉的东西（都在代码里用 TODO 标出）：
 *   - CANFD：DBTP/TDCR/BRS/FDF 全部不碰，mtu 固定 CAN_MTU（16）；
 *   - TX1 双帧技巧：原版为了规避扩展帧的硬件时序问题会连发两帧，这里只走单帧；
 *   - tx_err_delay_work：原版用延迟工作队列重发 no-ACK 帧，这里交给 CAN 子系统
 *     的错误计数和用户态 decide；
 *   - runtime PM / system PM：这里 probe 时就把时钟使能，remove 时关掉。
 *
 * 因此它"能讲清架构、能编译、能加载、能收发"，但不保证在 RK3568 的 V2 版本
 * 控制器上所有边界都正确 —— 这正是 BSP 驱动里那些 workaround 存在的理由。
 */

#include <linux/can/dev.h>
#include <linux/can/error.h>
#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/types.h>

/* ==========================================================================
 * 寄存器定义（与 rockchip_canfd.c 完全一致，只保留经典 CAN 用得到的）
 * ========================================================================== */
enum rk_can0_reg {
	CAN_MODE	= 0x00,	/* 模式：WORK_MODE/LBACK/SILENT/... */
	CAN_CMD		= 0x04,	/* 命令：TX0_REQ/TX1_REQ */
	CAN_STATE	= 0x08,	/* 状态（本驱动只打印，不参与逻辑） */
	CAN_INT		= 0x0c,	/* 中断状态，写 1 清除 */
	CAN_INT_MASK	= 0x10,	/* 中断屏蔽，bit=1 表示屏蔽 */
	CAN_LOSTARB_CODE = 0x28,
	CAN_ERR_CODE	= 0x2c,	/* 错误码：bit28:26 类型，bit25 方向，bit15:0 位置 */
	CAN_RX_ERR_CNT	= 0x34,
	CAN_TX_ERR_CNT	= 0x38,
	CAN_IDCODE	= 0x3c,	/* 接收过滤：ID */
	CAN_IDMASK	= 0x40,	/* 接收过滤：掩码 */
	CAN_NBTP	= 0x100,	/* 经典 CAN 位定时 */
	CAN_RXFC	= 0x118,	/* RX FIFO 控制：低 1 位使能，bit6:4 帧数 */
	CAN_IDCODE0	= 0x120,	/* 过滤表 0..4（和 IDCODE/IDMASK 一起构成 6 组） */
	CAN_IDMASK0	= 0x124,
	CAN_IDCODE1	= 0x128,
	CAN_IDMASK1	= 0x12c,
	CAN_IDCODE2	= 0x130,
	CAN_IDMASK2	= 0x134,
	CAN_IDCODE3	= 0x138,
	CAN_IDMASK3	= 0x13c,
	CAN_IDCODE4	= 0x140,
	CAN_IDMASK4	= 0x144,
	CAN_TXFIC	= 0x200,	/* TX 帧信息：FORMAT/RTR/DLC */
	CAN_TXID	= 0x204,	/* TX ID */
	CAN_TXDAT0	= 0x208,	/* TX 数据 0..3 字节（一个寄存器 4 字节） */
	CAN_TXDAT1	= 0x20c,	/* TX 数据 4..7 字节 */
	CAN_RXFIC	= 0x300,	/* RX 帧信息 */
	CAN_RXID	= 0x304,	/* RX ID */
	CAN_RXTS	= 0x308,	/* RX 时间戳 */
	CAN_RXDAT0	= 0x30c,	/* RX 数据 0..15 */
};

/* CAN_MODE 位 */
// CAN_MODE是一个 32 位寄存器，每一位单独控制一项功能；BIT(n)就是 1 << n，表示第 n 位
#define MODE_FDOE	BIT(15)		/* FD 操作使能（经典 CAN 也照原厂置位） */
#define MODE_AUTO_RETX	BIT(10)
#define MODE_RXSORT	BIT(7)
#define MODE_TXORDER	BIT(6)
#define MODE_RXSTX	BIT(5)
#define MODE_LBACK	BIT(4)		/* 内部回环 */
#define MODE_SILENT	BIT(3)		/* 只听模式 */
#define MODE_SELF_TEST	BIT(2)		/* 自测（loopback 时与 LBACK 一起置位） */
#define MODE_SLEEP	BIT(1)
#define WORK_MODE	BIT(0)		/* 1=工作，0=复位 */

/* CAN_CMD 位 */
#define CAN_TX0_REQ	BIT(0)
#define CAN_TX1_REQ	BIT(1)
#define CAN_TX_REQ_FULL	(CAN_TX0_REQ | CAN_TX1_REQ)

/* CAN_INT 位 */
#define RX_FINISH_INT		BIT(0)
#define TX_FINISH_INT		BIT(1)
#define ERR_WARN_INT		BIT(2)
#define RX_BUF_OV_INT		BIT(3)
#define PASSIVE_ERR_INT		BIT(4)
#define TX_LOSTARB_INT		BIT(5)
#define BUS_ERR_INT		BIT(6)
#define RX_FIFO_FULL_INT	BIT(7)
#define RX_FIFO_OV_INT		BIT(8)
#define BUS_OFF_INT		BIT(9)
#define BUS_OFF_RECOVERY_INT	BIT(10)

/* CAN_NBTP 位域 */
#define NBTP_MODE_3_SAMPLES	BIT(31)
#define NBTP_NSJW_SHIFT		24
#define NBTP_NBRP_SHIFT		16
#define NBTP_NTSEG2_SHIFT	8
#define NBTP_NTSEG1_SHIFT	0

/* CAN_TXFIC/RXFIC 位域（经典 CAN 只用 FORMAT/RTR/DLC） */
#define FORMAT_SHIFT		7
#define FORMAT_MASK		BIT(FORMAT_SHIFT)
#define RTR_SHIFT		6
#define RTR_MASK		BIT(RTR_SHIFT)
#define DLC_SHIFT		0
#define DLC_MASK		GENMASK(3, 0)

#define CAN_RX_FILTER_MASK	0x1fffffff	/* 接受全部 ID */
#define CAN_RX_FIFO_SHIFT	4		/* RXFC bit6:4 = FIFO 中帧数 */
#define CAN_RX_FIFO_MASK	GENMASK(6, 4)

#define DRV_NAME	"rk_can0"

/* 位定时参数：决定 CAN 子系统允许用户配什么样的 bitrate/sample-point。
 * 换算规则见 rk_can0_set_bittiming()。brp_inc=2 是硬件要求（分频只能是偶数）。 */
static const struct can_bittiming_const rk_can0_bittiming_const = {
	.name		= DRV_NAME,
	.tseg1_min	= 1,
	.tseg1_max	= 128,
	.tseg2_min	= 1,
	.tseg2_max	= 128,
	.sjw_max	= 128,
	.brp_min	= 1,
	.brp_max	= 256,
	.brp_inc	= 2,
};

/* --------------------------------------------------------------------------
 * 驱动私有数据
 *
 * 注意第一个成员必须是 struct can_priv：alloc_candev() 分配的是
 * netdev_priv(ndev) 指向的一块内存，CAN 子系统通过 netdev_priv() 拿到
 * can_priv 指针，而驱动用 container_of 式的思路把 can_priv 当首成员，
 * 于是两份视角指向同一块内存（这是 Linux 里"子系统基类 + 驱动扩展"的写法）。
 * -------------------------------------------------------------------------- */
struct rk_can0 {
	struct can_priv can;		/* 必须放在第一位，见上 */
	struct device *dev;
	void __iomem *base;		/* 寄存器基地址（ioremap 后的） */
	struct clk_bulk_data *clks;	/* baudclk + apb_pclk */
	int num_clks;
	struct reset_control *rstc;	/* 两颗复位：can / can-apb */
	struct napi_struct napi;	/* 接收用 NAPI，避免中断风暴 */
};

static inline u32 rk_can0_read(const struct rk_can0 *priv, u32 reg)
{
	return readl(priv->base + reg);
}

static inline void rk_can0_write(const struct rk_can0 *priv, u32 reg, u32 val)
{
	writel(val, priv->base + reg);
}

/* ==========================================================================
 * 硬件模式切换
 * ========================================================================== */

/*
 * 进入复位模式：CAN 控制器的大部分配置寄存器（位定时、过滤器、模式位）
 * 只在复位模式（MODE=0）下才能写。这和很多外设"先关再配"是一个套路。
 */
static int rk_can0_set_reset_mode(struct net_device *ndev)
{
	struct rk_can0 *priv = netdev_priv(ndev);

	reset_control_assert(priv->rstc);
	udelay(2);
	reset_control_deassert(priv->rstc);
	rk_can0_write(priv, CAN_MODE, 0);

	return 0;
}

/* 离开复位模式：置 WORK_MODE，控制器开始参与总线仲裁/收发。 */
static void rk_can0_set_normal_mode(struct net_device *ndev)
{
	struct rk_can0 *priv = netdev_priv(ndev);
	u32 val = rk_can0_read(priv, CAN_MODE);

	val |= WORK_MODE;
	rk_can0_write(priv, CAN_MODE, val);
}

/* ==========================================================================
 * can_priv 回调：位定时
 * ========================================================================== */

/*
 * 把 CAN 子系统算好的 bittiming（brp/sjw/prop_seg/phase_seg1/phase_seg2）
 * 写进 NBTP 寄存器。换算规则直接沿用原厂驱动：
 *
 *   硬件 brp = (软件 brp / 2) - 1      （brp_inc = 2）
 *   硬件 sjw = 软件 sjw - 1
 *   硬件 tseg1 = prop_seg + phase_seg1 - 1
 *   硬件 tseg2 = phase_seg2 - 1
 *
 * 这些 -1 是因为 CAN 位时间的段在寄存器里是"长度减一"的编码。
 */
static int rk_can0_set_bittiming(struct net_device *ndev)
{
	struct rk_can0 *priv = netdev_priv(ndev);
	const struct can_bittiming *bt = &priv->can.bittiming;
	u16 brp, sjw, tseg1, tseg2;
	u32 reg;

	if (!bt->brp || bt->brp % 2) {
		netdev_err(ndev, "brp=%u 必须是正的偶数（brp_inc=2）\n", bt->brp);
		return -EINVAL;
	}

	brp = (bt->brp >> 1) - 1;
	sjw = bt->sjw - 1;
	tseg1 = bt->prop_seg + bt->phase_seg1 - 1;
	tseg2 = bt->phase_seg2 - 1;

	reg = (brp << NBTP_NBRP_SHIFT) |
	      (sjw << NBTP_NSJW_SHIFT) |
	      (tseg1 << NBTP_NTSEG1_SHIFT) |
	      (tseg2 << NBTP_NTSEG2_SHIFT);

	/* 三采样点：只听/低速总线时更稳，由 ctrlmode 决定 */
	if (priv->can.ctrlmode & CAN_CTRLMODE_3_SAMPLES)
		reg |= NBTP_MODE_3_SAMPLES;

	rk_can0_write(priv, CAN_NBTP, reg);

	netdev_dbg(ndev, "%s: bitrate=%u brp=%u tseg1=%u tseg2=%u sjw=%u\n",
		   __func__, bt->bitrate, bt->brp, tseg1 + 1, tseg2 + 1, bt->sjw);

	return 0;
}

/* 错误计数器：CAN 子系统在 `ip -d link show` 或错误统计时来读 */
static int rk_can0_get_berr_counter(const struct net_device *ndev,
				    struct can_berr_counter *bec)
{
	struct rk_can0 *priv = netdev_priv(ndev);

	bec->rxerr = rk_can0_read(priv, CAN_RX_ERR_CNT) & 0xff;
	bec->txerr = rk_can0_read(priv, CAN_TX_ERR_CNT) & 0xff;

	return 0;
}

/* ==========================================================================
 * 控制器启动/停止（被 ndo_open / do_set_mode(CAN_MODE_START) 调用）
 * ========================================================================== */

static int rk_can0_start(struct net_device *ndev)
{
	struct rk_can0 *priv = netdev_priv(ndev);
	u32 val;

	/* 1) 复位模式：下面所有寄存器都能写 */
	rk_can0_set_reset_mode(ndev);

	/* 2) 打开所有中断（bit=1 表示屏蔽，所以写 0） */
	rk_can0_write(priv, CAN_INT_MASK, 0);

	/* 3) 过滤器全部"接受"：IDCODE=0，IDMASK=全 1 的掩码
	 *    硬件语义：收到的 ID & ~mask == idcode & ~mask 才进 FIFO。
	 *    掩码全 1 时 idcode 的对应位被忽略，等价于 accept all。 */
	rk_can0_write(priv, CAN_IDCODE, 0);
	rk_can0_write(priv, CAN_IDMASK, CAN_RX_FILTER_MASK);
	rk_can0_write(priv, CAN_IDCODE0, 0);
	rk_can0_write(priv, CAN_IDMASK0, CAN_RX_FILTER_MASK);
	rk_can0_write(priv, CAN_IDCODE1, 0);
	rk_can0_write(priv, CAN_IDMASK1, CAN_RX_FILTER_MASK);
	rk_can0_write(priv, CAN_IDCODE2, 0);
	rk_can0_write(priv, CAN_IDMASK2, CAN_RX_FILTER_MASK);
	rk_can0_write(priv, CAN_IDCODE3, 0);
	rk_can0_write(priv, CAN_IDMASK3, CAN_RX_FILTER_MASK);
	rk_can0_write(priv, CAN_IDCODE4, 0);
	rk_can0_write(priv, CAN_IDMASK4, CAN_RX_FILTER_MASK);

	/* 4) 使能 RX FIFO */
	rk_can0_write(priv, CAN_RXFC,
		      rk_can0_read(priv, CAN_RXFC) | BIT(0));

	/* 5) 模式位：用默认的 FDOE；再按 ctrlmode 加 loopback/listen-only */
	val = rk_can0_read(priv, CAN_MODE);
	val |= MODE_FDOE;

	if (priv->can.ctrlmode & CAN_CTRLMODE_LOOPBACK)
		val |= MODE_SELF_TEST | MODE_LBACK;

	if (priv->can.ctrlmode & CAN_CTRLMODE_LISTENONLY)
		val |= MODE_SILENT;

	rk_can0_write(priv, CAN_MODE, val);

	/* 6) 位定时（必须在复位模式下写，所以放在 WORK_MODE 之前） */
	rk_can0_set_bittiming(ndev);

	/* 7) 进工作模式 */
	rk_can0_set_normal_mode(ndev);

	priv->can.state = CAN_STATE_ERROR_ACTIVE;

	return 0;
}

static void rk_can0_stop(struct net_device *ndev)
{
	struct rk_can0 *priv = netdev_priv(ndev);

	priv->can.state = CAN_STATE_STOPPED;

	/* 回复位模式，并屏蔽所有中断（避免关设备后还有中断进来访问 skb） */
	rk_can0_set_reset_mode(ndev);
	rk_can0_write(priv, CAN_INT_MASK, 0xffff);
}

/*
 * do_set_mode：CAN 子系统在"总线关闭后重启"时调用。
 * `ip link set can0 type can restart` 或 restart-ms 到点自动重启，都会走到这。
 */
static int rk_can0_set_mode(struct net_device *ndev, enum can_mode mode)
{
	int err;

	switch (mode) {
	case CAN_MODE_START:
		err = rk_can0_start(ndev);
		if (err) {
			netdev_err(ndev, "重启 CAN 控制器失败: %d\n", err);
			return err;
		}
		if (netif_queue_stopped(ndev))
			netif_wake_queue(ndev);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/* ==========================================================================
 * 发送路径
 * ========================================================================== */

/*
 * skb 里是一个 struct can_frame（经典 CAN）：
 *
 *   cf->can_id : CAN_EFF_FLAG / CAN_RTR_FLAG 标志 + 11/29 位 ID
 *   cf->len    : 数据长度（0..8），硬件里编码成 DLC
 *   cf->data[] : 数据
 *
 * 发送完成不是同步的：写 CMD.TX0_REQ 后立刻返回，硬件发完后触发
 * TX_FINISH_INT，在中断里再 can_get_echo_skb() 把 skb 还给网络栈并统计。
 * 为了不丢包，进函数先 netif_stop_queue()，中断里 netif_wake_queue()。
 */
static netdev_tx_t rk_can0_start_xmit(struct sk_buff *skb,
				      struct net_device *ndev)
{
	struct rk_can0 *priv = netdev_priv(ndev);
	struct can_frame *cf = (struct can_frame *)skb->data;
	u32 id, fic, data[2] = {0, 0};

	/* CAN 子系统通用校验：长度/标志非法就直接丢，并计入 tx_dropped */
	if (can_dropped_invalid_skb(ndev, skb))
		return NETDEV_TX_OK;

	/* 经典 CAN 的 skb 长度必须是 CAN_MTU（16），FD 帧走 alloc_canfd_skb，
	 * 本驱动不声明 CAN_CTRLMODE_FD，所以这里理论上收不到 FD 帧。 */
	if (unlikely(cf->len > CAN_MAX_DLEN)) {
		netdev_err(ndev, "经典 CAN 不支持 len=%u\n", cf->len);
		dev_kfree_skb(skb);
		ndev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}

	netif_stop_queue(ndev);

	/* 帧信息：扩展帧置 FORMAT；远程帧置 RTR；DLC 就是长度 */
	fic = cf->len & DLC_MASK;
	if (cf->can_id & CAN_EFF_FLAG)
		fic |= FORMAT_MASK;
	if (cf->can_id & CAN_RTR_FLAG)
		fic |= RTR_MASK;

	/* 硬件里 29 位 ID 直接写满 32 位；11 位 ID 只写低 11 位 */
	id = (cf->can_id & CAN_EFF_FLAG) ?
	     (cf->can_id & CAN_EFF_MASK) : (cf->can_id & CAN_SFF_MASK);

	/* 8 字节数据按 4 字节一组写进 TXDAT0/TXDAT1。
	 * 用 memcpy 而不是 *(u32 *) 强转：can_frame.data 只保证 1 字节对齐，
	 * 在部分架构上强转会触发 unaligned access。 */
	memcpy(data, cf->data, cf->len > 4 ? 4 : cf->len);
	rk_can0_write(priv, CAN_TXDAT0, data[0]);
	if (cf->len > 4) {
		memcpy(data, cf->data + 4, cf->len - 4);
		rk_can0_write(priv, CAN_TXDAT1, data[0]);
	}

	rk_can0_write(priv, CAN_TXID, id);
	rk_can0_write(priv, CAN_TXFIC, fic);

	/* echo skb：把 skb 存进 priv->can.echo_skb[0]，硬件发完的中断里取回。
	 * 这是 CAN 驱动特有的一步 —— 网络栈需要 skb 回显来统计 tx 完成。 */
	can_put_echo_skb(skb, ndev, 0, 0);

	/* MODE.SPACE_RX：原厂在写 CMD 前后各置位/清零一次，
	 * 给内部状态机留出把 TX 请求排进发送缓冲的时间。 */
	rk_can0_write(priv, CAN_MODE,
		      rk_can0_read(priv, CAN_MODE) | BIT(12));
	rk_can0_write(priv, CAN_CMD, CAN_TX0_REQ);
	rk_can0_write(priv, CAN_MODE,
		      rk_can0_read(priv, CAN_MODE) & ~BIT(12));

	/* 统计放在中断里做（tx_packets/tx_bytes 都在 TX_FINISH 中断里累加），
	 * 因为此刻帧还没真正发出去，拿不到长度；这是 CAN 驱动的惯例。 */

	return NETDEV_TX_OK;
}

/* ==========================================================================
 * 接收路径
 * ========================================================================== */

/*
 * 从 RX FIFO 读一帧。硬件 FIFO 每读一次 RXFRD 就弹出一部分：
 *   第 1 读：FIC（帧信息）
 *   第 2 读：ID
 *   第 3 读：时间戳
 *   第 4..19 读：16 个数据字（读写 8 字节也照读 16 个，硬件 FIFO 的固定格式）
 *
 * 返回 1 表示"处理了一条（可能为空帧）"，NAPI 的 quota 就是按这个累加。
 */
static int rk_can0_rx_one(struct net_device *ndev)
{
	struct rk_can0 *priv = netdev_priv(ndev);
	struct net_device_stats *stats = &ndev->stats;
	struct can_frame *cf;
	struct sk_buff *skb;
	u32 fic, id, ts, data[16];
	int i;

	fic = rk_can0_read(priv, CAN_RXFIC);
	id = rk_can0_read(priv, CAN_RXID);
	ts = rk_can0_read(priv, CAN_RXTS);
	for (i = 0; i < ARRAY_SIZE(data); i++)
		data[i] = rk_can0_read(priv, CAN_RXDAT0);

	/* RXTS 只是硬件给的计数，本驱动不上报时间戳，读出来是为了推进 FIFO */
	netdev_dbg(ndev, "rx ts=%u\n", ts);

	/* 空帧：RXFIC/RXID 都是 0，说明 FIFO 计数和实际内容对不上 */
	if (!fic && !id)
		return 1;

	skb = alloc_can_skb(ndev, &cf);
	if (!skb) {
		stats->rx_dropped++;
		return 1;
	}

	/* 经典 CAN 的 DLC -> len 转换（DLC 9..15 在经典 CAN 里映射成 8） */
	cf->len = can_cc_dlc2len(fic & DLC_MASK);

	if (fic & FORMAT_MASK) {
		cf->can_id = (id & CAN_EFF_MASK) | CAN_EFF_FLAG;
	} else {
		cf->can_id = id & CAN_SFF_MASK;
	}
	if (fic & RTR_MASK)
		cf->can_id |= CAN_RTR_FLAG;

	/* 远程帧没有数据段 */
	if (!(cf->can_id & CAN_RTR_FLAG)) {
		for (i = 0; i < cf->len; i += 4)
			memcpy(cf->data + i, &data[i / 4],
			       min_t(int, 4, cf->len - i));
	}

	stats->rx_packets++;
	stats->rx_bytes += cf->len;
	netif_rx(skb);

	return 1;
}

/* RX FIFO 里当前有几帧 */
static int rk_can0_rx_fifo_cnt(struct net_device *ndev)
{
	struct rk_can0 *priv = netdev_priv(ndev);
	u32 val;

	if (read_poll_timeout_atomic(rk_can0_read, val,
				     (val & CAN_RX_FIFO_MASK) >> CAN_RX_FIFO_SHIFT,
				     0, 500000, false, priv, CAN_RXFC))
		netdev_dbg(ndev, "读 RX FIFO 计数超时\n");

	return (val & CAN_RX_FIFO_MASK) >> CAN_RX_FIFO_SHIFT;
}

/*
 * NAPI poll：中断里只 napi_schedule()，真正的收包在这里做。
 * 好处是一次中断可以批量收多帧，避免每帧一次中断（中断风暴）。
 * 收完如果不足 6 帧就认为流量停了，napi_complete 并重新打开 RX 中断。
 */
static int rk_can0_rx_poll(struct napi_struct *napi, int quota)
{
	struct net_device *ndev = napi->dev;
	struct rk_can0 *priv = netdev_priv(ndev);
	int work_done = 0;
	int cnt;

	cnt = rk_can0_rx_fifo_cnt(ndev);
	while (cnt-- > 0 && work_done < quota)
		work_done += rk_can0_rx_one(ndev);

	if (work_done < 6) {
		napi_complete_done(napi, work_done);
		/* 重新打开 RX 中断（bit0=0 表示不屏蔽） */
		rk_can0_write(priv, CAN_INT_MASK, 0);
	}

	return work_done;
}

/* ==========================================================================
 * 错误中断：这里只做"最小可读"的处理，把错误码解析出来打到 dmesg
 * ========================================================================== */

static void rk_can0_report_err(struct net_device *ndev, u32 isr)
{
	struct rk_can0 *priv = netdev_priv(ndev);
	struct net_device_stats *stats = &ndev->stats;
	u32 err = rk_can0_read(priv, CAN_ERR_CODE);

	stats->rx_errors++;

	if (isr & BUS_OFF_INT) {
		/* 总线关闭：TX 错误计数 > 255。CAN 子系统要求驱动置 state 并
		 * 停队列；重启由 `ip link set can0 type can restart` 触发
		 * rk_can0_set_mode(CAN_MODE_START)。 */
		priv->can.state = CAN_STATE_BUS_OFF;
		netif_stop_queue(ndev);
		netdev_err(ndev, "总线关闭（ERR_CODE=0x%08x），重启: ip link set can0 type can restart\n", err);
	} else if (isr & PASSIVE_ERR_INT) {
		priv->can.state = CAN_STATE_ERROR_PASSIVE;
		netdev_warn(ndev, "进入错误被动状态（ERR_CODE=0x%08x）\n", err);
	} else if (isr & ERR_WARN_INT) {
		priv->can.state = CAN_STATE_ERROR_WARNING;
		netdev_warn(ndev, "错误警告（ERR_CODE=0x%08x）\n", err);
	}
}

/* ==========================================================================
 * 中断处理
 * ========================================================================== */

static irqreturn_t rk_can0_irq(int irq, void *dev_id)
{
	struct net_device *ndev = dev_id;
	struct rk_can0 *priv = netdev_priv(ndev);
	struct net_device_stats *stats = &ndev->stats;
	u32 isr, cmd;

	isr = rk_can0_read(priv, CAN_INT);

	/* --- 发送完成 --- */
	if (isr & TX_FINISH_INT) {
		/* 等硬件把 CMD 里的 TX 请求位清掉，再清 CMD */
		if (read_poll_timeout_atomic(rk_can0_read, cmd,
					     !(cmd & CAN_TX_REQ_FULL),
					     0, 5000000, false, priv, CAN_CMD))
			netdev_err(ndev, "等待 TX 请求完成超时\n");

		rk_can0_write(priv, CAN_CMD, 0);

		/* 把 xmit 时存的 skb 取回来，返回它的长度 */
		stats->tx_bytes += can_get_echo_skb(ndev, 0, NULL);
		stats->tx_packets++;
		netif_wake_queue(ndev);
	}

	/* --- 接收：屏蔽 RX 中断，交给 NAPI 批量收 --- */
	if (isr & RX_FINISH_INT) {
		rk_can0_write(priv, CAN_INT_MASK, RX_FINISH_INT);
		napi_schedule(&priv->napi);
	}

	/* --- 错误 --- */
	if (isr & (ERR_WARN_INT | PASSIVE_ERR_INT | BUS_ERR_INT |
		   BUS_OFF_INT | RX_BUF_OV_INT)) {
		rk_can0_report_err(ndev, isr);
	}

	/* 写 1 清中断标志 */
	rk_can0_write(priv, CAN_INT, isr);

	return IRQ_HANDLED;
}

/* ==========================================================================
 * ndo_open / ndo_stop
 * ========================================================================== */

static int rk_can0_open(struct net_device *ndev)
{
	struct rk_can0 *priv = netdev_priv(ndev);
	int err;

	/* 通用打开：检查 bittiming 是否已配置、维护 can.state */
	err = open_candev(ndev);
	if (err)
		return err;

	err = rk_can0_start(ndev);
	if (err) {
		netdev_err(ndev, "启动 CAN 控制器失败: %d\n", err);
		close_candev(ndev);
		return err;
	}

	napi_enable(&priv->napi);
	netif_start_queue(ndev);

	if (priv->can.ctrlmode & CAN_CTRLMODE_LOOPBACK)
		netdev_info(ndev, "已打开（loopback 模式）\n");
	else
		netdev_info(ndev, "已打开\n");

	return 0;
}

static int rk_can0_close(struct net_device *ndev)
{
	struct rk_can0 *priv = netdev_priv(ndev);

	netif_stop_queue(ndev);
	napi_disable(&priv->napi);
	rk_can0_stop(ndev);
	close_candev(ndev);

	return 0;
}

static const struct net_device_ops rk_can0_netdev_ops = {
	.ndo_open	= rk_can0_open,
	.ndo_stop	= rk_can0_close,
	.ndo_start_xmit	= rk_can0_start_xmit,
	.ndo_change_mtu	= can_change_mtu,	/* CAN 子系统提供：CAN_MTU <-> CANFD_MTU */
};

/* ==========================================================================
 * probe / remove
 * ========================================================================== */

static int rk_can0_probe(struct platform_device *pdev)
{
	struct net_device *ndev;
	struct rk_can0 *priv;
	int irq, err;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return dev_err_probe(&pdev->dev, irq, "拿不到中断号\n");

	/* 1) 分配 net_device + 私有区。
	 *    alloc_candev(size, echo_skb_max)：echo_skb_max=1，即同时只有一个
	 *    待回显的 skb（硬件 TX 缓冲 1 帧）。 */
	ndev = alloc_candev(sizeof(*priv), 1);
	if (!ndev)
		return -ENOMEM;

	priv = netdev_priv(ndev);
	priv->dev = &pdev->dev;
	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base)) {
		err = PTR_ERR(priv->base);
		goto err_free_candev;
	}

	/* 2) 时钟：baudclk（位定时基准）+ apb_pclk（寄存器访问）。
	 *    原厂用 runtime PM 管，这里简化成 probe 使能、remove 关闭。 */
	priv->num_clks = devm_clk_bulk_get_all(&pdev->dev, &priv->clks);
	if (priv->num_clks < 1) {
		err = -ENODEV;
		goto err_free_candev;
	}
	err = clk_bulk_prepare_enable(priv->num_clks, priv->clks);
	if (err)
		goto err_free_candev;

	/* 3) 复位：dts 里 reset-names = "can", "can-apb" */
	priv->rstc = devm_reset_control_array_get_exclusive(&pdev->dev);
	if (IS_ERR(priv->rstc)) {
		err = PTR_ERR(priv->rstc);
		goto err_clk_disable;
	}

	/* 4) 注册中断 */
	err = devm_request_irq(&pdev->dev, irq, rk_can0_irq, 0,
			       dev_name(&pdev->dev), ndev);
	if (err) {
		dev_err(&pdev->dev, "request_irq 失败: %d\n", err);
		goto err_clk_disable;
	}

	/* 5) can_priv 装配：这部分就是"设备驱动层"的核心功课 */
	priv->can.clock.freq		= clk_get_rate(priv->clks[0].clk);
	priv->can.bittiming_const	= &rk_can0_bittiming_const;
	priv->can.do_set_bittiming	= rk_can0_set_bittiming;
	priv->can.do_set_mode		= rk_can0_set_mode;
	priv->can.do_get_berr_counter	= rk_can0_get_berr_counter;
	priv->can.ctrlmode_supported	= CAN_CTRLMODE_LOOPBACK |
					  CAN_CTRLMODE_LISTENONLY |
					  CAN_CTRLMODE_3_SAMPLES |
					  CAN_CTRLMODE_BERR_REPORTING;
	priv->can.state			= CAN_STATE_STOPPED;

	/* 6) netdev 装配 */
	ndev->netdev_ops = &rk_can0_netdev_ops;
	ndev->irq	 = irq;
	/* IFF_ECHO：告诉网络栈"这个设备会把发出的帧回显给用户态抓包"，
	 * 配合 can_put_echo_skb/can_get_echo_skb 使用。 */
	ndev->flags	|= IFF_ECHO;

	netif_napi_add(ndev, &priv->napi, rk_can0_rx_poll);

	platform_set_drvdata(pdev, ndev);
	SET_NETDEV_DEV(ndev, &pdev->dev);

	/* 7) 注册到 CAN 子系统：会创建 can0，之后 `ip link` 就能看到 */
	err = register_candev(ndev);
	if (err) {
		dev_err(&pdev->dev, "register_candev 失败: %d\n", err);
		goto err_napi_del;
	}

	dev_info(&pdev->dev, "%s 注册成功，时钟 %u Hz，中断 %d\n",
		 ndev->name, priv->can.clock.freq, irq);

	return 0;

err_napi_del:
	netif_napi_del(&priv->napi);
err_clk_disable:
	clk_bulk_disable_unprepare(priv->num_clks, priv->clks);
err_free_candev:
	free_candev(ndev);

	return err;
}

static int rk_can0_remove(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);
	struct rk_can0 *priv = netdev_priv(ndev);

	unregister_candev(ndev);
	netif_napi_del(&priv->napi);
	clk_bulk_disable_unprepare(priv->num_clks, priv->clks);
	free_candev(ndev);

	return 0;
}

static const struct of_device_id rk_can0_of_match[] = {
	/* 和 rk356x.dtsi 里 can@fe570000 的 compatible 完全一致 */
	{ .compatible = "rockchip,rk3568-can-2.0" },
	{ }
};
MODULE_DEVICE_TABLE(of, rk_can0_of_match);

static struct platform_driver rk_can0_driver = {
	.driver = {
		.name		= DRV_NAME,
		.of_match_table	= rk_can0_of_match,
	},
	.probe	= rk_can0_probe,
	.remove	= rk_can0_remove,
};
module_platform_driver(rk_can0_driver);

MODULE_AUTHOR("学习用示例");
MODULE_DESCRIPTION("RK3568 板载 CAN0 经典 CAN 驱动（BSP 学习版）");
MODULE_LICENSE("GPL");

/* ==========================================================================
 * 四、把本驱动和字符设备工程对照着看（README 里有完整版，这里留提纲）
 * ==========================================================================
 *
 *   字符设备（led8/at24c02/...）        CAN（本驱动）
 *   ------------------------------     ------------------------------
 *   注册设备号 / cdev                   register_candev()
 *   class_create + device_create        网络栈自动建 /sys/class/net/can0
 *   file_operations.read/write          net_device_ops.ndo_start_xmit + RX 中断
 *   unlocked_ioctl                      ip link set ... type can（netlink）
 *   open/close 里 kref                  ndo_open/ndo_stop + can_priv.state
 *   自己的环形缓冲                      echo_skb（发送回显）+ RX FIFO
 *   用户自己写的 poll/select            socket + PF_CAN（CAN_RAW）
 *
 * 一句话：CAN 驱动不面向"文件"，而面向"报文"；它的"读写"是网络栈的
 * 收发包路径，配置入口是 netlink，状态入口是 sysfs 和 ethtool。
 *
 * 五、TODO（对照原厂驱动可以继续做的东西）
 *   - CANFD：data_bittiming、DBTP/TDCR、BRS/FDF 位；
 *   - TX1 双帧：扩展帧的硬件时序 workaround；
 *   - tx_err_delay_work：no-ACK 重发；
 *   - 错误帧上报：alloc_can_err_skb + can_rx 注册；
 *   - runtime PM / system PM；
 *   - ethtool get_drvinfo / get_link。
 * ========================================================================== */
