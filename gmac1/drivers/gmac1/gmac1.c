// SPDX-License-Identifier: GPL-2.0
/*
 * gmac1.c —— 泰山派 RK3566 板载千兆以太网控制器（DWMAC 4.20a）教学精简驱动
 *
 * ============================================================================
 * 一、从虚拟网卡（vnet）到真实硬件网卡（gmac1），到底多了哪 5 块核心拼图？
 * ============================================================================
 *
 *   1. 硬件资源初始化（probe）：
 *      ioremap(0xfe010000) 映射寄存器、platform_get_irq_byname("macirq") 取中断、
 *      clk 使能时钟、reset 释放 MAC 复位、GPIO 脉冲复位外挂 RTL8211F PHY 芯片。
 *
 *   2. MDIO 总线 + phylib 联动（MAC <-> PHY）：
 *      注册 mii_bus 实现 Clause 22 寄存器读写，通过 of_phy_connect() 绑定设备树
 *      里的 phy@0（RTL8211F）；网线插拔或协商出 1000M/100M/全双工时，内核回调
 *      gmac1_adjust_link() 把速率和双工位写入 GMAC_CONFIG 寄存器。
 *
 *   3. DMA 一致性描述符环 + 流式 DMA 映射（核心数据通路）：
 *      - dma_alloc_coherent() 申请硬件与 CPU 共享的 TX/RX 描述符数组（Ring）；
 *      - dma_map_single() 把 skb->data 刷 Cache 并转换成 DMA 物理总线地址；
 *      - dma_wmb() / dma_rmb() 内存屏障确保描述符字段与 OWN 位写入顺序不乱序；
 *      - 写 DMA_CH0_TX_END_ADDR / RX_END_ADDR 尾指针寄存器（“敲门铃”）启动 DMA。
 *
 *   4. 硬件中断 ISR + NAPI 关/开中断闭环：
 *      硬中断 gmac1_isr() -> 读并清 DMA_CH0_STATUS（W1C）-> 写 DMA_CH0_INTR_ENA=0
 *      关硬件中断 -> napi_schedule_irqoff() -> 软中断 gmac1_napi_poll() 批量回收 TX
 *      + 收 RX 包 -> 队列抽空后 napi_complete_done() -> 重新使能硬件中断。
 *
 *   5. RX 预先填充与补充 + TX 异步回收：
 *      - RX：ndo_open() 时先用空 sk_buff 填满整条 RX 环交给 DMA；poll 收到一帧
 *            上交协议栈的同时，立刻分配新 sk_buff 补回该描述符槽位；
 *      - TX：ndo_start_xmit() 把 skb 交进 TX 环就返回，等硬件发完清零 TDES3_OWN
 *            后，再由 poll 里的 gmac1_tx_clean() 解除 DMA 映射并释放 skb。
 *
 * ============================================================================
 * 二、本教学驱动刻意裁掉的生产级复杂度（只在注释里说明原厂 stmmac 还会干嘛）
 * ============================================================================
 *   - 只用单 DMA 通道（Channel 0），不做多队列 RSS / MTL 复杂权重调度；
 *   - 只做单描述符线性帧（ndo_start_xmit 开头调 skb_linearize），不做 SG/TSO；
 *   - 不做硬件校验和卸载、VLAN 硬件过滤、PTP 时间戳、EEE 节能、电源管理 PM；
 *   - 不改板子原有 GRF 时钟延时（假设 U-Boot 或默认配置已就位；真实 dwmac-rk.c
 *     会额外通过 syscon/regmap 把设备树 tx_delay/rx_delay 写进 RK3568 GRF）。
 *
 * ============================================================================
 * 三、推荐阅读顺序（从上往下刚好对应硬件工作流程）
 * ============================================================================
 *   1. 数据结构与环索引工具函数
 *   2. 底层寄存器操作助手（复位 / MAC 地址 / MTL+DMA 初始化 / 中断开关）
 *   3. MDIO 读写与 PHY 链路回调（gmac1_mdio_read/write、gmac1_adjust_link）
 *   4. DMA 描述符环分配、RX 预填充与销毁
 *   5. 硬件中断 ISR + NAPI（TX 回收 + RX 收包与补包）
 *   6. net_device_ops（open / stop / start_xmit / stats / rx_mode / eth_ioctl）
 *   7. ethtool_ops（直接复用 phylib 查速率双工 + 查 Ring 大小与扩展统计）
 *   8. platform_driver（probe / remove 硬件资源完整装配与逆序卸载）
 */

#include <linux/atomic.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/phy.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/u64_stats_sync.h>

#include "gmac1_regs.h"

#define DRV_NAME		"gmac1"
#define DRV_VERSION		"1.0-edu"

/* 默认 TX/RX 描述符环大小（必须是 2 的幂，便于用 & (ring_size - 1) 高效回绕） */
#define GMAC1_DEFAULT_RING_SIZE	64
#define GMAC1_MIN_RING_SIZE	16
#define GMAC1_MAX_RING_SIZE	1024

/*
 * 每个 RX 缓冲区大小：
 *   标准以太网帧最大 = 1500(MTU) + 14(ETH头) + 4(VLAN) + 4(FCS) = 1522 字节。
 *   取 2048 字节（4 字节对齐），足够容纳标准帧且方便 DMA 突发搬运。
 */
#define GMAC1_RX_BUF_SIZE	2048

/* TX 环空余槽位低于 2 时暂停队列，回收到 8 个空位以上时唤醒队列（迟滞防抖） */
#define GMAC1_TX_STOP_THRESH	2
#define GMAC1_TX_WAKE_THRESH	8

/* 硬件复位与 MDIO 轮询超时时间（微秒） */
#define GMAC1_POLL_INTERVAL_US	100
#define GMAC1_RESET_TIMEOUT_US	100000	/* 100 ms */
#define GMAC1_MDIO_TIMEOUT_US	10000	/*  10 ms */

/*
 * ============================================================================
 * 1. 数据结构定义
 * ============================================================================
 */

/*
 * 软件侧缓冲区跟踪结构（与硬件 struct gmac1_desc 一一对应）
 *
 * 【为什么要拆成“硬件描述符环”和“软件 buf 数组”两张表？】
 *   硬件描述符 struct gmac1_desc 只有 16 字节，必须严格按芯片手册布局，
 *   不能往里面塞 Linux 的 struct sk_buff * 指针；而且硬件回写 RX 描述符时
 *   会覆盖掉原本的 des0/des1 物理地址！
 *   所以驱动必须再配一张同长度的软件数组 tx_bufs[] / rx_bufs[]，用来记住：
 *   第 i 号描述符对应哪个 sk_buff、它映射出的 dma_addr_t 是多少、长度是多少，
 *   等硬件用完之后我们才能正确执行 dma_unmap_single() 和释放/上交 skb。
 */
struct gmac1_buf {
	struct sk_buff *skb;
	dma_addr_t dma;
	unsigned int len;
};

/* Per-CPU 64 位无锁收发统计（与 vnet 相同，是现代 Linux 网卡驱动标准写法） */
struct gmac1_pcpu_stats {
	struct u64_stats_sync syncp;
	u64 tx_packets;
	u64 tx_bytes;
	u64 tx_errors;
	u64 tx_dropped;
	u64 rx_packets;
	u64 rx_bytes;
	u64 rx_errors;
	u64 rx_dropped;
};

/* 真实网卡驱动的私有主结构体（通过 alloc_etherdev 紧跟在 net_device 后面分配） */
struct gmac1_priv {
	struct net_device *ndev;
	struct device *dev;

	/* --- 硬件寄存器与中断资源（probe 中从设备树解析） --- */
	void __iomem *ioaddr;		/* ioremap 后的 0xfe010000 虚拟基址 */
	int irq;			/* GIC 中断号（设备树 macirq） */

	/* --- 时钟、MAC 复位、外部 PHY 复位引脚 --- */
	struct clk *clk_mac;		/* stmmaceth：MAC 核心主时钟 */
	struct clk *clk_aclk;		/* aclk_mac：AXI DMA 总线时钟 */
	struct clk *clk_pclk;		/* pclk_mac：APB 寄存器访问时钟 */
	struct reset_control *rst;	/* SRST_A_GMAC1：MAC 硬件复位线 */
	struct gpio_desc *phy_reset_gpio; /* GPIO0_C7：RTL8211F 物理芯片复位脚 */

	/* --- MDIO 总线与 PHY（物理层收发器） --- */
	struct mii_bus *mii_bus;	/* 我们向内核注册的 MDIO 总线 */
	struct phy_device *phydev;	/* 绑定到的板载 PHY（phy@0，即 RTL8211F） */
	phy_interface_t phy_mode;	/* 设备树 phy-mode（泰山派为 PHY_INTERFACE_MODE_RGMII） */
	int old_link;			/* 记录上次链路状态，避免 adjust_link 重复刷寄存器 */
	int old_speed;
	int old_duplex;

	/* --- NAPI 轮询上下文 --- */
	struct napi_struct napi;

	/* --- 保护寄存器读-改-写的轻量自旋锁（如 adjust_link 与 NAPI 开关中断） --- */
	spinlock_t hw_lock;

	/* --- TX / RX DMA 描述符环（真实网卡收发核心） --- */
	unsigned int ring_size;		/* 环槽位数（2 的幂，默认 64） */

	struct gmac1_desc *tx_ring;	/* TX 描述符环虚拟地址（CPU 读写用） */
	dma_addr_t tx_ring_dma;		/* TX 描述符环物理地址（写进 DMA_CH0_TX_BASE_ADDR） */
	struct gmac1_buf *tx_bufs;	/* TX 软件跟踪数组 */
	unsigned int tx_head;		/* 生产者指针：ndo_start_xmit 下一个要填的槽位 */
	unsigned int tx_tail;		/* 消费者指针：gmac1_tx_clean 下一个要回收的槽位 */

	struct gmac1_desc *rx_ring;	/* RX 描述符环虚拟地址 */
	dma_addr_t rx_ring_dma;		/* RX 描述符环物理地址（写进 DMA_CH0_RX_BASE_ADDR） */
	struct gmac1_buf *rx_bufs;	/* RX 软件跟踪数组 */
	unsigned int rx_next;		/* 下一个待 NAPI 收割并重新补包的 RX 槽位 */

	/* --- 统计与教学诊断计数（ethtool -S 可见） --- */
	struct gmac1_pcpu_stats __percpu *pstats;
	atomic64_t irq_count;		/* 硬中断 gmac1_isr 被触发次数 */
	atomic64_t napi_polls;		/* NAPI 回调 gmac1_napi_poll 执行次数 */
	atomic64_t tx_cleaned;		/* 成功回收的 TX 描述符总数 */
	atomic64_t rx_refill_fail;	/* 内存紧张导致 RX 补包失败次数 */
	atomic64_t tx_timeouts;		/* 触发 ndo_tx_timeout 次数 */
};

/* 环形索引辅助函数：利用 2 的幂位掩码实现 O(1) 环形回绕 */
static inline unsigned int gmac1_ring_idx(unsigned int pos, unsigned int size)
{
	return pos & (size - 1);
}

/*
 * 计算 TX 环当前还有多少空槽位可填：
 *   tx_head 和 tx_tail 都使用无符号整数单调递增（自然溢出回绕），
 *   因此「已占用槽位数 = tx_head - tx_tail」，永远不需要判断 head < tail！
 *   减 1 是为了避免环完全填满时与“空环”状态混淆。
 */
static inline unsigned int gmac1_tx_free_slots(const struct gmac1_priv *priv)
{
	unsigned int used = READ_ONCE(priv->tx_head) - READ_ONCE(priv->tx_tail);

	return (priv->ring_size - 1) - used;
}

/* 计算某槽位描述符自身的 DMA 物理地址（用于写 TX/RX 尾指针门铃寄存器） */
static inline dma_addr_t gmac1_desc_dma(dma_addr_t base, unsigned int idx)
{
	return base + (dma_addr_t)idx * sizeof(struct gmac1_desc);
}

/*
 * ============================================================================
 * 2. 底层寄存器读写与硬件初始化助手
 * ============================================================================
 */

static inline u32 gmac1_read(const struct gmac1_priv *priv, u32 reg)
{
	return readl(priv->ioaddr + reg);
}

static inline void gmac1_write(const struct gmac1_priv *priv, u32 reg, u32 val)
{
	writel(val, priv->ioaddr + reg);
}

/* 开关 DMA Channel 0 硬中断（调用者需注意并发，ISR/poll 中均在锁保护下操作） */
static void gmac1_irq_enable_locked(struct gmac1_priv *priv)
{
	gmac1_write(priv, DMA_CH0_INTR_ENA, DMA_CH0_INTR_DEFAULT_MASK);
}

static void gmac1_irq_disable_locked(struct gmac1_priv *priv)
{
	gmac1_write(priv, DMA_CH0_INTR_ENA, 0);
}

/*
 * 脉冲复位外部 PHY 芯片（泰山派板载 RTL8211F，复位脚 GPIO0_C7，低有效）
 * 时序参考板级设备树 tspi-rk3566-gmac1-v10.dtsi：
 *   snps,reset-delays-us = <0 20000 100000>;  （拉低 20ms，释放后等 100ms）
 * 如果不做这一步，RTL8211F 可能处于未复位态，MDIO 读出的 PHY ID 全是 0xFFFF。
 */
static void gmac1_reset_phy(struct gmac1_priv *priv)
{
	if (!priv->phy_reset_gpio)
		return;

	gpiod_set_value_cansleep(priv->phy_reset_gpio, 1); /* active = 拉低复位 */
	msleep(20);
	gpiod_set_value_cansleep(priv->phy_reset_gpio, 0); /* deassert = 释放复位 */
	msleep(100);
}

/*
 * 执行 DWMAC4 软件总复位：
 *   向 DMA_BUS_MODE 写 bit0=1，等待硬件把所有内部状态机清零后自动把 bit0 清 0。
 *   【注意】DMA 软复位需要外部 PHY 提供 RX 时钟（RGMII RXC）才能正常完成！
 *   因此必须先复位并唤醒 PHY，再调 DMA 软复位，这是嵌入式调网卡的经典踩坑点。
 */
static int gmac1_dma_soft_reset(struct gmac1_priv *priv)
{
	u32 val;
	int ret;

	gmac1_write(priv, DMA_BUS_MODE, DMA_BUS_MODE_SFT_RESET);

	ret = readl_poll_timeout(priv->ioaddr + DMA_BUS_MODE, val,
				 !(val & DMA_BUS_MODE_SFT_RESET),
				 GMAC1_POLL_INTERVAL_US,
				 GMAC1_RESET_TIMEOUT_US);
	if (ret)
		dev_err(priv->dev, "DMA 软复位超时（常见原因：PHY 未出时钟）\n");

	return ret;
}

/* 把 6 字节本机 MAC 地址写入硬件过滤器寄存器 GMAC_ADDR0_HIGH/LOW */
static void gmac1_write_mac_addr(struct gmac1_priv *priv, const u8 *mac)
{
	u32 hi = ((u32)mac[5] << 8) | mac[4] | GMAC_ADDR_AE;
	u32 lo = ((u32)mac[3] << 24) | ((u32)mac[2] << 16) |
		 ((u32)mac[1] << 8) | mac[0];

	gmac1_write(priv, GMAC_ADDR0_HIGH, hi);
	gmac1_write(priv, GMAC_ADDR0_LOW, lo);
}

/*
 * 按真实 DWMAC 4.20a 上电顺序配置 MAC + MTL + DMA 寄存器：
 *   第 1 步：DMA 软复位
 *   第 2 步：写入本机 MAC 地址与包过滤模式
 *   第 3 步：配置 MTL Queue 0 为 Store-and-Forward（整帧进 FIFO 再发/再收）
 *   第 4 步：把 TX/RX 描述符环的 64 位物理基址、环长度、RX 缓冲区大小写进 DMA
 *   第 5 步：使能 MAC 收发（TE/RE）与 DMA 收发（ST/SR），并敲响 RX 尾指针门铃
 */
static int gmac1_hw_start(struct gmac1_priv *priv)
{
	u32 val;
	int ret;
	dma_addr_t rx_tail_dma;

	ret = gmac1_dma_soft_reset(priv);
	if (ret)
		return ret;

	/* 写入本机 MAC 地址，硬件会自动丢弃目的 MAC 不匹配的单播帧 */
	gmac1_write_mac_addr(priv, priv->ndev->dev_addr);

	/* 配置 MTL 队列 0：收发均采用存储转发模式（Store-and-Forward） */
	gmac1_write(priv, MTL_CHAN0_TX_OP_MODE,
		    MTL_OP_MODE_TSF | MTL_OP_MODE_TXQEN);
	gmac1_write(priv, MTL_CHAN0_RX_OP_MODE, MTL_OP_MODE_RSF);

	/* 告知 DMA 控制器：TX/RX 描述符环在 DDR 内存里的 64 位物理起始地址 */
	gmac1_write(priv, DMA_CH0_TX_BASE_ADDR_HI, upper_32_bits(priv->tx_ring_dma));
	gmac1_write(priv, DMA_CH0_TX_BASE_ADDR,    lower_32_bits(priv->tx_ring_dma));
	gmac1_write(priv, DMA_CH0_RX_BASE_ADDR_HI, upper_32_bits(priv->rx_ring_dma));
	gmac1_write(priv, DMA_CH0_RX_BASE_ADDR,    lower_32_bits(priv->rx_ring_dma));

	/* 硬件规定 RING_LEN 写入「描述符个数 - 1」 */
	gmac1_write(priv, DMA_CH0_TX_RING_LEN, priv->ring_size - 1);
	gmac1_write(priv, DMA_CH0_RX_RING_LEN, priv->ring_size - 1);

	/* 配置 RX DMA 缓冲区大小为 2048 字节（RBSZ 位域位于 bit[14:1]） */
	val = (GMAC1_RX_BUF_SIZE << DMA_RX_CTRL_RBSZ_SHIFT) & DMA_RX_CTRL_RBSZ_MASK;
	gmac1_write(priv, DMA_CH0_RX_CONTROL, val);

	/* 配置 TX DMA 允许预取下一包（OSP） */
	gmac1_write(priv, DMA_CH0_TX_CONTROL, DMA_TX_CTRL_OSP);

	/* 清除复位后可能残留的旧中断标志 */
	gmac1_write(priv, DMA_CH0_STATUS, DMA_ST_CLEAR_ALL);

	/* 配置 MAC 层基础参数：自动剥离 CRC（ACS），默认先设 1000M 全双工，等 PHY 协商后微调 */
	val = GMAC_CONFIG_ACS | GMAC_CONFIG_DM | GMAC_CONFIG_SPEED_1000 |
	      GMAC_CONFIG_TE | GMAC_CONFIG_RE;
	gmac1_write(priv, GMAC_CONFIG, val);

	/* 正式启动 DMA 发送和接收引擎 */
	gmac1_write(priv, DMA_CH0_TX_CONTROL, DMA_TX_CTRL_OSP | DMA_TX_CTRL_ST);
	val = ((GMAC1_RX_BUF_SIZE << DMA_RX_CTRL_RBSZ_SHIFT) & DMA_RX_CTRL_RBSZ_MASK) |
	      DMA_RX_CTRL_SR;
	gmac1_write(priv, DMA_CH0_RX_CONTROL, val);

	/*
	 * 敲响 RX 尾指针门铃（告诉 DMA：整个 RX 环的描述符都已经填好空 skb，可以开始收包！）
	 * 指向环末尾之后的地址表示所有 [0 .. ring_size-1] 槽位均可用。
	 */
	rx_tail_dma = gmac1_desc_dma(priv->rx_ring_dma, priv->ring_size);
	gmac1_write(priv, DMA_CH0_RX_END_ADDR, lower_32_bits(rx_tail_dma));

	return 0;
}

/* 停止 MAC 与 DMA 收发引擎（ndo_stop 时调用） */
static void gmac1_hw_stop(struct gmac1_priv *priv)
{
	u32 val;

	/* 先关 DMA，再关 MAC，防止关闭过程中 DMA 还在往 DDR 写数据 */
	val = gmac1_read(priv, DMA_CH0_TX_CONTROL);
	gmac1_write(priv, DMA_CH0_TX_CONTROL, val & ~DMA_TX_CTRL_ST);

	val = gmac1_read(priv, DMA_CH0_RX_CONTROL);
	gmac1_write(priv, DMA_CH0_RX_CONTROL, val & ~DMA_RX_CTRL_SR);

	val = gmac1_read(priv, GMAC_CONFIG);
	gmac1_write(priv, GMAC_CONFIG, val & ~(GMAC_CONFIG_TE | GMAC_CONFIG_RE));
}

/*
 * ============================================================================
 * 3. MDIO 总线驱动与 PHY 链路回调（真实网卡必不可少的一半）
 * ============================================================================
 *
 * 【为什么 MAC 驱动里还要写 MDIO 总线？】
 *   SoC 内部的 GMAC 只是数字逻辑（MAC 层），不能直接驱动网线里的差分模拟电信号；
 *   板子上外挂了一颗 RTL8211F（PHY 芯片）负责编解码电信号与网线自协商。
 *   MAC 通过两根低速管理线（MDC 时钟 + MDIO 数据）读写 PHY 内部的 32 个 16 位寄存器：
 *     - Reg 0x00 (BMCR)  : 基本控制（软复位、自协商使能、强制速率）
 *     - Reg 0x01 (BMSR)  : 基本状态（网线插没插、自协商完成了没）
 *     - Reg 0x02 / 0x03  : PHY ID（RTL8211F 为 0x001c / 0xc916，内核靠它匹配 realtek.c 驱动！）
 *   我们只需实现下面 read/write 两个回调并注册 mii_bus，内核 phylib 就会自动完成
 *   PHY 识别、轮询网线插拔和自动协商，并在状态变化时回调我们的 gmac1_adjust_link()！
 */

static int gmac1_mdio_wait_idle(struct gmac1_priv *priv)
{
	u32 val;

	return readl_poll_timeout(priv->ioaddr + GMAC_MDIO_ADDR, val,
				  !(val & GMAC_MDIO_GB),
				  GMAC1_POLL_INTERVAL_US,
				  GMAC1_MDIO_TIMEOUT_US);
}

static int gmac1_mdio_read(struct mii_bus *bus, int phyaddr, int phyreg)
{
	struct gmac1_priv *priv = bus->priv;
	u32 addr;
	int ret;

	/* 本教学驱动只演示标准 Clause 22（寄存器 0~31），不处理 Clause 45 */
	if (phyreg & MII_ADDR_C45)
		return -EOPNOTSUPP;

	ret = gmac1_mdio_wait_idle(priv);
	if (ret)
		return ret;

	/* 拼装控制字：PHY 地址 + 寄存器地址 + 时钟分频 + 读操作码 + GB=1 触发传输 */
	addr = ((u32)phyaddr << GMAC_MDIO_PA_SHIFT) & GMAC_MDIO_PA_MASK;
	addr |= ((u32)phyreg << GMAC_MDIO_RDA_SHIFT) & GMAC_MDIO_RDA_MASK;
	addr |= GMAC_MDIO_CR_150_250M | GMAC_MDIO_GOC_READ | GMAC_MDIO_GB;

	gmac1_write(priv, GMAC_MDIO_ADDR, addr);

	ret = gmac1_mdio_wait_idle(priv);
	if (ret)
		return ret;

	return (int)(gmac1_read(priv, GMAC_MDIO_DATA) & GMAC_MDIO_DATA_MASK);
}

static int gmac1_mdio_write(struct mii_bus *bus, int phyaddr, int phyreg,
			    u16 phydata)
{
	struct gmac1_priv *priv = bus->priv;
	u32 addr;
	int ret;

	if (phyreg & MII_ADDR_C45)
		return -EOPNOTSUPP;

	ret = gmac1_mdio_wait_idle(priv);
	if (ret)
		return ret;

	/* 写操作必须先把 16 位数据放进 GMAC_MDIO_DATA，再写 GMAC_MDIO_ADDR 触发 */
	gmac1_write(priv, GMAC_MDIO_DATA, phydata);

	addr = ((u32)phyaddr << GMAC_MDIO_PA_SHIFT) & GMAC_MDIO_PA_MASK;
	addr |= ((u32)phyreg << GMAC_MDIO_RDA_SHIFT) & GMAC_MDIO_RDA_MASK;
	addr |= GMAC_MDIO_CR_150_250M | GMAC_MDIO_GOC_WRITE | GMAC_MDIO_GB;

	gmac1_write(priv, GMAC_MDIO_ADDR, addr);

	return gmac1_mdio_wait_idle(priv);
}

/*
 * 注册 MDIO 总线并扫描设备树子节点 mdio { phy@0 { ... }; }
 * 成功注册后，内核会自动读取 phy@0 的 ID 寄存器并绑定对应的 PHY 驱动（RTL8211F）。
 */
static int gmac1_mdio_register(struct gmac1_priv *priv)
{
	struct device_node *mdio_np;
	struct mii_bus *bus;
	int ret;

	bus = devm_mdiobus_alloc(priv->dev);
	if (!bus)
		return -ENOMEM;

	bus->name   = "rk3566-gmac1-edu-mdio";
	bus->read   = gmac1_mdio_read;
	bus->write  = gmac1_mdio_write;
	bus->priv   = priv;
	bus->parent = priv->dev;
	snprintf(bus->id, MII_BUS_ID_SIZE, "%s-mdio", dev_name(priv->dev));

	/* 从设备树当前 &gmac1 节点下查找名为 "mdio" 的子节点 */
	mdio_np = of_get_child_by_name(priv->dev->of_node, "mdio");
	ret = of_mdiobus_register(bus, mdio_np);
	of_node_put(mdio_np);
	if (ret) {
		dev_err(priv->dev, "注册 MDIO 总线失败: %d\n", ret);
		return ret;
	}

	priv->mii_bus = bus;
	return 0;
}

/*
 * gmac1_adjust_link() —— phylib 链路状态机回调（每当网线插拔/速率变化时由内核调用）
 *
 * 这里把 PHY 协商出的结果同步到 MAC 的 GMAC_CONFIG 寄存器：
 *   - 协商成 1000M / 100M / 10M -> 更新 PS、FES 两位
 *   - 协商成全双工 / 半双工     -> 更新 DM 位
 * 注意：真实瑞芯微驱动（dwmac-rk.c）在这里还会同时调用 clk_set_rate() 把
 * RGMII TX 时钟切换成 125MHz(1000M) / 25MHz(100M) / 2.5MHz(10M)。
 */
static void gmac1_adjust_link(struct net_device *ndev)
{
	struct gmac1_priv *priv = netdev_priv(ndev);
	struct phy_device *phydev = ndev->phydev;
	unsigned long flags;
	bool changed = false;

	if (!phydev)
		return;

	spin_lock_irqsave(&priv->hw_lock, flags);

	if (phydev->link) {
		u32 ctrl = gmac1_read(priv, GMAC_CONFIG);

		if (phydev->duplex != priv->old_duplex) {
			if (phydev->duplex)
				ctrl |= GMAC_CONFIG_DM;
			else
				ctrl &= ~GMAC_CONFIG_DM;
			priv->old_duplex = phydev->duplex;
			changed = true;
		}

		if (phydev->speed != priv->old_speed) {
			ctrl &= ~GMAC_CONFIG_SPEED_MASK;
			switch (phydev->speed) {
			case SPEED_1000:
				ctrl |= GMAC_CONFIG_SPEED_1000;
				break;
			case SPEED_100:
				ctrl |= GMAC_CONFIG_SPEED_100;
				break;
			case SPEED_10:
				ctrl |= GMAC_CONFIG_SPEED_10;
				break;
			default:
				netdev_warn(ndev, "不支持的协商速率: %d\n",
					    phydev->speed);
				break;
			}
			priv->old_speed = phydev->speed;
			changed = true;
		}

		if (changed)
			gmac1_write(priv, GMAC_CONFIG, ctrl);

		if (!priv->old_link) {
			priv->old_link = 1;
			changed = true;
		}
	} else if (priv->old_link) {
		priv->old_link   = 0;
		priv->old_speed  = SPEED_UNKNOWN;
		priv->old_duplex = DUPLEX_UNKNOWN;
		changed = true;
	}

	spin_unlock_irqrestore(&priv->hw_lock, flags);

	/* 仅在状态真正变化时打印标准内核链路日志（Link is Up - 1Gbps/Full ...） */
	if (changed)
		phy_print_status(phydev);
}

/*
 * ============================================================================
 * 4. DMA 描述符环分配、RX 预填充与清理
 * ============================================================================
 */

/*
 * 为 RX 环的第 idx 号槽位分配一个全新的空 sk_buff，映射 DMA 地址，并把所有权交给 DMA。
 *
 * 【为什么用 netdev_alloc_skb_ip_align() 而不是普通的 alloc_skb()？】
 *   以太网头占 14 字节（不是 4 字节的整数倍！）。如果在缓冲区开头预留 2 字节
 *   空隙（NET_IP_ALIGN = 2），那么 2 + 14 = 16，紧随其后的 IPv4/TCP 头部就能
 *   天然 4 字节/16 字节对齐，大幅提升 ARM64 协议栈解析速度。
 */
static int gmac1_rx_refill_one(struct gmac1_priv *priv, unsigned int idx)
{
	struct gmac1_desc *desc = &priv->rx_ring[idx];
	struct gmac1_buf *buf = &priv->rx_bufs[idx];
	struct sk_buff *skb;
	dma_addr_t dma;

	skb = netdev_alloc_skb_ip_align(priv->ndev, GMAC1_RX_BUF_SIZE);
	if (unlikely(!skb)) {
		atomic64_inc(&priv->rx_refill_fail);
		return -ENOMEM;
	}

	/*
	 * 流式 DMA 映射（DMA_FROM_DEVICE）：
	 *   告诉内核把这块内存的 CPU Cache 无效化（invalidate），并返回物理总线地址，
	 *   确保之后 DMA 往 DDR 写入的新数据不会被 CPU 旧 Cache 遮盖。
	 */
	dma = dma_map_single(priv->dev, skb->data, GMAC1_RX_BUF_SIZE,
			     DMA_FROM_DEVICE);
	if (unlikely(dma_mapping_error(priv->dev, dma))) {
		dev_kfree_skb_any(skb);
		atomic64_inc(&priv->rx_refill_fail);
		return -ENOMEM;
	}

	buf->skb = skb;
	buf->dma = dma;
	buf->len = GMAC1_RX_BUF_SIZE;

	/* 填写硬件 RX 描述符（Read Format） */
	desc->des0 = cpu_to_le32(lower_32_bits(dma));
	desc->des1 = cpu_to_le32(upper_32_bits(dma));
	desc->des2 = 0;

	/*
	 * 【关键内存屏障 dma_wmb()】：
	 *   必须保证 des0/des1/des2 先落盘对 DMA 可见，【最后】才能把 des3 的
	 *   RDES3_OWN（bit31）置 1！否则 ARM64 乱序执行可能导致 DMA 看到 OWN=1
	 *   时，des0 里的地址还没写完，DMA 就会把网包写飞到随机内存导致内核崩溃！
	 */
	dma_wmb();
	desc->des3 = cpu_to_le32(RDES3_BUF1V | RDES3_IOC | RDES3_OWN);

	return 0;
}

/* 分配 TX/RX 一致性描述符环 + 软件跟踪数组，并预先填满整条 RX 环 */
static int gmac1_rings_alloc(struct gmac1_priv *priv)
{
	size_t ring_bytes = priv->ring_size * sizeof(struct gmac1_desc);
	unsigned int i;
	int ret;

	/*
	 * 一致性 DMA 内存（dma_alloc_coherent）：
	 *   描述符环由 CPU 和 DMA 控制器高频交替读写，使用 coherent 内存
	 *   （通常映射为 non-cacheable 或由 CCI 硬件维护一致性），避免每次改一个
	 *   描述符都要手动刷 Cache。
	 */
	priv->tx_ring = dma_alloc_coherent(priv->dev, ring_bytes,
					   &priv->tx_ring_dma, GFP_KERNEL);
	if (!priv->tx_ring)
		return -ENOMEM;

	priv->rx_ring = dma_alloc_coherent(priv->dev, ring_bytes,
					   &priv->rx_ring_dma, GFP_KERNEL);
	if (!priv->rx_ring) {
		ret = -ENOMEM;
		goto err_free_tx_ring;
	}

	priv->tx_bufs = kcalloc(priv->ring_size, sizeof(*priv->tx_bufs),
				GFP_KERNEL);
	priv->rx_bufs = kcalloc(priv->ring_size, sizeof(*priv->rx_bufs),
				GFP_KERNEL);
	if (!priv->tx_bufs || !priv->rx_bufs) {
		ret = -ENOMEM;
		goto err_free_bufs;
	}

	priv->tx_head = 0;
	priv->tx_tail = 0;
	priv->rx_next = 0;

	/* 预先把整条 RX 环都塞满空 sk_buff，交给硬件准备收包 */
	for (i = 0; i < priv->ring_size; i++) {
		ret = gmac1_rx_refill_one(priv, i);
		if (ret)
			goto err_free_rx_skbs;
	}

	return 0;

err_free_rx_skbs:
	while (i > 0) {
		i--;
		dma_unmap_single(priv->dev, priv->rx_bufs[i].dma,
				 priv->rx_bufs[i].len, DMA_FROM_DEVICE);
		dev_kfree_skb_any(priv->rx_bufs[i].skb);
		priv->rx_bufs[i].skb = NULL;
	}
err_free_bufs:
	kfree(priv->rx_bufs);
	kfree(priv->tx_bufs);
	priv->rx_bufs = NULL;
	priv->tx_bufs = NULL;
	dma_free_coherent(priv->dev, ring_bytes, priv->rx_ring, priv->rx_ring_dma);
	priv->rx_ring = NULL;
err_free_tx_ring:
	dma_free_coherent(priv->dev, ring_bytes, priv->tx_ring, priv->tx_ring_dma);
	priv->tx_ring = NULL;
	return ret;
}

/* 解除所有残留 skb 的 DMA 映射、释放内存并归还一致性描述符环 */
static void gmac1_rings_free(struct gmac1_priv *priv)
{
	size_t ring_bytes = priv->ring_size * sizeof(struct gmac1_desc);
	unsigned int i;

	if (priv->tx_bufs) {
		for (i = 0; i < priv->ring_size; i++) {
			if (priv->tx_bufs[i].skb) {
				dma_unmap_single(priv->dev, priv->tx_bufs[i].dma,
						 priv->tx_bufs[i].len,
						 DMA_TO_DEVICE);
				dev_kfree_skb_any(priv->tx_bufs[i].skb);
				priv->tx_bufs[i].skb = NULL;
			}
		}
		kfree(priv->tx_bufs);
		priv->tx_bufs = NULL;
	}

	if (priv->rx_bufs) {
		for (i = 0; i < priv->ring_size; i++) {
			if (priv->rx_bufs[i].skb) {
				dma_unmap_single(priv->dev, priv->rx_bufs[i].dma,
						 priv->rx_bufs[i].len,
						 DMA_FROM_DEVICE);
				dev_kfree_skb_any(priv->rx_bufs[i].skb);
				priv->rx_bufs[i].skb = NULL;
			}
		}
		kfree(priv->rx_bufs);
		priv->rx_bufs = NULL;
	}

	if (priv->rx_ring) {
		dma_free_coherent(priv->dev, ring_bytes,
				  priv->rx_ring, priv->rx_ring_dma);
		priv->rx_ring = NULL;
	}

	if (priv->tx_ring) {
		dma_free_coherent(priv->dev, ring_bytes,
				  priv->tx_ring, priv->tx_ring_dma);
		priv->tx_ring = NULL;
	}
}

/*
 * ============================================================================
 * 5. 硬件中断 ISR + NAPI 轮询（TX 异步回收 + RX 收包补包）
 * ============================================================================
 */

/*
 * gmac1_isr() —— 真实硬中断顶半部（Hard IRQ 上下文，必须极短极快！）
 *
 * 【真实网卡中断 + NAPI 的经典四步曲】：
 *   1. 读 DMA_CH0_STATUS 确认是不是本网卡产生的中断（不是则返回 IRQ_NONE）；
 *   2. 写回 status 清除中断挂起位（W1C = Write-1-to-Clear）；
 *   3. 写 DMA_CH0_INTR_ENA = 0 【关闭硬件中断】（防止高流量下每秒触发十万次硬中断）；
 *   4. 调用 napi_schedule_irqoff() 把收包和 TX 回收交给软中断里的 gmac1_napi_poll()。
 */
static irqreturn_t gmac1_isr(int irq, void *dev_id)
{
	struct net_device *ndev = dev_id;
	struct gmac1_priv *priv = netdev_priv(ndev);
	u32 status;

	status = gmac1_read(priv, DMA_CH0_STATUS);
	if (!(status & (DMA_ST_NIS | DMA_ST_AIS)))
		return IRQ_NONE;

	atomic64_inc(&priv->irq_count);

	/* 写 1 清除当前已触发的 DMA 中断状态位 */
	gmac1_write(priv, DMA_CH0_STATUS, status & DMA_ST_CLEAR_ALL);

	if (unlikely(status & DMA_ST_FBE))
		netdev_err_once(ndev, "DMA 致命总线错误: status=0x%08x\n", status);

	/* 只要有收包中断(RI)或发完中断(TI)，就关掉 DMA 中断并切入 NAPI 批量轮询 */
	if (status & (DMA_ST_RI | DMA_ST_TI | DMA_ST_RBU)) {
		spin_lock(&priv->hw_lock);
		gmac1_irq_disable_locked(priv);
		spin_unlock(&priv->hw_lock);

		napi_schedule_irqoff(&priv->napi);
	}

	return IRQ_HANDLED;
}

/*
 * gmac1_tx_clean() —— 回收硬件已经发送完毕的 TX 描述符与 sk_buff
 *
 * 对比虚拟网卡：
 *   vnet 是在发包时直接把 skb 移交给对端；
 *   真实网卡发包时 DMA 需要时间把数据搬到网线上，所以 ndo_start_xmit() 不能立刻
 *   释放 skb，必须等 DMA 发完把 TDES3_OWN 清 0 后，由本函数解映射并释放 skb！
 */
static void gmac1_tx_clean(struct gmac1_priv *priv)
{
	struct net_device *ndev = priv->ndev;
	struct gmac1_pcpu_stats *s = this_cpu_ptr(priv->pstats);
	unsigned int tail = priv->tx_tail;
	unsigned int head = READ_ONCE(priv->tx_head);
	unsigned int cleaned = 0;

	while (tail != head) {
		unsigned int idx = gmac1_ring_idx(tail, priv->ring_size);
		struct gmac1_desc *desc = &priv->tx_ring[idx];
		struct gmac1_buf *buf = &priv->tx_bufs[idx];
		u32 des3 = le32_to_cpu(desc->des3);

		/* OWN 仍为 1 说明硬件 DMA 还没发完这个包，后面的更没发完，直接停 */
		if (des3 & TDES3_OWN)
			break;

		/* 读屏障：确保在读取 TDES3_ES 等回写状态位之前已看到 OWN=0 */
		dma_rmb();

		if (buf->skb) {
			dma_unmap_single(priv->dev, buf->dma, buf->len,
					 DMA_TO_DEVICE);

			u64_stats_update_begin(&s->syncp);
			if (unlikely(des3 & TDES3_ES)) {
				s->tx_errors++;
			} else {
				s->tx_packets++;
				s->tx_bytes += buf->len;
			}
			u64_stats_update_end(&s->syncp);

			/* 正常消费完成用 dev_consume_skb_any（与异常丢包 kfree 区分） */
			dev_consume_skb_any(buf->skb);
			buf->skb = NULL;
			buf->dma = 0;
			buf->len = 0;
		}

		/* 清空描述符，避免残留旧标志 */
		desc->des0 = 0;
		desc->des1 = 0;
		desc->des2 = 0;
		desc->des3 = 0;

		tail++;
		cleaned++;
	}

	if (cleaned) {
		WRITE_ONCE(priv->tx_tail, tail);
		atomic64_add(cleaned, &priv->tx_cleaned);

		/* 内存屏障确保 tx_tail 对另一核的 ndo_start_xmit 可见，再决定是否唤醒队列 */
		smp_mb();
		if (netif_queue_stopped(ndev) &&
		    gmac1_tx_free_slots(priv) >= GMAC1_TX_WAKE_THRESH)
			netif_wake_queue(ndev);
	}
}

/*
 * gmac1_rx_poll() —— 从 RX DMA 描述符环批量收割新到的数据包，并立刻补充空 sk_buff
 */
static int gmac1_rx_poll(struct gmac1_priv *priv, int budget)
{
	struct net_device *ndev = priv->ndev;
	struct gmac1_pcpu_stats *s = this_cpu_ptr(priv->pstats);
	int work_done = 0;
	bool refilled = false;

	while (work_done < budget) {
		unsigned int idx = gmac1_ring_idx(priv->rx_next, priv->ring_size);
		struct gmac1_desc *desc = &priv->rx_ring[idx];
		struct gmac1_buf *buf = &priv->rx_bufs[idx];
		struct sk_buff *skb;
		u32 des3 = le32_to_cpu(desc->des3);
		unsigned int pkt_len;

		/* OWN=1 表示这个槽位依然归 DMA 硬件等待收包，尚未到达新帧 */
		if (des3 & RDES3_OWN)
			break;

		/* 读屏障：确认看到 OWN=0 后，再读取回写长度和错误标志 */
		dma_rmb();

		skb = buf->skb;
		if (unlikely(!skb))
			break;

		/* 解除 DMA 映射（同步 Cache，让 CPU 读到 DMA 刚写入 DDR 的真实报文） */
		dma_unmap_single(priv->dev, buf->dma, buf->len, DMA_FROM_DEVICE);
		buf->skb = NULL;
		buf->dma = 0;
		buf->len = 0;

		/*
		 * 校验帧完整性：
		 *   正常单描述符完整帧应满足 FD=1 && LD=1 且无 ES 错误位且不是上下文描述符。
		 */
		if (unlikely((des3 & RDES3_ES) || (des3 & RDES3_CTXT) ||
			     !(des3 & RDES3_FD) || !(des3 & RDES3_LD))) {
			dev_kfree_skb_any(skb);
			u64_stats_update_begin(&s->syncp);
			s->rx_errors++;
			u64_stats_update_end(&s->syncp);
		} else {
			pkt_len = des3 & RDES3_PL_MASK;
			if (unlikely(pkt_len == 0 || pkt_len > GMAC1_RX_BUF_SIZE)) {
				dev_kfree_skb_any(skb);
				u64_stats_update_begin(&s->syncp);
				s->rx_errors++;
				u64_stats_update_end(&s->syncp);
			} else {
				/*
				 * 推进 skb->tail 标记真实收到的字节数，
				 * 再用 eth_type_trans() 剥离 14 字节以太网头、识别协议类型，
				 * 最后通过 napi_gro_receive() 交给 Linux 网络协议栈！
				 */
				skb_put(skb, pkt_len);
				skb->protocol = eth_type_trans(skb, ndev);

				u64_stats_update_begin(&s->syncp);
				s->rx_packets++;
				s->rx_bytes += pkt_len;
				u64_stats_update_end(&s->syncp);

				napi_gro_receive(&priv->napi, skb);
			}
		}

		/* 【核心动作】：刚拿走一个满包，立刻往这个槽位补一个新空 sk_buff 交回 DMA！ */
		if (gmac1_rx_refill_one(priv, idx) == 0)
			refilled = true;

		priv->rx_next++;
		work_done++;
	}

	/* 只要补充过 RX 描述符，就敲一下 RX 尾指针门铃通知 DMA 继续收包 */
	if (refilled) {
		dma_addr_t tail_dma = gmac1_desc_dma(priv->rx_ring_dma,
						     gmac1_ring_idx(priv->rx_next,
								    priv->ring_size));
		gmac1_write(priv, DMA_CH0_RX_END_ADDR, lower_32_bits(tail_dma));
	}

	return work_done;
}

/*
 * gmac1_napi_poll() —— NAPI 软中断总入口（每次被调度同时做 TX 回收 + RX 收包）
 */
static int gmac1_napi_poll(struct napi_struct *napi, int budget)
{
	struct gmac1_priv *priv = container_of(napi, struct gmac1_priv, napi);
	int rx_done;

	atomic64_inc(&priv->napi_polls);

	/* 1. 先回收发完的 TX 描述符，及时腾出环空间 */
	gmac1_tx_clean(priv);

	/* 2. 再最多收 budget(64) 个 RX 数据包上交协议栈 */
	rx_done = gmac1_rx_poll(priv, budget);

	/*
	 * 3. 若本轮收包数 < budget，说明 RX 环已处理干净：
	 *    调用 napi_complete_done() 退出 NAPI 轮询态，并重新打开 DMA 硬中断！
	 */
	if (rx_done < budget) {
		if (napi_complete_done(napi, rx_done)) {
			unsigned long flags;

			spin_lock_irqsave(&priv->hw_lock, flags);
			gmac1_irq_enable_locked(priv);
			spin_unlock_irqrestore(&priv->hw_lock, flags);
		}
	}

	return rx_done;
}

/*
 * ============================================================================
 * 6. 核心操作集 net_device_ops（真实网卡的 open / stop / xmit / ioctl）
 * ============================================================================
 */

/*
 * gmac1_open() —— 对应 `ip link set <ifname> up`
 *
 * 真实网卡启动的标准 6 步顺序（每一步出错都要干净回滚）：
 *   1. 连接设备树指定的外部 PHY（of_phy_connect）
 *   2. 申请并预填充 TX/RX DMA 描述符环
 *   3. 初始化 MAC/MTL/DMA 寄存器并启动硬件收发引擎
 *   4. 注册硬中断 ISR（request_irq）
 *   5. 启用 NAPI + 开启 DMA 硬件中断 + 启动内核发包队列
 *   6. 启动 PHY 状态机（phy_start -> 开始检测网线与自协商）
 */
static int gmac1_open(struct net_device *ndev)
{
	struct gmac1_priv *priv = netdev_priv(ndev);
	struct device_node *phy_np;
	unsigned long flags;
	int ret;

	/* 1. 查找设备树 phy-handle = <&rgmii_phy0> 并连接到 RTL8211F PHY */
	phy_np = of_parse_phandle(priv->dev->of_node, "phy-handle", 0);
	if (!phy_np) {
		netdev_err(ndev, "设备树缺少 phy-handle 属性\n");
		return -ENODEV;
	}

	priv->old_link   = 0;
	priv->old_speed  = SPEED_UNKNOWN;
	priv->old_duplex = DUPLEX_UNKNOWN;

	priv->phydev = of_phy_connect(ndev, phy_np, gmac1_adjust_link,
				      0, priv->phy_mode);
	of_node_put(phy_np);
	if (!priv->phydev) {
		netdev_err(ndev, "无法连接到外部 PHY（请检查 MDIO 与复位脚）\n");
		return -ENODEV;
	}

	/* 2. 分配一致性 DMA 描述符环并预先填满 RX 空缓冲区 */
	ret = gmac1_rings_alloc(priv);
	if (ret)
		goto err_phy_disconnect;

	/* 3. 软件复位并写入 MAC/MTL/DMA 寄存器 */
	ret = gmac1_hw_start(priv);
	if (ret)
		goto err_free_rings;

	/* 4. 申请真实 GIC 硬中断（在开硬件中断之前注册，防漏响应） */
	ret = request_irq(priv->irq, gmac1_isr, IRQF_SHARED, ndev->name, ndev);
	if (ret) {
		netdev_err(ndev, "申请中断 irq=%d 失败: %d\n", priv->irq, ret);
		goto err_hw_stop;
	}

	/* 5. 使能 NAPI、打开 DMA 通道中断、允许协议栈发包 */
	napi_enable(&priv->napi);

	spin_lock_irqsave(&priv->hw_lock, flags);
	gmac1_irq_enable_locked(priv);
	spin_unlock_irqrestore(&priv->hw_lock, flags);

	netif_start_queue(ndev);

	/* 6. 启动 PHY 轮询状态机，协商通后 phylib 会自动调用 netif_carrier_on() */
	phy_start(priv->phydev);

	return 0;

err_hw_stop:
	gmac1_hw_stop(priv);
err_free_rings:
	gmac1_rings_free(priv);
err_phy_disconnect:
	phy_disconnect(priv->phydev);
	priv->phydev = NULL;
	return ret;
}

/* gmac1_stop() —— 对应 `ip link set <ifname> down`，与 open 严格逆序关闭 */
static int gmac1_stop(struct net_device *ndev)
{
	struct gmac1_priv *priv = netdev_priv(ndev);
	unsigned long flags;

	/* 1. 停止协议栈继续发包 */
	netif_stop_queue(ndev);

	/* 2. 停止并断开 PHY 状态机 */
	if (priv->phydev) {
		phy_stop(priv->phydev);
		phy_disconnect(priv->phydev);
		priv->phydev = NULL;
	}

	/* 3. 先关硬件 DMA 中断，再等待正在跑的 NAPI 与硬中断彻底结束 */
	spin_lock_irqsave(&priv->hw_lock, flags);
	gmac1_irq_disable_locked(priv);
	spin_unlock_irqrestore(&priv->hw_lock, flags);

	napi_disable(&priv->napi);
	free_irq(priv->irq, ndev);

	/* 4. 停止硬件 DMA 与 MAC 引擎 */
	gmac1_hw_stop(priv);

	/* 5. 安全释放所有 DMA 描述符环及残留的 TX/RX skb */
	gmac1_rings_free(priv);

	return 0;
}

/*
 * gmac1_start_xmit() —— 真实硬件发包核心（把 sk_buff 填进 TX DMA 描述符环并敲门铃）
 *
 * 与虚拟网卡 vnet_start_xmit() 最大的区别就在这里：
 *   vnet 是把 skb 指针塞进软件链表；
 *   gmac1 是把 skb->data 映射成物理地址写入 TX 描述符，置 OWN=1，然后写硬件门铃寄存器！
 */
static netdev_tx_t gmac1_start_xmit(struct sk_buff *skb,
				    struct net_device *ndev)
{
	struct gmac1_priv *priv = netdev_priv(ndev);
	struct gmac1_pcpu_stats *s = this_cpu_ptr(priv->pstats);
	unsigned int idx, next_idx;
	struct gmac1_desc *desc;
	struct gmac1_buf *buf;
	dma_addr_t dma, tail_dma;

	/*
	 * 教学简化：本驱动每帧只占 1 个 TX 描述符，如果协议栈传进来一个分片非线性 skb
	 * （skb_is_nonlinear），用 skb_linearize() 合并到一块连续内存里。
	 * （真实生产驱动 stmmac 会拆成多个描述符做 Scatter-Gather 零拷贝发送）
	 */
	if (skb_linearize(skb)) {
		u64_stats_update_begin(&s->syncp);
		s->tx_dropped++;
		u64_stats_update_end(&s->syncp);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	/* 若 TX 环空间不足，暂停队列并返回 NETDEV_TX_BUSY 让内核稍后重试 */
	if (unlikely(gmac1_tx_free_slots(priv) < GMAC1_TX_STOP_THRESH)) {
		netif_stop_queue(ndev);
		return NETDEV_TX_BUSY;
	}

	/*
	 * 流式 DMA 映射（DMA_TO_DEVICE）：
	 *   把 CPU Cache 里刚写好的以太网帧数据刷（clean/flush）回 DDR 内存，
	 *   并返回 DMA 控制器可见的物理总线地址。
	 */
	dma = dma_map_single(priv->dev, skb->data, skb->len, DMA_TO_DEVICE);
	if (unlikely(dma_mapping_error(priv->dev, dma))) {
		u64_stats_update_begin(&s->syncp);
		s->tx_dropped++;
		u64_stats_update_end(&s->syncp);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	idx  = gmac1_ring_idx(priv->tx_head, priv->ring_size);
	desc = &priv->tx_ring[idx];
	buf  = &priv->tx_bufs[idx];

	/* 在软件侧记住该 skb 与 DMA 地址，留给 gmac1_tx_clean() 回收时释放 */
	buf->skb = skb;
	buf->dma = dma;
	buf->len = skb->len;

	/* 填写 16 字节 TX 硬件描述符（Read Format） */
	desc->des0 = cpu_to_le32(lower_32_bits(dma));
	desc->des1 = cpu_to_le32(upper_32_bits(dma));
	/* des2: 缓冲区长度 + IOC(bit31=1，要求硬件发完这一帧后拉起 TI 中断通知回收) */
	desc->des2 = cpu_to_le32((skb->len & TDES2_BUF1_LEN_MASK) | TDES2_IOC);

	/*
	 * 【关键内存屏障 dma_wmb()】：
	 *   确保 des0/des1/des2 和 DDR 中的帧内容都先就绪，最后才把 TDES3_OWN 置 1！
	 */
	dma_wmb();
	/* des3: 整包长度 + FD(首描述符) + LD(尾描述符) + OWN(交权给 DMA) */
	desc->des3 = cpu_to_le32((skb->len & TDES3_PKT_LEN_MASK) |
				 TDES3_FD | TDES3_LD | TDES3_OWN);

	/* 推进软件生产者指针 */
	WRITE_ONCE(priv->tx_head, priv->tx_head + 1);

	/*
	 * 敲响 TX 尾指针门铃寄存器（DMA_CH0_TX_END_ADDR）：
	 *   向硬件写入「新尾指针地址」，DMA 若处于休眠等待态就会立刻醒来抓取并发送此帧！
	 */
	next_idx = gmac1_ring_idx(priv->tx_head, priv->ring_size);
	tail_dma = gmac1_desc_dma(priv->tx_ring_dma, next_idx);
	gmac1_write(priv, DMA_CH0_TX_END_ADDR, lower_32_bits(tail_dma));

	/* 若剩余空槽位已低于停止水位，立刻叫停内核发包队列，等 NAPI tx_clean 唤醒 */
	if (unlikely(gmac1_tx_free_slots(priv) < GMAC1_TX_STOP_THRESH)) {
		netif_stop_queue(ndev);
		smp_mb();
		if (gmac1_tx_free_slots(priv) >= GMAC1_TX_WAKE_THRESH)
			netif_wake_queue(ndev);
	}

	return NETDEV_TX_OK;
}

/* 汇总每 CPU 64 位统计（供 `ip -s link` 与 `/proc/net/dev` 读取） */
static void gmac1_get_stats64(struct net_device *ndev,
			      struct rtnl_link_stats64 *stats)
{
	struct gmac1_priv *priv = netdev_priv(ndev);
	int cpu;

	for_each_possible_cpu(cpu) {
		const struct gmac1_pcpu_stats *s = per_cpu_ptr(priv->pstats, cpu);
		u64 tx_p, tx_b, tx_e, tx_d, rx_p, rx_b, rx_e, rx_d;
		unsigned int start;

		do {
			start = u64_stats_fetch_begin_irq(&s->syncp);
			tx_p = s->tx_packets;
			tx_b = s->tx_bytes;
			tx_e = s->tx_errors;
			tx_d = s->tx_dropped;
			rx_p = s->rx_packets;
			rx_b = s->rx_bytes;
			rx_e = s->rx_errors;
			rx_d = s->rx_dropped;
		} while (u64_stats_fetch_retry_irq(&s->syncp, start));

		stats->tx_packets += tx_p;
		stats->tx_bytes   += tx_b;
		stats->tx_errors  += tx_e;
		stats->tx_dropped += tx_d;
		stats->rx_packets += rx_p;
		stats->rx_bytes   += rx_b;
		stats->rx_errors  += rx_e;
		stats->rx_dropped += rx_d;
	}
}

/*
 * gmac1_set_rx_mode() —— 响应混杂模式（如运行 tcpdump）与多播开关
 * 直接写入硬件 GMAC_PACKET_FILTER 寄存器。
 */
static void gmac1_set_rx_mode(struct net_device *ndev)
{
	struct gmac1_priv *priv = netdev_priv(ndev);
	u32 filter = 0;

	if (ndev->flags & IFF_PROMISC)
		filter |= GMAC_PF_PR;
	else if ((ndev->flags & IFF_ALLMULTI) || !netdev_mc_empty(ndev))
		filter |= GMAC_PF_PM; /* 教学简化：有任意多播订阅时放行多播（不做硬件哈希表） */

	gmac1_write(priv, GMAC_PACKET_FILTER, filter);
}

/* 修改 MAC 地址时，除了更新软件 ndev->dev_addr，还要同步写回硬件 MAC 过滤器寄存器 */
static int gmac1_set_mac_address(struct net_device *ndev, void *addr)
{
	struct gmac1_priv *priv = netdev_priv(ndev);
	int ret;

	ret = eth_mac_addr(ndev, addr);
	if (ret)
		return ret;

	gmac1_write_mac_addr(priv, ndev->dev_addr);
	return 0;
}

/*
 * gmac1_eth_ioctl() —— Linux 5.15+ 标准以太网 ioctl 入口
 * 把用户态的 SIOCGMIIPHY / SIOCGMIIREG / SIOCSMIIREG 直接转发给 phylib，
 * 这样用户态工具（mii-tool / 我们的 gmac1_cli）就能直接读写 RTL8211F PHY 寄存器！
 */
static int gmac1_eth_ioctl(struct net_device *ndev, struct ifreq *ifr, int cmd)
{
	if (!netif_running(ndev) || !ndev->phydev)
		return -EINVAL;

	return phy_mii_ioctl(ndev->phydev, ifr, cmd);
}

/*
 * gmac1_tx_timeout() —— 内核 TX 看门狗回调
 * 当队列被 netif_stop_queue() 停住超过 watchdog_timeo（默认 5 秒）仍未唤醒时触发。
 * 真实生产驱动通常会在这里调度一个 workqueue 做整卡硬件复位重建；
 * 教学版打印关键寄存器现场（当前 DMA 描述符与中断状态）并尝试唤醒队列。
 */
static void gmac1_tx_timeout(struct net_device *ndev, unsigned int txqueue)
{
	struct gmac1_priv *priv = netdev_priv(ndev);

	atomic64_inc(&priv->tx_timeouts);
	netdev_warn(ndev,
		    "TX 队列 %u 超时！head=%u tail=%u dma_status=0x%08x cur_tx=0x%08x\n",
		    txqueue, priv->tx_head, priv->tx_tail,
		    gmac1_read(priv, DMA_CH0_STATUS),
		    gmac1_read(priv, DMA_CH0_CUR_TX_DESC));

	napi_schedule(&priv->napi);
}

static const struct net_device_ops gmac1_netdev_ops = {
	.ndo_open            = gmac1_open,
	.ndo_stop            = gmac1_stop,
	.ndo_start_xmit      = gmac1_start_xmit,
	.ndo_get_stats64     = gmac1_get_stats64,
	.ndo_set_rx_mode     = gmac1_set_rx_mode,
	.ndo_set_mac_address = gmac1_set_mac_address,
	.ndo_validate_addr   = eth_validate_addr,
	.ndo_eth_ioctl       = gmac1_eth_ioctl,
	.ndo_tx_timeout      = gmac1_tx_timeout,
};

/*
 * ============================================================================
 * 7. ethtool_ops（标准硬件诊断接口：ethtool -i / -g / -S / 速率双工）
 * ============================================================================
 */

static const char gmac1_ethtool_stat_names[][ETH_GSTRING_LEN] = {
	"irq_count",
	"napi_polls",
	"tx_cleaned",
	"rx_refill_fail",
	"tx_timeouts",
	"tx_ring_used",
};

static void gmac1_get_drvinfo(struct net_device *ndev,
			      struct ethtool_drvinfo *info)
{
	struct gmac1_priv *priv = netdev_priv(ndev);

	strscpy(info->driver, DRV_NAME, sizeof(info->driver));
	strscpy(info->version, DRV_VERSION, sizeof(info->version));
	strscpy(info->bus_info, dev_name(priv->dev), sizeof(info->bus_info));
}

/* 对应 `ethtool -g ethX`：汇报当前与最大 TX/RX 描述符环容量 */
static void gmac1_get_ringparam(struct net_device *ndev,
				struct ethtool_ringparam *ring,
				struct kernel_ethtool_ringparam *kernel_ring,
				struct netlink_ext_ack *extack)
{
	struct gmac1_priv *priv = netdev_priv(ndev);

	ring->rx_max_pending = GMAC1_MAX_RING_SIZE;
	ring->tx_max_pending = GMAC1_MAX_RING_SIZE;
	ring->rx_pending     = priv->ring_size;
	ring->tx_pending     = priv->ring_size;
}

static int gmac1_get_sset_count(struct net_device *ndev, int sset)
{
	if (sset == ETH_SS_STATS)
		return ARRAY_SIZE(gmac1_ethtool_stat_names);
	return -EOPNOTSUPP;
}

static void gmac1_get_strings(struct net_device *ndev, u32 sset, u8 *data)
{
	if (sset == ETH_SS_STATS)
		memcpy(data, gmac1_ethtool_stat_names,
		       sizeof(gmac1_ethtool_stat_names));
}

static void gmac1_get_ethtool_stats(struct net_device *ndev,
				    struct ethtool_stats *estats, u64 *data)
{
	struct gmac1_priv *priv = netdev_priv(ndev);

	data[0] = atomic64_read(&priv->irq_count);
	data[1] = atomic64_read(&priv->napi_polls);
	data[2] = atomic64_read(&priv->tx_cleaned);
	data[3] = atomic64_read(&priv->rx_refill_fail);
	data[4] = atomic64_read(&priv->tx_timeouts);
	data[5] = READ_ONCE(priv->tx_head) - READ_ONCE(priv->tx_tail);
}

static const struct ethtool_ops gmac1_ethtool_ops = {
	.get_drvinfo        = gmac1_get_drvinfo,
	.get_link           = ethtool_op_get_link,
	/* 直接复用内核 phylib 现成实现：一行代码即可支持 `ethtool ethX` 查/改速率与双工！ */
	.get_link_ksettings = phy_ethtool_get_link_ksettings,
	.set_link_ksettings = phy_ethtool_set_link_ksettings,
	.get_ringparam      = gmac1_get_ringparam,
	.get_sset_count     = gmac1_get_sset_count,
	.get_strings        = gmac1_get_strings,
	.get_ethtool_stats  = gmac1_get_ethtool_stats,
};

/*
 * ============================================================================
 * 8. platform_driver（真实 SoC 外设的标准 probe / remove 资源装配）
 * ============================================================================
 */

static int gmac1_enable_clocks(struct gmac1_priv *priv)
{
	int ret;

	/*
	 * 从设备树 clock-names 获取 MAC 核心时钟与总线时钟：
	 *   rk356x.dtsi 中定义了 stmmaceth / aclk_mac / pclk_mac 等。
	 *   使用 devm_clk_get_optional()，便于在不同板级节点上保持兼容。
	 */
	priv->clk_mac = devm_clk_get_optional(priv->dev, "stmmaceth");
	if (IS_ERR(priv->clk_mac))
		return PTR_ERR(priv->clk_mac);

	priv->clk_aclk = devm_clk_get_optional(priv->dev, "aclk_mac");
	if (IS_ERR(priv->clk_aclk))
		return PTR_ERR(priv->clk_aclk);

	priv->clk_pclk = devm_clk_get_optional(priv->dev, "pclk_mac");
	if (IS_ERR(priv->clk_pclk))
		return PTR_ERR(priv->clk_pclk);

	ret = clk_prepare_enable(priv->clk_mac);
	if (ret)
		return ret;

	ret = clk_prepare_enable(priv->clk_aclk);
	if (ret)
		goto err_mac;

	ret = clk_prepare_enable(priv->clk_pclk);
	if (ret)
		goto err_aclk;

	return 0;

err_aclk:
	clk_disable_unprepare(priv->clk_aclk);
err_mac:
	clk_disable_unprepare(priv->clk_mac);
	return ret;
}

static void gmac1_disable_clocks(struct gmac1_priv *priv)
{
	clk_disable_unprepare(priv->clk_pclk);
	clk_disable_unprepare(priv->clk_aclk);
	clk_disable_unprepare(priv->clk_mac);
}

static int gmac1_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct net_device *ndev;
	struct gmac1_priv *priv;
	u32 ring_sz = GMAC1_DEFAULT_RING_SIZE;
	int ret;

	/*
	 * 1. 配置 DMA 寻址位宽：
	 *    DWMAC 4.20a 描述符支持 64 位物理地址（des0/des1 + BASE_ADDR_HI），
	 *    先尝试 64 位掩码，若平台总线不支持则自动降级到 32 位。
	 */
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (ret) {
		ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
		if (ret) {
			dev_err(dev, "设置 DMA 寻址掩码失败: %d\n", ret);
			return ret;
		}
	}

	/* 2. 分配标准以太网 net_device（含私有数据 gmac1_priv） */
	ndev = alloc_etherdev(sizeof(*priv));
	if (!ndev)
		return -ENOMEM;

	SET_NETDEV_DEV(ndev, dev);
	platform_set_drvdata(pdev, ndev);

	priv = netdev_priv(ndev);
	priv->ndev = ndev;
	priv->dev  = dev;
	spin_lock_init(&priv->hw_lock);

	/* 3. 读取设备树可选环大小属性（必须是 2 的幂） */
	if (of_property_read_u32(np, "work,ring-size", &ring_sz) == 0) {
		if (!is_power_of_2(ring_sz) ||
		    ring_sz < GMAC1_MIN_RING_SIZE ||
		    ring_sz > GMAC1_MAX_RING_SIZE) {
			dev_warn(dev, "work,ring-size=%u 非法，回退默认 %u\n",
				 ring_sz, GMAC1_DEFAULT_RING_SIZE);
			ring_sz = GMAC1_DEFAULT_RING_SIZE;
		}
	}
	priv->ring_size = ring_sz;

	/* 4. 映射寄存器空间（reg = <0x0 0xfe010000 0x0 0x10000>） */
	priv->ioaddr = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->ioaddr)) {
		ret = PTR_ERR(priv->ioaddr);
		goto err_free_netdev;
	}

	/* 5. 获取 GIC 主中断号（interrupt-names = "macirq"） */
	priv->irq = platform_get_irq_byname(pdev, "macirq");
	if (priv->irq < 0) {
		ret = priv->irq;
		goto err_free_netdev;
	}

	/* 6. 解析 MAC <-> PHY 接口模式（phy-mode = "rgmii"） */
	ret = of_get_phy_mode(np, &priv->phy_mode);
	if (ret) {
		dev_warn(dev, "设备树未指定 phy-mode，默认使用 RGMII\n");
		priv->phy_mode = PHY_INTERFACE_MODE_RGMII;
	}

	/* 7. 获取并使能时钟 */
	ret = gmac1_enable_clocks(priv);
	if (ret) {
		dev_err(dev, "使能 GMAC 时钟失败: %d\n", ret);
		goto err_free_netdev;
	}

	/* 8. 获取并释放 MAC 控制器硬件复位线（resets = <&cru SRST_A_GMAC1>） */
	priv->rst = devm_reset_control_get_optional_exclusive(dev, "stmmaceth");
	if (IS_ERR(priv->rst)) {
		ret = PTR_ERR(priv->rst);
		goto err_disable_clks;
	}
	if (priv->rst) {
		reset_control_assert(priv->rst);
		udelay(10);
		reset_control_deassert(priv->rst);
	}

	/* 9. 获取并脉冲复位外部 RTL8211F PHY（snps,reset-gpio = <&gpio0 RK_PC7 ...>） */
	priv->phy_reset_gpio = devm_gpiod_get_optional(dev, "snps,reset",
						       GPIOD_OUT_LOW);
	if (IS_ERR(priv->phy_reset_gpio)) {
		ret = PTR_ERR(priv->phy_reset_gpio);
		goto err_disable_clks;
	}
	gmac1_reset_phy(priv);

	/* 10. 读取本机 MAC 地址（优先设备树 local-mac-address，没有则随机生成） */
	ret = of_get_ethdev_address(np, ndev);
	if (ret)
		eth_hw_addr_random(ndev);

	/* 11. 分配 Per-CPU 统计内存 */
	priv->pstats = netdev_alloc_pcpu_stats(struct gmac1_pcpu_stats);
	if (!priv->pstats) {
		ret = -ENOMEM;
		goto err_disable_clks;
	}

	/* 12. 装配 net_device 操作表、看门狗超时、MTU 范围及 NAPI */
	ndev->netdev_ops     = &gmac1_netdev_ops;
	ndev->ethtool_ops    = &gmac1_ethtool_ops;
	ndev->watchdog_timeo = 5 * HZ;
	ndev->min_mtu        = ETH_MIN_MTU;
	ndev->max_mtu        = ETH_DATA_LEN; /* 教学版固定单缓冲 1500B 标准以太网帧 */

	netif_napi_add(ndev, &priv->napi, gmac1_napi_poll);

	/* 13. 注册 MDIO 总线并扫描设备树子节点中的外部 PHY（phy@0） */
	ret = gmac1_mdio_register(priv);
	if (ret)
		goto err_del_napi;

	/* 14. 一切硬件与软件结构准备妥当，最后一步向内核注册网卡 */
	ret = register_netdev(ndev);
	if (ret) {
		dev_err(dev, "register_netdev 失败: %d\n", ret);
		goto err_unreg_mdio;
	}

	dev_info(dev,
		 "RK3566 GMAC1 教学驱动已就绪: %s (MAC=%pM irq=%d phy=%s ring=%u)\n",
		 ndev->name, ndev->dev_addr, priv->irq,
		 phy_modes(priv->phy_mode), priv->ring_size);
	return 0;

err_unreg_mdio:
	mdiobus_unregister(priv->mii_bus);
err_del_napi:
	netif_napi_del(&priv->napi);
	free_percpu(priv->pstats);
err_disable_clks:
	gmac1_disable_clocks(priv);
err_free_netdev:
	free_netdev(ndev);
	return ret;
}

static int gmac1_remove(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);
	struct gmac1_priv *priv = netdev_priv(ndev);

	/* 严格按 probe 的逆序释放资源 */
	unregister_netdev(ndev);
	mdiobus_unregister(priv->mii_bus);
	netif_napi_del(&priv->napi);
	free_percpu(priv->pstats);
	gmac1_disable_clocks(priv);
	free_netdev(ndev);

	return 0;
}

/*
 * 设备树匹配表：
 *   故意使用独立的教学 compatible（"work,rk3566-gmac1"），
 *   避免误与内核内置的原厂驱动 "rockchip,rk3568-gmac" 冲突。
 */
static const struct of_device_id gmac1_of_match[] = {
	{ .compatible = "work,rk3566-gmac1" },
	{ /* 哨兵项 */ }
};
MODULE_DEVICE_TABLE(of, gmac1_of_match);

static struct platform_driver gmac1_platform_driver = {
	.probe  = gmac1_probe,
	.remove = gmac1_remove,
	.driver = {
		.name           = DRV_NAME,
		.of_match_table = gmac1_of_match,
	},
};

module_platform_driver(gmac1_platform_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("fxy");
MODULE_DESCRIPTION("TaiShanPai RK3566 GMAC1 (DWMAC 4.20a) educational Ethernet driver");
MODULE_VERSION(DRV_VERSION);
