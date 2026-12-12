/* SPDX-License-Identifier: GPL-2.0 */
/*
 * gmac1_regs.h —— 泰山派 RK3566 板载 GMAC1（Synopsys DWMAC 4.20a）寄存器与描述符定义
 *
 * 本头文件的所有寄存器偏移与位域定义，均直接对照泰山派 SDK 内核原厂驱动：
 *   /build/sdk/kernel/drivers/net/ethernet/stmicro/stmmac/
 *     - dwmac4.h        （MAC 层与 MTL FIFO 寄存器）
 *     - dwmac4_dma.h    （DMA 通道控制、描述符环基址/尾指针与中断寄存器）
 *     - dwmac4_descs.h  （16 字节 TX/RX 硬件 DMA 描述符位定义）
 *     - stmmac_mdio.c   （MDIO 读写外部 PHY 寄存器时序位）
 *
 * 【学习要点：真实千兆以太网控制器在硬件上分为三层】
 *   1. MAC 层（0x0000 ~ 0x03FF）：负责以太网帧头/CRC、速率双工配置、MAC 地址过滤、MDIO 总线
 *   2. MTL 层（0x0D00 ~ 0x0DFF）：MAC 与 DMA 之间的内部收发 FIFO 队列（Store-and-Forward）
 *   3. DMA 层（0x1000 ~ 0x11FF）：负责直接读写 DDR 内存里的描述符环与 sk_buff 数据缓冲区
 */

#ifndef __GMAC1_REGS_H__
#define __GMAC1_REGS_H__

#include <linux/bits.h>
#include <linux/types.h>

/* ============================================================================
 * 1. MAC 层寄存器（相对寄存器基址 0xfe010000 的字节偏移）
 * ============================================================================ */

/* MAC 主配置寄存器：控制收发总开关、速率、双工模式、自动剥离填充/CRC */
#define GMAC_CONFIG			0x0000
#define GMAC_CONFIG_RE			BIT(0)	/* Receiver Enable：接收使能 */
#define GMAC_CONFIG_TE			BIT(1)	/* Transmitter Enable：发送使能 */
#define GMAC_CONFIG_DM			BIT(13)	/* Duplex Mode：1=全双工，0=半双工 */
#define GMAC_CONFIG_FES			BIT(14)	/* Speed：与 PS 配合决定 10/100/1000M */
#define GMAC_CONFIG_PS			BIT(15)	/* Port Select：0=GMII(1000M)，1=MII(10/100M) */
#define GMAC_CONFIG_JE			BIT(16)	/* Jumbo Packet Enable：允许巨型帧 */
#define GMAC_CONFIG_ACS			BIT(20)	/* Auto Pad/CRC Stripping：收包自动剥离 4B FCS */

/* 速率组合宏（PS + FES 两位共同编码）：
 *   1000 Mbps : PS=0, FES=0
 *    100 Mbps : PS=1, FES=1
 *     10 Mbps : PS=1, FES=0
 */
#define GMAC_CONFIG_SPEED_MASK		(GMAC_CONFIG_PS | GMAC_CONFIG_FES)
#define GMAC_CONFIG_SPEED_1000		0
#define GMAC_CONFIG_SPEED_100		(GMAC_CONFIG_PS | GMAC_CONFIG_FES)
#define GMAC_CONFIG_SPEED_10		GMAC_CONFIG_PS

/* 数据包过滤寄存器（对应 ndo_set_rx_mode：混杂模式 / 多播全收） */
#define GMAC_PACKET_FILTER		0x0008
#define GMAC_PF_PR			BIT(0)	/* Promiscuous Mode：混杂模式（tcpdump 常用） */
#define GMAC_PF_PM			BIT(4)	/* Pass All Multicast：放行所有多播帧 */
#define GMAC_PF_RA			BIT(31)	/* Receive All：接收所有帧 */

/* MDIO（Clause 22）管理接口寄存器：MAC 通过这两根线（MDC/MDIO）读写外挂 PHY（RTL8211F） */
#define GMAC_MDIO_ADDR			0x0200
#define GMAC_MDIO_DATA			0x0204

/* GMAC_MDIO_ADDR 位定义 */
#define GMAC_MDIO_GB			BIT(0)		/* GMII Busy：写 1 发起传输，硬件完成后自动清 0 */
#define GMAC_MDIO_GOC_SHIFT		2		/* 操作码位置（bit[3:2]） */
#define GMAC_MDIO_GOC_WRITE		(1U << 2)	/* 01 = 写 PHY 寄存器 */
#define GMAC_MDIO_GOC_READ		(3U << 2)	/* 11 = 读 PHY 寄存器 */
#define GMAC_MDIO_CR_SHIFT		8		/* CSR 时钟分频系数（bit[11:8]） */
#define GMAC_MDIO_CR_150_250M		(4U << 8)	/* CSR 150~250MHz 分频（保证 MDC <= 2.5MHz） */
#define GMAC_MDIO_RDA_SHIFT		16		/* PHY 内部寄存器地址（0~31，bit[20:16]） */
#define GMAC_MDIO_RDA_MASK		GENMASK(20, 16)
#define GMAC_MDIO_PA_SHIFT		21		/* PHY 芯片地址（0~31，bit[25:21]） */
#define GMAC_MDIO_PA_MASK		GENMASK(25, 21)

#define GMAC_MDIO_DATA_MASK		GENMASK(15, 0)	/* PHY 寄存器都是 16 位宽 */

/* 本机 MAC 地址寄存器 0（高 16 位 + 低 32 位 = 6 字节 MAC） */
#define GMAC_ADDR0_HIGH			0x0300
#define GMAC_ADDR0_LOW			0x0304
#define GMAC_ADDR_AE			BIT(31)		/* Address Enable：高寄存器最高位使能过滤 */

/* ============================================================================
 * 2. MTL 层寄存器（MAC Transaction Layer，队列 0 内部收发 FIFO 配置）
 * ============================================================================ */

#define MTL_CHAN0_TX_OP_MODE		0x0d00
#define MTL_CHAN0_RX_OP_MODE		0x0d30

#define MTL_OP_MODE_TSF			BIT(1)	/* TX Store-and-Forward：整帧入 FIFO 再发，防欠载 */
#define MTL_OP_MODE_TXQEN		BIT(3)	/* TX Queue Enable：启用发送队列 0（通用模式） */
#define MTL_OP_MODE_RSF			BIT(5)	/* RX Store-and-Forward：校验整帧完整再交 DMA */

/* ============================================================================
 * 3. DMA 层寄存器（本教学驱动只启用 Channel 0 单队列，基址 0x1100）
 * ============================================================================ */

/* DMA 全局模式寄存器 */
#define DMA_BUS_MODE			0x1000
#define DMA_BUS_MODE_SFT_RESET		BIT(0)	/* Software Reset：写 1 复位整个 MAC+DMA，复位完自动清 0 */

/* DMA 通道 0 寄存器 */
#define DMA_CH0_CONTROL			0x1100
#define DMA_CH0_TX_CONTROL		0x1104	/* bit0=ST 启动 TX DMA */
#define DMA_CH0_RX_CONTROL		0x1108	/* bit0=SR 启动 RX DMA，bit[14:1]=RBSZ 接收缓冲区大小 */
#define DMA_CH0_TX_BASE_ADDR_HI		0x1110	/* TX 描述符环物理基址高 32 位（64 位 ARM64 必填） */
#define DMA_CH0_TX_BASE_ADDR		0x1114	/* TX 描述符环物理基址低 32 位 */
#define DMA_CH0_RX_BASE_ADDR_HI		0x1118	/* RX 描述符环物理基址高 32 位 */
#define DMA_CH0_RX_BASE_ADDR		0x111c	/* RX 描述符环物理基址低 32 位 */
#define DMA_CH0_TX_END_ADDR		0x1120	/* TX 尾指针门铃寄存器：驱动更新后唤醒 TX DMA 取包 */
#define DMA_CH0_RX_END_ADDR		0x1128	/* RX 尾指针门铃寄存器：驱动补包后通知 RX DMA 有空位 */
#define DMA_CH0_TX_RING_LEN		0x112c	/* TX 环长度（硬件规定写入：描述符个数 - 1） */
#define DMA_CH0_RX_RING_LEN		0x1130	/* RX 环长度（硬件规定写入：描述符个数 - 1） */
#define DMA_CH0_INTR_ENA		0x1134	/* DMA 通道 0 中断使能寄存器（NAPI 开关中断就操作它！） */
#define DMA_CH0_CUR_TX_DESC		0x1144	/* 只读：硬件当前正在处理的 TX 描述符物理地址 */
#define DMA_CH0_CUR_RX_DESC		0x114c	/* 只读：硬件当前正在处理的 RX 描述符物理地址 */
#define DMA_CH0_STATUS			0x1160	/* DMA 中断状态寄存器（Write-1-to-Clear，写 1 清中断） */

/* DMA_CH0_TX_CONTROL / RX_CONTROL 位 */
#define DMA_TX_CTRL_ST			BIT(0)	/* Start/Stop Transmission */
#define DMA_TX_CTRL_OSP			BIT(4)	/* Operate on Second Packet：允许预取下一帧 */
#define DMA_RX_CTRL_SR			BIT(0)	/* Start/Stop Receive */
#define DMA_RX_CTRL_RBSZ_SHIFT		1	/* Receive Buffer Size（bit[14:1]，4 字节对齐） */
#define DMA_RX_CTRL_RBSZ_MASK		GENMASK(14, 1)

/* DMA_CH0_INTR_ENA 位（DWMAC 4.10a/4.20a 布局） */
#define DMA_IE_TIE			BIT(0)	/* Transmit Interrupt Enable：发完中断 */
#define DMA_IE_RIE			BIT(6)	/* Receive Interrupt Enable：收到包中断 */
#define DMA_IE_FBE			BIT(12)	/* Fatal Bus Error Enable：DMA 总线致命错误中断 */
#define DMA_IE_AIE			BIT(14)	/* Abnormal Interrupt Summary Enable */
#define DMA_IE_NIE			BIT(15)	/* Normal Interrupt Summary Enable */

/* 驱动默认开启的 DMA 中断集合（TX 完成 + RX 到达 + 严重总线错误） */
#define DMA_CH0_INTR_DEFAULT_MASK	(DMA_IE_NIE | DMA_IE_AIE | \
					 DMA_IE_RIE | DMA_IE_TIE | DMA_IE_FBE)

/* DMA_CH0_STATUS 位（写 1 清除对应中断挂起位） */
#define DMA_ST_TI			BIT(0)	/* Transmit Interrupt：有帧发送完成 */
#define DMA_ST_TPS			BIT(1)	/* Transmit Process Stopped */
#define DMA_ST_TBU			BIT(2)	/* Transmit Buffer Unavailable */
#define DMA_ST_RI			BIT(6)	/* Receive Interrupt：有帧接收完成 */
#define DMA_ST_RBU			BIT(7)	/* Receive Buffer Unavailable（RX 环满了） */
#define DMA_ST_RPS			BIT(8)	/* Receive Process Stopped */
#define DMA_ST_FBE			BIT(12)	/* Fatal Bus Error */
#define DMA_ST_AIS			BIT(14)	/* Abnormal Interrupt Summary */
#define DMA_ST_NIS			BIT(15)	/* Normal Interrupt Summary */

#define DMA_ST_CLEAR_ALL		(DMA_ST_NIS | DMA_ST_AIS | DMA_ST_FBE | \
					 DMA_ST_RPS | DMA_ST_RBU | DMA_ST_RI | \
					 DMA_ST_TBU | DMA_ST_TPS | DMA_ST_TI)

/* ============================================================================
 * 4. 硬件 DMA 描述符（Normal Descriptor，固定 16 字节，小端序）
 * ============================================================================
 *
 * 【为什么叫「描述符（Descriptor）」？】
 *   DMA 控制器不认识 Linux 的 struct sk_buff！它只认一块连续的物理内存数组，
 *   数组里每个元素就是下面这 16 字节的「快递单」：
 *     - 发包前（Read Format）：驱动把 skb->data 的物理地址和长度填进单子，
 *       最后把最高位 OWN（bit31）置 1 交给 DMA；DMA 搬完数据后把 OWN 清 0。
 *     - 收包前（Read Format）：驱动把预分配的空 skb->data 物理地址填进单子，
 *       把 OWN 置 1 交给 DMA；DMA 收到网线帧写入内存后，把实际帧长和状态回写进
 *       des3 并把 OWN 清 0（Write-Back Format），驱动就知道“这个单子有新包了”！
 */
struct gmac1_desc {
	__le32 des0;	/* 读格式：Buffer1 物理地址低 32 位 */
	__le32 des1;	/* 读格式：Buffer1 物理地址高 32 位 */
	__le32 des2;	/* TX 读格式：Buffer1 长度 [13:0] + IOC 中断使能 bit31 */
	__le32 des3;	/* 控制/状态字：OWN=bit31、FD=bit29、LD=bit28、帧长/错误位 */
} __aligned(16);

/* --- TX 描述符位（Read Format：CPU 写给硬件） --- */
#define TDES2_BUF1_LEN_MASK		GENMASK(13, 0)	/* 本描述符数据长度 */
#define TDES2_IOC			BIT(31)		/* Interrupt on Completion：发完拉中断 */

#define TDES3_PKT_LEN_MASK		GENMASK(14, 0)	/* 整包总长度（单描述符等于 BUF1 长度） */
#define TDES3_LD			BIT(28)		/* Last Descriptor：这是整帧最后一个描述符 */
#define TDES3_FD			BIT(29)		/* First Descriptor：这是整帧第一个描述符 */
#define TDES3_OWN			BIT(31)		/* 1=归 DMA 硬件所有，0=归 CPU 驱动所有 */

/* --- TX 描述符位（Write-Back Format：硬件发完回写给 CPU） --- */
#define TDES3_ES			BIT(15)		/* Error Summary：发送出错汇总位 */

/* --- RX 描述符位（Read Format：CPU 填好空缓冲交给硬件） --- */
#define RDES3_BUF1V			BIT(24)		/* Buffer 1 Address Valid：标记 des0/des1 有效 */
#define RDES3_IOC			BIT(30)		/* Interrupt on Completion：收完拉中断 */
#define RDES3_OWN			BIT(31)		/* 1=空缓冲已交给 DMA，0=DMA 已填好新包交回 CPU */

/* --- RX 描述符位（Write-Back Format：硬件收完回写给 CPU） --- */
#define RDES3_PL_MASK			GENMASK(14, 0)	/* Packet Length：收到的以太网帧字节数 */
#define RDES3_ES			BIT(15)		/* Error Summary：CRC/超长/溢出等错误汇总 */
#define RDES3_LD			BIT(28)		/* Last Descriptor */
#define RDES3_FD			BIT(29)		/* First Descriptor */
#define RDES3_CTXT			BIT(30)		/* Context Descriptor（非数据包） */

#endif /* __GMAC1_REGS_H__ */
