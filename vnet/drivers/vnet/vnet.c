// SPDX-License-Identifier: GPL-2.0
/*
 * vnet.c —— 泰山派 RK3566 教学用纯软件虚拟网卡对驱动（vnet0a <-> vnet0b）
 *
 * ============================================================================
 * 一、先用「字符设备框架」类比理解「网络设备框架」
 * ============================================================================
 *
 * 如果你之前学过 platform + cdev + file_operations（例如 led8 工程），
 * 下面这张对照表可以帮你瞬间建立网络设备驱动的整体脑图：
 *
 *   字符设备 (led8)                        网络设备 (vnet)
 *   -----------------------------------    -----------------------------------
 *   platform_driver + 设备树节点            platform_driver + 设备树节点 (work,vnet)
 *   cdev_init() + cdev_add()               alloc_etherdev() + register_netdev()
 *   dev_set_drvdata() 挂私有数据            netdev_priv(ndev) 取内嵌私有数据
 *   struct file_operations                 struct net_device_ops
 *     .open / .release                       .ndo_open / .ndo_stop
 *     .write (用户写数据给驱动)               .ndo_start_xmit (协议栈发 sk_buff 给驱动)
 *     中断 + 等待队列 + .read                 NAPI: napi_schedule -> poll -> napi_gro_receive
 *   /dev/led8 + open/ioctl                 无 /dev 节点！只有 /sys/class/net/vnet0a
 *                                          用户态用 ip / ping / ethtool / socket ioctl
 *
 * 最关键的两个区别：
 *   1. 网络设备【没有 /dev/xxx 设备节点】，也不提供 read()/write() 系统调用；
 *      用户态通过 socket() + 协议栈（TCP/UDP/ICMP）收发数据，通过 ip / ethtool
 *      或 socket ioctl（SIOC*）管理网卡。
 *   2. 收包不是等用户态来 read()，而是网卡收到数据后通过 NAPI【主动上推】给内核协议栈。
 *
 * ============================================================================
 * 二、本驱动的数据通路（从 ping 发出到收到回复的完整链路）
 * ============================================================================
 *
 * 加载本驱动会成对创建两张背靠背相连的虚拟以太网卡：vnet0a <-> vnet0b。
 * 两张卡通过各自的 priv->peer 指针互相指向对方，就像用一根网线把两块网卡直连：
 *
 *   [发送端 vnet0a]                                [接收端 vnet0b]
 *     1. 协议栈构造 sk_buff（含以太网头+IP+ICMP）
 *     2. 调用 vnet_start_xmit(skb, vnet0a)
 *     3. skb_orphan(skb) 解除发送端 socket 归属
 *     4. skb_queue_tail(&vnet0b->rxq, skb) ──────► 5. 数据包进入 vnet0b 的接收队列
 *     5. napi_schedule(&vnet0b->napi) ───────────► 6. 触发 NET_RX_SOFTIRQ 软中断
 *     6. 返回 NETDEV_TX_OK（发包结束）               7. 内核回调 vnet_poll(napi, budget)
 *                                                  8. skb_dequeue() 取出包
 *                                                  9. eth_type_trans() 剥以太网头、填 protocol
 *                                                 10. napi_gro_receive() 交给内核协议栈
 *                                                 11. 收完后 napi_complete_done() 退出轮询
 *
 * 如果把上面第 4、5 步换成「写硬件 DMA 描述符环 + 敲寄存器启动发送 + 对端触发硬件中断」，
 * 就是一块真实硬件以太网卡（如泰山派上的 RK3566 GMAC / stmmac）的完整骨架。
 *
 * ============================================================================
 * 三、代码阅读顺序建议（初学者从上往下看即可）
 * ============================================================================
 *   1. 数据结构：vnet_pcpu_stats / vnet_priv / vnet_pair / vnet_plat_data
 *   2. NAPI 收包：vnet_poll()
 *   3. 核心操作集 net_device_ops：open / stop / start_xmit / get_stats64 / mtu / mac
 *   4. ethtool_ops：给 ethtool -i / ethtool -S 提供驱动信息与扩展统计
 *   5. 网卡创建与销毁：vnet_setup() / vnet_create_pair() / vnet_destroy_pair()
 *   6. platform 驱动框架：vnet_probe() / vnet_remove() / module_init / module_exit
 */

#include <linux/atomic.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/u64_stats_sync.h>
#include <net/dst.h>

#define DRV_NAME	"vnet"
#define DRV_VERSION	"1.0"

/* 最多支持同时创建 8 对（16 张）虚拟网卡，避免误传过大参数耗尽内存 */
#define VNET_MAX_PAIRS		8

/*
 * 接收队列流控水位（模拟真实网卡的 TX Ring 满/空反压机制）：
 *   - 当对端 rxq 积压达到 HIGH_WATER（1024）个包时：
 *     发送端调用 netif_stop_queue()，通知内核发包队列（qdisc）先暂停发包；
 *   - 当对端 NAPI poll 消费到 LOW_WATER（256）个包以下时：
 *     调用 netif_wake_queue() 唤醒发送端继续发包。
 *
 * 为什么要设「高/低两个水位（迟滞区间）」而不是单一阈值？
 *   如果高、低水位都是 1024，队列在 1023<->1024 之间每收发一个包就会频繁
 *   stop/wake 抖动；拉开到 1024 / 256 就能大幅减少状态切换开销。
 */
#define VNET_RXQ_HIGH_WATER	1024
#define VNET_RXQ_LOW_WATER	256

/*
 * 模块参数：当没有挂载设备树 overlay、直接 insmod vnet.ko 时，
 * 可通过 `insmod vnet.ko pairs=2` 指定创建的网卡对数。
 * 如果设备树节点存在且写了 pairs 属性，则优先以设备树为准。
 */
static unsigned int pairs = 1;
module_param(pairs, uint, 0444);
MODULE_PARM_DESC(pairs, "无设备树节点时创建的虚拟网卡对数（1~8，默认 1）");

/*
 * ============================================================================
 * 1. 数据结构定义
 * ============================================================================
 */

/*
 * 每 CPU 统计计数结构（Per-CPU Statistics）
 *
 * 【为什么不用普通结构体 + spin_lock 来计数？】
 *   网卡收发包在高频路径（每秒几十万包）上执行，如果所有 CPU 核都去抢同一把
 *   自旋锁来执行 packets++，会导致严重的缓存行弹跳（cache line bouncing）。
 *   Linux 网卡驱动的标准做法是：每个 CPU 核维护自己独立的一份计数，写统计时
 *   完全不加锁；当用户执行 `ip -s link` 查总数时，再把所有 CPU 的份加起来。
 *
 * 【u64_stats_sync 是干嘛的？】
 *   在 32 位 CPU 上，读写一个 64 位 u64 整数要分两次 32 位操作，可能读到撕裂值
 *   （高 32 位是新的、低 32 位是旧的）。u64_stats_sync 在 32 位上自动展开为
 *   轻量级顺序锁（seqlock），而在 64 位（如 RK3566 arm64）上自动编译为空操作，
 *   做到零开销且跨 32/64 位架构完全安全。
 */
struct vnet_pcpu_stats {
	struct u64_stats_sync syncp;
	u64 tx_packets;
	u64 tx_bytes;
	u64 tx_dropped;
	u64 rx_packets;
	u64 rx_bytes;
	u64 rx_dropped;
};

/*
 * 每张虚拟网卡的私有数据结构
 *
 * 【与字符设备对比】
 *   字符设备里常手动 kzalloc 一个 priv，再放进 file->private_data；
 *   网络设备更方便：调用 alloc_etherdev(sizeof(struct vnet_priv)) 时，
 *   内核会一次性分配「struct net_device + 对齐填充 + struct vnet_priv」
 *   一整块连续内存，之后随时用 netdev_priv(ndev) 就能取回这里的指针。
 */
struct vnet_priv {
	/* 反向指向自己所属的 net_device（在 NAPI poll 里从 napi 找到 ndev） */
	struct net_device *ndev;

	/*
	 * 对端网卡指针：vnet0a 的 peer 指向 vnet0b，vnet0b 的 peer 指向 vnet0a。
	 * 在整对网卡销毁顺序中，先 unregister 两端再释放内存，确保收发期间始终有效。
	 */
	struct net_device *peer;

	/*
	 * NAPI 轮询上下文：
	 *   NAPI（New API）是 Linux 网络子系统的「中断 + 轮询」混合收包机制。
	 *   低流量时靠事件触发（napi_schedule），高流量时在软中断中批量收包
	 *   （每次最多收 budget=64 个包），避免每来一个包就中断一次把 CPU 打死。
	 */
	struct napi_struct napi;

	/*
	 * 软件接收队列（sk_buff 双向链表 + 内置 spinlock）：
	 *   - 发送端（对端的 ndo_start_xmit）通过 skb_queue_tail() 往队尾塞包
	 *   - 接收端（本端的 vnet_poll）通过 skb_dequeue() 从队头取包
	 *   因为 skb_queue_tail / skb_dequeue 内部自带 spin_lock_irqsave 保护，
	 *   所以天然支持多核并发入队/出队，无需我们再手写一把队列锁。
	 */
	struct sk_buff_head rxq;

	/* 每 CPU 收发统计数组（用 netdev_alloc_pcpu_stats 分配） */
	struct vnet_pcpu_stats __percpu *pstats;

	/*
	 * 额外教学用可观测计数（通过 `ethtool -S vnet0a` 查看）：
	 *   - napi_polls  : NAPI 回调函数 vnet_poll 被内核调度执行的次数
	 *   - queue_stops : 因对端 rxq 满而暂停本端发送队列的次数（反压触发）
	 *   - queue_wakes : 对端 rxq 消化后重新唤醒本端发送队列的次数
	 */
	atomic64_t napi_polls;
	atomic64_t queue_stops;
	atomic64_t queue_wakes;
};

/* 一对背靠背相连的虚拟网卡 */
struct vnet_pair {
	struct net_device *dev_a;
	struct net_device *dev_b;
};

/* 挂在 platform_device 上的驱动全局数据（管理所有已创建的网卡对） */
struct vnet_plat_data {
	unsigned int num_pairs;
	struct vnet_pair pairs[]; /* C99 柔性数组，按实际对数动态分配 */
};

/* 记录设备树是否已成功触发 probe，以及无设备树时的兜底 platform_device */
static atomic_t vnet_probed_cnt = ATOMIC_INIT(0);
static struct platform_device *vnet_fallback_pdev;

/*
 * ============================================================================
 * 2. 统计辅助函数（封装 u64_stats_sync 写法，避免主流程被宏刷屏）
 * ============================================================================
 */

static inline void vnet_stat_add_tx(struct vnet_priv *priv, unsigned int bytes)
{
	/*
	 * ndo_start_xmit 运行在软中断（BH disabled）上下文，当前 CPU 不会被抢占，
	 * 直接用 this_cpu_ptr() 访问本核专属统计结构即可。
	 */
	struct vnet_pcpu_stats *s = this_cpu_ptr(priv->pstats);

	u64_stats_update_begin(&s->syncp);
	s->tx_packets++;
	s->tx_bytes += bytes;
	u64_stats_update_end(&s->syncp);
}

static inline void vnet_stat_inc_tx_drop(struct vnet_priv *priv)
{
	struct vnet_pcpu_stats *s = this_cpu_ptr(priv->pstats);

	u64_stats_update_begin(&s->syncp);
	s->tx_dropped++;
	u64_stats_update_end(&s->syncp);
}

static inline void vnet_stat_add_rx(struct vnet_priv *priv, unsigned int bytes)
{
	/* vnet_poll 同样运行在 NET_RX_SOFTIRQ 软中断上下文 */
	struct vnet_pcpu_stats *s = this_cpu_ptr(priv->pstats);

	u64_stats_update_begin(&s->syncp);
	s->rx_packets++;
	s->rx_bytes += bytes;
	u64_stats_update_end(&s->syncp);
}

static inline void vnet_stat_add_rx_drop(struct vnet_priv *priv, u64 count)
{
	struct vnet_pcpu_stats *s;

	if (!count)
		return;

	/*
	 * ndo_stop 运行在进程上下文（可能被抢占，也可能被软中断打断），
	 * 因此使用 get_cpu_ptr() 关抢占，配合 local_bh_disable() 防止软中断重入。
	 */
	local_bh_disable();
	s = this_cpu_ptr(priv->pstats);
	u64_stats_update_begin(&s->syncp);
	s->rx_dropped += count;
	u64_stats_update_end(&s->syncp);
	local_bh_enable();
}

/*
 * ============================================================================
 * 3. NAPI 收包回调函数（网络驱动接收路径核心）
 * ============================================================================
 */

/*
 * vnet_poll() —— NAPI 轮询回调（运行在 NET_RX_SOFTIRQ 软中断上下文，不可睡眠！）
 *
 * @napi   : 指向 vnet_priv 内部的 napi_struct，用 container_of() 还原 priv
 * @budget : 本次调用最多允许处理的包数（由内核传入，默认 NAPI_POLL_WEIGHT = 64）
 *
 * 返回值：本次实际收上来的包数 work_done（必须满足 0 <= work_done <= budget）
 *
 * 【NAPI 协议约定（所有真实网卡驱动都必须严格遵守）】：
 *   1. 最多处理 budget 个包，不能贪心把队列一口气抽干（否则会饿死其他网卡）。
 *   2. 若 work_done == budget：说明队列里可能还有包，【不要】调用
 *      napi_complete_done()，直接返回 budget，内核下一轮软中断会继续调你。
 *   3. 若 work_done < budget：说明队列已抽空，【必须】调用
 *      napi_complete_done(napi, work_done) 把自己从软中断轮询链表摘下。
 */
static int vnet_poll(struct napi_struct *napi, int budget)
{
	struct vnet_priv *priv = container_of(napi, struct vnet_priv, napi);
	struct net_device *ndev = priv->ndev;
	struct net_device *peer = priv->peer;
	int work_done = 0;

	atomic64_inc(&priv->napi_polls);

	/* 批量从软件接收队列取包，交给协议栈 */
	while (work_done < budget) {
		struct sk_buff *skb;
		unsigned int len;

		skb = skb_dequeue(&priv->rxq);
		if (!skb)
			break; /* 队列已空，提前结束本轮 poll */

		/*
		 * 【关键坑点】：必须在把 skb 交给协议栈之前记录 len！
		 * 一旦调用 napi_gro_receive(napi, skb)，skb 的所有权就移交给内核，
		 * 内核可能立刻释放它，之后再访问 skb->len 会导致 UAF（释放后使用）。
		 */
		len = skb->len;

		/*
		 * eth_type_trans() 是所有以太网驱动收包必调的标准函数，它做 3 件事：
		 *   1. 设置 skb->dev = ndev，标明数据包是从哪张网卡进来的；
		 *   2. 调用 skb_pull_inline(skb, ETH_HLEN) 剥离 14 字节以太网帧头，
		 *      让 skb->data 指向三层协议头（IPv4/ARP/IPv6）；
		 *   3. 根据目的 MAC 填写 skb->pkt_type（发给本机/广播/多播/混杂），
		 *      并返回大端序以太网类型（如 ETH_P_IP / ETH_P_ARP）。
		 */
		skb->protocol = eth_type_trans(skb, ndev);

		/* 更新本端 RX 统计 */
		vnet_stat_add_rx(priv, len);

		/*
		 * 将 skb 上交给 Linux 网络协议栈：
		 *   napi_gro_receive() 是现代 NAPI 驱动推荐的入口，支持 GRO
		 *   （通用接收合并，将相邻同流 TCP 分片合并成一个大包以提升性能）；
		 *   对 ARP/ICMP 等普通包则等价于直接送入 netif_receive_skb()。
		 */
		napi_gro_receive(napi, skb);
		work_done++;
	}

	/*
	 * 流控反压解除：
	 *   如果对端的发送队列之前被我们叫停了（netif_queue_stopped），
	 *   且现在本端 rxq 积压已经降到低水位以下，就唤醒对端恢复发包。
	 */
	if (peer && netif_queue_stopped(peer) &&
	    skb_queue_len(&priv->rxq) <= VNET_RXQ_LOW_WATER) {
		struct vnet_priv *peer_priv = netdev_priv(peer);

		netif_wake_queue(peer);
		atomic64_inc(&peer_priv->queue_wakes);
	}

	/* 如果本轮没用完 budget，说明队列空了，通知内核退出 NAPI 轮询态 */
	if (work_done < budget) {
		if (napi_complete_done(napi, work_done)) {
			/*
			 * 竞态兜底（与真实网卡「重开中断后二次检查状态位」同理）：
			 *   在我们跳出 while 循环到调用 napi_complete_done() 之间，
			 *   另一颗 CPU 上的发送端可能刚好塞进了新包，但当时 NAPI 还处于
			 *   SCHED 状态，发送端的 napi_schedule() 会被合并忽略。
			 *   因此完成退出后再检查一次队列，如果非空就主动再调度一次，
			 *   杜绝数据包留在队列里无人处理的「丢中断」死锁。
			 */
			if (!skb_queue_empty(&priv->rxq) && netif_running(ndev))
				napi_schedule(napi);
		}
	}

	return work_done;
}

/*
 * ============================================================================
 * 4. 核心操作表 net_device_ops（类比字符设备的 file_operations）
 * ============================================================================
 */

/*
 * vnet_open() —— 对应用户态 `ip link set vnet0a up` / `ifconfig vnet0a up`
 *
 * 注意：内核调用 ndo_open / ndo_stop 时已经持有全局 rtnl_lock()，
 * 因此两张卡的开关不会并发竞争。
 */
static int vnet_open(struct net_device *ndev)
{
	struct vnet_priv *priv = netdev_priv(ndev);
	struct net_device *peer = priv->peer;

	/* 1. 允许本网卡的 NAPI 被调度（真实驱动里通常在申请 IRQ 之前调用） */
	napi_enable(&priv->napi);

	/* 2. 打开内核发包队列，允许协议栈调用我们的 ndo_start_xmit() */
	netif_start_queue(ndev);

	/*
	 * 3. 模拟网线连通状态（Carrier / 物理链路载波）：
	 *    只有当网线两头（vnet0a 和 vnet0b）都 UP 时，物理链路才算连通！
	 *    你可以实测：只 up vnet0a 时 `ip link` 会显示 NO-CARRIER；
	 *    把 vnet0b 也 up 后，两端立刻同时变为 LOWER_UP。
	 */
	if (peer && netif_running(peer)) {
		netif_carrier_on(ndev);
		netif_carrier_on(peer);
	} else {
		netif_carrier_off(ndev);
	}

	return 0;
}

/*
 * vnet_stop() —— 对应用户态 `ip link set vnet0a down`
 *
 * 关闭顺序必须与 open 严格相反，防止收发路径还在跑时队列就被清空。
 */
static int vnet_stop(struct net_device *ndev)
{
	struct vnet_priv *priv = netdev_priv(ndev);
	struct net_device *peer = priv->peer;
	struct sk_buff *skb;
	u64 dropped = 0;

	/* 1. 先停掉发包队列，阻止协议栈继续往 ndo_start_xmit() 塞新包 */
	netif_stop_queue(ndev);

	/* 2. 标记本端与对端链路断开（网线一头拔掉，另一头自然也失去载波） */
	netif_carrier_off(ndev);
	if (peer)
		netif_carrier_off(peer);

	/*
	 * 3. 关闭 NAPI：如果另一个 CPU 正在执行 vnet_poll()，
	 *    napi_disable() 会睡眠等待它彻底执行完毕再返回，保证安全。
	 */
	napi_disable(&priv->napi);

	/* 4. 清空接收队列里还没来得及上交的残留数据包，避免内存泄漏 */
	while ((skb = skb_dequeue(&priv->rxq)) != NULL) {
		kfree_skb(skb);
		dropped++;
	}
	vnet_stat_add_rx_drop(priv, dropped);

	/*
	 * 5. 如果对端之前因为我们队列满而被 stop 了，现在我们已经 down 并清了队列，
	 *    要把对端的队列唤醒（之后对端再发包会走“对端未 UP -> 直接丢弃”逻辑，
	 *    而不会永久卡死在 queue_stopped 状态）。
	 */
	if (peer && netif_queue_stopped(peer))
		netif_wake_queue(peer);

	return 0;
}

/*
 * vnet_start_xmit() —— 发包入口（类比字符设备的 .write）
 *
 * 当应用程序调用 sendto/write 或内核产生 ARP/ICMP 报文时，协议栈组装好
 * 一个完整的以太网帧 sk_buff（已带 14 字节以太网头），最终调用本函数。
 *
 * 运行上下文：软中断（BH disabled），【绝对不能睡眠】！
 * 返回值约定：
 *   - NETDEV_TX_OK   : 驱动已接管该 skb（无论成功发出还是内部丢弃，都由驱动负责释放）
 *   - NETDEV_TX_BUSY : 仅用于极端异常，正常流控应通过 netif_stop_queue() 提前阻止调用
 */
static netdev_tx_t vnet_start_xmit(struct sk_buff *skb,
				   struct net_device *ndev)
{
	struct vnet_priv *priv = netdev_priv(ndev);
	struct net_device *peer = priv->peer;
	struct vnet_priv *peer_priv;
	unsigned int len;

	/*
	 * 情况 1：对端网卡不存在，或者对端处于 DOWN 状态（网线另一头没通电）
	 *         直接丢弃该数据包并计入 tx_dropped。
	 */
	if (unlikely(!peer || !netif_running(peer))) {
		vnet_stat_inc_tx_drop(priv);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	peer_priv = netdev_priv(peer);

	/*
	 * 情况 2：对端接收队列已经到达高水位（处理不过来）
	 *         丢弃当前包，并叫停本端发包队列（反压）。
	 */
	if (unlikely(skb_queue_len(&peer_priv->rxq) >= VNET_RXQ_HIGH_WATER)) {
		// 停止当前网卡的发送队列：内核后续不会再把新 skb 下发到 ndo_start_xmit
		netif_stop_queue(ndev);
		// 统计：发送队列被 stop 的次数
		atomic64_inc(&priv->queue_stops);

		/*
		* 内存屏障 + 二次检查：防止我们刚 stop 队列的同时，
		* 对端恰好在另一颗 CPU 上把 rxq 抽干并错过了 wake 信号。
		*/
		smp_mb();
		/*
		* 二次校验：在 stop 之后，确认对端队列是否已经降到低水位
		* 如果已经空/低于低水位，说明反压条件瞬间消失，不需要停队列了，立刻唤醒
		*/
		if (skb_queue_len(&peer_priv->rxq) <= VNET_RXQ_LOW_WATER) {
			netif_wake_queue(ndev);
			atomic64_inc(&priv->queue_wakes);
		}

		// 统计 TX 方向丢包
		vnet_stat_inc_tx_drop(priv);
		// 释放这个 skb，包丢弃
		dev_kfree_skb_any(skb);
		// 返回 NETDEV_TX_OK：告诉协议栈这个包处理完毕（这里是驱动主动丢弃，不是拥塞重试）
		return NETDEV_TX_OK;
	}


	/*
	 * 正常发送路径：
	 *   1. 在把 skb 交给对端之前先保存包长度，避免对端提前释放 skb 后发生 UAF。
	 */
	len = skb->len;

	/*
	 *   2. 解除 skb 与发送端 socket 的绑定（极其重要！）：
	 *      发送过来的 skb 内部可能仍指着发送进程创建的 struct sock（skb->sk）
	 *      以及发送端内存配额。进入虚拟网线传给另一张网卡后，它变成了“网络上
	 *      的独立数据包”，必须调用 skb_orphan() 解除原归属，否则接收端跨协议栈
	 *      或跨 netns 时会导致 socket 引用计数和内存记账异常。
	 */
	skb_orphan(skb);

	/*
	 *   3. 清除原发送方向残留的路由缓存 dst_entry：
	 *      如果本机内从 vnet0a 路由到 vnet0b，不清理旧 dst 可能导致接收端
	 *      协议栈误用发送侧路由信息（veth / loopback 驱动都会做这一步）。
	 */
	skb_dst_drop(skb);

	/*   4. 零拷贝投递：直接把 skb 指针挂到对端的接收链表尾部 */
	skb_queue_tail(&peer_priv->rxq, skb);

	/*   5. 更新本端 TX 统计 */
	vnet_stat_add_tx(priv, len);

	/*   6. 若投递后队列达到高水位，主动叫停本端发包队列 */
	if (unlikely(skb_queue_len(&peer_priv->rxq) >= VNET_RXQ_HIGH_WATER)) {
		netif_stop_queue(ndev);
		atomic64_inc(&priv->queue_stops);
		smp_mb();
		if (skb_queue_len(&peer_priv->rxq) <= VNET_RXQ_LOW_WATER) {
			netif_wake_queue(ndev);
			atomic64_inc(&priv->queue_wakes);
		}
	}

	/*
	 *   7. 通知内核调度对端的 NAPI（等价于真实网卡触发硬件 RX 中断后，
	 *      中断处理函数 ISR 调用 napi_schedule()）。
	 */
	napi_schedule(&peer_priv->napi);

	return NETDEV_TX_OK;
}

/*
 * vnet_get_stats64() —— 汇报 64 位收发统计（供 `ip -s link` / `/proc/net/dev` 读取）
 *
 * 遍历所有在线/可能 CPU，把每个核上的局部计数累加到内核传入的 stats 中。
 */
static void vnet_get_stats64(struct net_device *ndev,
			     struct rtnl_link_stats64 *stats)
{
	struct vnet_priv *priv = netdev_priv(ndev);
	int cpu;

	for_each_possible_cpu(cpu) {
		const struct vnet_pcpu_stats *s = per_cpu_ptr(priv->pstats, cpu);
		u64 tx_pkts, tx_bytes, tx_drop;
		u64 rx_pkts, rx_bytes, rx_drop;
		unsigned int start;

		/*
		 * u64_stats_fetch_begin_irq / retry_irq 组成无锁读重试循环：
		 * 如果读到一半时该 CPU 刚好在写统计，循环会自动重读一次，保证数据一致。
		 */
		do {
			start = u64_stats_fetch_begin_irq(&s->syncp);
			tx_pkts  = s->tx_packets;
			tx_bytes = s->tx_bytes;
			tx_drop  = s->tx_dropped;
			rx_pkts  = s->rx_packets;
			rx_bytes = s->rx_bytes;
			rx_drop  = s->rx_dropped;
		} while (u64_stats_fetch_retry_irq(&s->syncp, start));

		stats->tx_packets += tx_pkts;
		stats->tx_bytes   += tx_bytes;
		stats->tx_dropped += tx_drop;
		stats->rx_packets += rx_pkts;
		stats->rx_bytes   += rx_bytes;
		stats->rx_dropped += rx_drop;
	}
}

/*
 * vnet_change_mtu() —— 对应 `ip link set vnet0a mtu 9000`
 *
 * 范围检查（min_mtu ~ max_mtu）已由内核网络核心层自动完成，
 * 我们纯软件网卡没有硬件缓冲区上限，直接更新 ndev->mtu 即可。
 */
static int vnet_change_mtu(struct net_device *ndev, int new_mtu)
{
	WRITE_ONCE(ndev->mtu, new_mtu);
	return 0;
}

/*
 * 核心操作集结构体：这就是网络设备驱动里的 “file_operations”！
 * 没实现的成员留空即可，内核会按默认行为处理。
 */
static const struct net_device_ops vnet_netdev_ops = {
	.ndo_open            = vnet_open,	// ip link set vnet0a up
	.ndo_stop            = vnet_stop,	// ip link set vnet0a down
	.ndo_start_xmit      = vnet_start_xmit,	// 	协议栈将数据包交给该网卡发送
	.ndo_get_stats64     = vnet_get_stats64,	// ip -s link show vnet0a
	.ndo_change_mtu      = vnet_change_mtu,	// ip link set vnet0a mtu 1400
	/*
	 * 直接复用内核标准以太网 MAC 修改函数（支持 `ip link set dev vnet0a address ...`）：
	 * 它会自动校验是否合法单播 MAC，并在 Linux 6.1 中安全调用 eth_hw_addr_set()。
	 */
	.ndo_set_mac_address = eth_mac_addr,	// ip link set vnet0a address ...
	.ndo_validate_addr   = eth_validate_addr,	// 	网卡启动前检查当前 MAC 地址是否合法
};

/*
 * ============================================================================
 * 5. ethtool 操作表（供 `ethtool -i / -S` 及 `SIOCETHTOOL` 查询）
 * ============================================================================
 */

static const char vnet_ethtool_stat_names[][ETH_GSTRING_LEN] = {
	"rx_queue_len",
	"napi_polls",
	"tx_queue_stops",
	"tx_queue_wakes",
};

static void vnet_get_drvinfo(struct net_device *ndev,
			     struct ethtool_drvinfo *info)
{
	struct vnet_priv *priv = netdev_priv(ndev);

	strscpy(info->driver, DRV_NAME, sizeof(info->driver));
	strscpy(info->version, DRV_VERSION, sizeof(info->version));
	/* 把对端网卡名填在 bus_info 字段里，用 `ethtool -i` 一眼就能看出谁和谁配对 */
	if (priv->peer)
		snprintf(info->bus_info, sizeof(info->bus_info),
			 "peer:%s", priv->peer->name);
	else
		strscpy(info->bus_info, "virtual", sizeof(info->bus_info));
}

static int vnet_get_sset_count(struct net_device *ndev, int sset)
{
	switch (sset) {
	case ETH_SS_STATS:
		return ARRAY_SIZE(vnet_ethtool_stat_names);
	default:
		return -EOPNOTSUPP;
	}
}

static void vnet_get_strings(struct net_device *ndev, u32 sset, u8 *data)
{
	if (sset == ETH_SS_STATS)
		memcpy(data, vnet_ethtool_stat_names,
		       sizeof(vnet_ethtool_stat_names));
}

static void vnet_get_ethtool_stats(struct net_device *ndev,
				   struct ethtool_stats *estats, u64 *data)
{
	struct vnet_priv *priv = netdev_priv(ndev);

	data[0] = skb_queue_len(&priv->rxq);
	data[1] = atomic64_read(&priv->napi_polls);
	data[2] = atomic64_read(&priv->queue_stops);
	data[3] = atomic64_read(&priv->queue_wakes);
}

// `net_device_ops`：**网卡运行控制与数据通路回调**（up/down、发包、改 MTU、MAC），包收发、网卡启停走这里；
// `ethtool_ops`：**ethtool 工具查询 / 配置回调**，
// 专门给 `ethtool` 这套用户态工具使用，属于网卡信息、硬件 / 驱动状态查询接口，**不是报文收发路径上的环节**。
static const struct ethtool_ops vnet_ethtool_ops = {
	.get_drvinfo       = vnet_get_drvinfo,
	/* 标准内核助手：直接返回 netif_carrier_ok(ndev)，对应 Link detected: yes/no */
	.get_link          = ethtool_op_get_link,
	.get_sset_count    = vnet_get_sset_count,
	.get_strings       = vnet_get_strings,
	.get_ethtool_stats = vnet_get_ethtool_stats,
};

/*
 * ============================================================================
 * 6. 虚拟网卡对的初始化、注册与安全销毁
 * ============================================================================
 */

/*
 * vnet_setup() —— 传递给 alloc_netdev() 的初始化回调
 *
 * 在分配 struct net_device 内存后、注册前由内核调用，用来填默认以太网属性。
 */
/*
 * vnet_setup() —— 传给 alloc_netdev() 的初始化回调
 * 调用时机：内核刚分配好 net_device + 私有连续内存、alloc_netdev 返回之前，
 *          此时网卡还没有调用 register_netdev，对用户态不可见。
 * 职责：填充以太网基础属性、驱动回调集合、能力特性，属于网卡静态基础配置。
 */
static void vnet_setup(struct net_device *ndev)
{
	/*
	* ether_setup(ndev)：内核提供的以太网通用初始化函数
	* 自动填充以太网设备一套标准默认值：
	*   ndev->mtu            = 1500          默认标准MTU
	*   ndev->hard_header_len = ETH_HLEN(14)  以太网帧头长度
	*   ndev->addr_len       = ETH_ALEN(6)   MAC地址长度
	*   ndev->type           = ARPHRD_ETHER  设备类型：以太网
	*   ndev->flags          |= IFF_BROADCAST | IFF_MULTICAST
	*                         支持广播、多播标志
	* 注意：它不会设置 netdev_ops / ethtool_ops，需要驱动自己覆盖。
	*/
	ether_setup(ndev);

	/*
	* netdev_ops：网络设备核心操作回调表
	* 协议栈收发链路会调用这里的函数：ndo_open、ndo_stop、ndo_start_xmit、ndo_get_stats 等
	* 是虚拟网卡发包转发逻辑的核心入口。
	*/
	ndev->netdev_ops  = &vnet_netdev_ops;
	/*
	* ethtool_ops：ethtool 工具对应的回调集合
	* 用户执行 ethtool、ethtool -i、ethtool -K 等命令时，内核走到这里回调，
	* 用来展示网卡信息、配置卸载特性等。
	*/
	ndev->ethtool_ops = &vnet_ethtool_ops;

	/*
	* min_mtu / max_mtu：限制用户修改 MTU 的合法区间
	* ip link set dev xxx mtu xxx 会在内核校验，超出范围返回失败。
	* ETH_MIN_MTU  68：IPv4 最小要求 MTU
	* ETH_MAX_MTU 65535：内核以太网允许的最大 MTU，支持巨帧（jumbo frame）
	*/
	ndev->min_mtu = ETH_MIN_MTU;
	ndev->max_mtu = ETH_MAX_MTU;

	/*
	* ndev->features：网卡硬件/驱动支持的 offload 与内存能力位图
	* NETIF_F_HIGHDMA：表示驱动可以处理位于高端内存（HIGHMEM）的 skb。
	* 本驱动是纯软件虚拟网卡，没有硬件 DMA 限制，打上这个标记告诉内核：
	* 不需要把 skb 拷贝到低内存区，可以直接使用高内存报文，减少拷贝开销。
	*
	* 刻意不添加 NETIF_F_HW_CSUM：
	* NETIF_F_HW_CSUM 代表硬件（或驱动模拟硬件）负责校验和卸载，协议栈可以跳过计算。
	* 如果开启这个标志，协议栈会不填充 TCP/UDP/ICMP 校验和，留给驱动填充；
	* 本设计选择交给协议栈算出真实校验和，tcpdump 抓包看到的校验和是正常值，
	* 避免抓包时出现“校验和错误”的迷惑现象，方便调试。
	*/
	ndev->features |= NETIF_F_HIGHDMA;
}
 

/* 分配并初始化单张网卡（尚未 register_netdev） */
static struct net_device *vnet_alloc_one(struct device *parent,
					 const char *name)
{
	struct net_device *ndev;
	struct vnet_priv *priv;

	/*
	 * 分配 net_device + vnet_priv 连续内存：
	 *   alloc_netdev() 是 alloc_etherdev() 的底层版本，允许自定义网卡名和 setup 回调。
	 *   NET_NAME_UNKNOWN 表示名字由驱动指定（如 "vnet0a"）。
	 */
	// lloc_netdev 在一块连续内存里，头部是struct net_device，后面紧跟着你的私有 vnet_priv；
	// 函数返回这块连续内存的起始地址，也就是net_device *ndev。私有区不是独立分配出来的第二块内存。
	// `vnet_setup` 是 `alloc_netdev` 在刚分配好内存之后、函数返回之前回调的，
	// 所以它是在分配流程里面执行，用来初始化网卡属性
	ndev = alloc_netdev(sizeof(*priv), name, NET_NAME_UNKNOWN, vnet_setup);
	if (!ndev)
		return NULL;

	/*
	 * 把 net_device 挂到 platform_device 下面：
	 * 这样 sysfs 中 /sys/class/net/vnet0a/device 就会指向对应的 platform 设备，
	 * 和真实板载网卡在 sysfs 里的目录层级完全一致。
	 */
	SET_NETDEV_DEV(ndev, parent);

	/* 生成合法的随机本地管理 MAC 地址（Linux 6.1 规范 API，替代旧版直接改 dev_addr） */
	eth_hw_addr_random(ndev);

	/* 初始化私有数据 */
	// 类似于containerof
	priv = netdev_priv(ndev);
	priv->ndev = ndev;
	skb_queue_head_init(&priv->rxq);

	/* 分配每 CPU 统计内存（内部已自动初始化每个 CPU 的 u64_stats_sync） */
	priv->pstats = netdev_alloc_pcpu_stats(struct vnet_pcpu_stats);
	if (!priv->pstats) {
		free_netdev(ndev);
		return NULL;
	}

	/*
	 * 注册 NAPI 实例到该 net_device（Linux 6.1 推荐接口，默认权重 NAPI_POLL_WEIGHT=64）。
	 * 此时 NAPI 处于禁用态，直到 ndo_open() 里调用 napi_enable() 才开始工作。
	 */
	netif_napi_add(ndev, &priv->napi, vnet_poll);

	/* 初始状态下网线未接通，等两端都 up 时再 netif_carrier_on() */
	netif_carrier_off(ndev);

	return ndev;
}

/* 释放尚未注册的单张网卡 */
static void vnet_free_unregistered(struct net_device *ndev)
{
	struct vnet_priv *priv = netdev_priv(ndev);

	netif_napi_del(&priv->napi);
	free_percpu(priv->pstats);
	free_netdev(ndev);
}

/*
 * 创建并注册一对背靠背虚拟网卡：vnet<idx>a <-> vnet<idx>b
 * 这两张网卡是点对点配对，一张收到包直接转发给对端 peer
 *
 * @parent: 父 device（platform device），用于日志、设备归属
 * @idx:   网卡对编号，用来拼接网卡名字，例如 idx=0 → vnet0a、vnet0b
 * @pair:  出参，保存两张 net_device 指针，供上层管理、卸载时使用
 *
 * 返回值：0 成功；负错误码失败
 */
 static int vnet_create_pair(struct device *parent, unsigned int idx,
	struct vnet_pair *pair)
{
	char name_a[IFNAMSIZ];   // 网卡 a 名称缓冲区，IFNAMSIZ 内核定义：网卡名最大长度
	char name_b[IFNAMSIZ];   // 网卡 b 名称缓冲区
	struct net_device *dev_a, *dev_b;   // 两个网卡实例（内核 net_device 结构）
	struct vnet_priv *priv_a, *priv_b;  // 网卡私有数据，netdev_priv 获取
	int ret;

	// 拼接网卡名称：idx=0 → "vnet0a"、"vnet0b"
	snprintf(name_a, sizeof(name_a), "vnet%ua", idx);
	snprintf(name_b, sizeof(name_b), "vnet%ub", idx);

	/* -------------------------- 第 1 步：分配 + 初始化两张网卡 -------------------------- */
	// vnet_alloc_one：分配 net_device + 私有 priv 空间、基础初始化（ops、mtu、mac 等）
	// 此时网卡还没有注册到内核网络栈，用户态不可见
	dev_a = vnet_alloc_one(parent, name_a);
	if (!dev_a)
		return -ENOMEM;  // 内存分配失败，直接返回

	dev_b = vnet_alloc_one(parent, name_b);
	if (!dev_b) {
		// a 已经分配出来，b 分配失败，要释放 a，防止内存泄漏
		vnet_free_unregistered(dev_a);
		return -ENOMEM;
	}

	/* -------------------------- 第 2 步：双向绑定 peer 指针 --------------------------
	* 【重点：必须在 register_netdev 之前完成配对】
	* register_netdev 之后，网卡对外可见：udev、ip link、用户程序可以立刻把网卡 up、发包。
	* 如果 peer 指针还没赋值就注册，一旦有数据包进来，访问 peer 会 NULL 解引用，内核 oops。
	*/
	priv_a = netdev_priv(dev_a);  // 拿到 dev_a 对应的私有数据区
	priv_b = netdev_priv(dev_b);  // 拿到 dev_b 对应的私有数据区
	priv_a->peer = dev_b;         // a 的对端是 b
	priv_b->peer = dev_a;         // b 的对端是 a，双向背靠背

	/* -------------------------- 第 3 步：注册网卡到内核网络子系统 --------------------------
	* register_netdev：把 net_device 挂入内核网络栈，创建 sysfs 条目、通知 netlink。
	* 调用成功之后：/sys/class/net/ 出现网卡，ip link 可以看到，协议栈可以收发报文。
	*/
	ret = register_netdev(dev_a);
	if (ret) {
		dev_err(parent, "注册网卡 %s 失败: %d\n", name_a, ret);
		goto err_free_both;  // a 注册失败，直接释放两张未注册的网卡
	}

	ret = register_netdev(dev_b);
	if (ret) {
		dev_err(parent, "注册网卡 %s 失败: %d\n", name_b, ret);
		goto err_unreg_a;    // b 注册失败：a 已经注册成功，需要先反注册 a
	}

	// 全部成功，把两个设备指针回填到 vnet_pair，上层保存用于后续清理
	pair->dev_a = dev_a;
	pair->dev_b = dev_b;

	// 打印日志：%pM 是内核格式化 MAC 地址的打印修饰符
	dev_info(parent, "已创建虚拟网卡对: %s (%pM) <-> %s (%pM)\n",
		dev_a->name, dev_a->dev_addr,
		dev_b->name, dev_b->dev_addr);
	return 0;

	/* ---------- 错误处理分支，顺序和注册流程反向，保证资源干净 ---------- */
err_unreg_a:
	// b 注册失败，但 a 已经注册成功：先注销 a
	unregister_netdev(dev_a);
err_free_both:
	// 走到这里：至少一张网卡没有注册成功，直接释放（vnet_free_unregistered 专门释放
	// 还没有经过 register_netdev 的 net_device，和 unregister_netdev 区分开）
	vnet_free_unregistered(dev_b);
	vnet_free_unregistered(dev_a);
	return ret;
}


/*
 * 安全销毁一对虚拟网卡
 *
 * 【极其重要的卸载顺序（防止释放后使用 UAF）】：
 *   错误做法：unregister(A) -> free(A) -> unregister(B) -> free(B)
 *            在释放 A 后、注销 B 之前，B 可能还在发包并访问 priv_b->peer（即 A）！
 *   正确做法：先把 A 和 B 全部 unregister_netdev()（两张卡都彻底停机、不会再进
 *            xmit 或 poll），再统一执行 netif_napi_del -> free_percpu -> free_netdev。
 */
static void vnet_destroy_pair(struct vnet_pair *pair)
{
	struct net_device *dev_a = pair->dev_a;
	struct net_device *dev_b = pair->dev_b;

	if (!dev_a || !dev_b)
		return;

	/* 第 1 步：两端全部注销（内核会自动对运行中的网卡调用 ndo_stop 并等待 RCU 同步） */
	unregister_netdev(dev_a);
	unregister_netdev(dev_b);

	/* 第 2 步：此时两端已完全静止，安全拆 NAPI、释放统计内存、释放 net_device */
	vnet_free_unregistered(dev_a);
	vnet_free_unregistered(dev_b);

	pair->dev_a = NULL;
	pair->dev_b = NULL;
}

/*
 * ============================================================================
 * 7. platform 驱动框架（与字符设备驱动完全一致的设备树匹配入口）
 * ============================================================================
 */

static int vnet_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct vnet_plat_data *pdata;
	unsigned int num_pairs = pairs;
	unsigned int i;
	int ret;

	/*
	 * 若由设备树匹配进入 probe，则优先读取设备树里的 pairs 属性；
	 * 若设备树没写该属性，或者是通过兜底 platform_device 进入的，则沿用模块参数。
	 */
	if (dev->of_node) {
		u32 dt_pairs;

		if (of_property_read_u32(dev->of_node, "pairs", &dt_pairs) == 0)
			num_pairs = dt_pairs;
		dev_info(dev, "通过设备树节点 %pOF 匹配成功\n", dev->of_node);
	} else {
		dev_info(dev, "未挂载设备树 overlay，使用兜底 platform_device 启动\n");
	}

	if (num_pairs < 1 || num_pairs > VNET_MAX_PAIRS) {
		dev_warn(dev, "pairs=%u 超出范围 [1..%u]，已修正为 1\n",
			 num_pairs, VNET_MAX_PAIRS);
		num_pairs = 1;
	}

	/* devm_kzalloc 随设备卸载自动释放，无需在 remove 里手动 kfree(pdata) */
	pdata = devm_kzalloc(dev, struct_size(pdata, pairs, num_pairs),
			     GFP_KERNEL);
	if (!pdata)
		return -ENOMEM;

	pdata->num_pairs = num_pairs;

	/* 逐对创建并注册虚拟网卡；若中途失败，逆序回滚之前已创建的对 */
	for (i = 0; i < num_pairs; i++) {
		ret = vnet_create_pair(dev, i, &pdata->pairs[i]);
		if (ret) {
			while (i > 0)
				vnet_destroy_pair(&pdata->pairs[--i]);
			return ret;
		}
	}

	platform_set_drvdata(pdev, pdata);
	atomic_inc(&vnet_probed_cnt);

	dev_info(dev, "vnet 驱动初始化完成：共注册 %u 对（%u 张）虚拟网卡\n",
		 num_pairs, num_pairs * 2);
	return 0;
}

static int vnet_remove(struct platform_device *pdev)
{
	struct vnet_plat_data *pdata = platform_get_drvdata(pdev);
	unsigned int i;

	if (!pdata)
		return 0;

	for (i = pdata->num_pairs; i > 0; i--)
		vnet_destroy_pair(&pdata->pairs[i - 1]);

	dev_info(&pdev->dev, "vnet 驱动已卸载，所有虚拟网卡已清理\n");
	return 0;
}

/* 设备树匹配表：compatible 必须和 dts/vnet-overlay.dts 中完全一致 */
static const struct of_device_id vnet_of_match[] = {
	{ .compatible = "work,vnet" },
	{ /* 哨兵项：必须以全 0 结尾 */ }
};
MODULE_DEVICE_TABLE(of, vnet_of_match);

static struct platform_driver vnet_platform_driver = {
	.probe  = vnet_probe,
	.remove = vnet_remove,
	.driver = {
		.name           = DRV_NAME,
		.of_match_table = vnet_of_match,
	},
};

/*
 * 为什么不直接用 module_platform_driver(vnet_platform_driver)？
 *   - 如果板子挂了 vnet.dtbo：platform_driver_register() 会立刻匹配设备树节点并
 *     调用 vnet_probe()，此时 vnet_probed_cnt > 0，什么都不用多做。
 *   - 如果你只想快速学习测试、懒得改 ubootEnv 重启板子：直接 `insmod vnet.ko` 时，
 *     我们检测到 vnet_probed_cnt == 0，就会自动创建一个同名兜底 platform_device，
 *     同样会触发 vnet_probe()，开箱即用！
 */
/*
1. 设备树路径（推荐正式使用）
加载 dtbo，设备树节点 compatible = "work,vnet"存在。platform_driver_register时内核自动匹配，
调用 `vnet_probe` → `vnet_probed_cnt` 变成 1。`if (atomic_read(...) == 0)` 条件不成立，
不再手动创建兜底 platform_device。

2. 兜底路径（快速测试，不需要 dtbo）板子上没有对应的设备树节点，
`platform_driver_register` 之后，没有任何自动匹配，`vnet_probed_cnt` 仍然是 `0`。
代码进入 if 分支，手动 `platform_device_register_simple` 造一个 `vnet` 的 platform 设备。
内核再次做驱动 - 设备匹配，再次调用 `vnet_probe`，完成虚拟网卡对创建。
*/
static int __init vnet_init(void)
{
	int ret;

	// 第一步：注册 platform 驱动结构体。
	// 内核会拿这个驱动的 of_match_table（compatible = "work,vnet"）去扫描当前设备树。
	// 如果已经存在匹配的设备树节点（dtbo 提前加载），内核同步触发 vnet_probe。
	ret = platform_driver_register(&vnet_platform_driver);
	if (ret)
		// 驱动注册失败，直接返回错误，后续逻辑不再执行
		return ret;

	/*
	* vnet_probed_cnt 是全局原子计数：
	* 只要任意一次 vnet_probe 被成功执行，就会执行 atomic_inc(&vnet_probed_cnt)，计数 +1。
	*
	* 这里判断：如果计数仍然等于 0
	* 含义：设备树里没有匹配到 "work,vnet" 的节点，没有走设备树路径触发 probe。
	* 这时我们手动构造一个 platform_device（兜底设备），让驱动的 probe 依然跑起来。
	*/
	if (atomic_read(&vnet_probed_cnt) == 0) {
		// 动态注册一个简单的 platform 设备，名字等于 DRV_NAME = "vnet"
		// PLATFORM_DEVID_NONE：不分配额外设备 ID，简单匹配名字
		// 后两个参数：没有资源（memory/irq 等），资源数量 0
		vnet_fallback_pdev = platform_device_register_simple(
			DRV_NAME, PLATFORM_DEVID_NONE, NULL, 0);

		// 判断手动创建兜底设备是否失败（内存不足等情况）
		if (IS_ERR(vnet_fallback_pdev)) {
			// 取出错误码
			ret = PTR_ERR(vnet_fallback_pdev);
			vnet_fallback_pdev = NULL;

			// 回滚：把刚才注册成功的 platform driver 注销，避免残留
			platform_driver_unregister(&vnet_platform_driver);
			return ret;
		}
	}

	// 两种分支走到这里：
	// 1. 有设备树节点：probe 已经跑完，vnet_probed_cnt > 0，不创建兜底设备，直接返回成功
	// 2. 无设备树节点：兜底 pdev 注册成功，内核再次匹配驱动，触发 probe
	return 0;
}
 

static void __exit vnet_exit(void)
{
	/* 若创建过兜底 platform_device，先注销设备（会触发 vnet_remove），再注销驱动 */
	if (vnet_fallback_pdev) {
		platform_device_unregister(vnet_fallback_pdev);
		vnet_fallback_pdev = NULL;
	}
	platform_driver_unregister(&vnet_platform_driver);
}

module_init(vnet_init);
module_exit(vnet_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("fxy");
MODULE_DESCRIPTION("TaiShanPai RK3566 educational virtual Ethernet pair driver");
MODULE_VERSION(DRV_VERSION);
