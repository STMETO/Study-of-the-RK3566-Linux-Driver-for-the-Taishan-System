/*
 * vpair.c —— 虚拟网卡对（Virtual NIC Pair）驱动
 *
 * 目的：不依赖任何真实硬件，把 Linux 网络设备驱动（net_device）的骨架
 *       完整走一遍：net_device_ops / NAPI / skb 收发 / ethtool / netns。
 *
 * 模型：
 *       每对虚拟网卡 A、B 在内存里“背靠背”连在一起：
 *
 *         协议栈 --dev_queue_xmit--> [A].ndo_start_xmit
 *                                        |
 *                                        | skb 塞进 B 的接收队列
 *                                        v
 *         协议栈 <--netif_receive_skb-- [B].NAPI poll <-- skb_dequeue
 *
 *       于是 `ping -I vpair0a 10.0.0.2`、`tcpdump -i vpair0b` 都能看到包。
 *
 * 与真实网卡驱动的对应关系：
 *   - 真实驱动：网卡收到 DMA 完成中断 -> napi_schedule -> poll 里取 DMA 描述符
 *   - 本驱动  ：对端 xmit 把 skb 挂到队列 -> napi_schedule -> poll 里 skb_dequeue
 *   两者在 net_device_ops/NAPI/协议栈接口这一层几乎一模一样，只是“硬件”
 *   换成了内存队列。
 *
 * 编译：make（见工程根 Makefile）
 * 加载：insmod vpair.ko [pairs=N]；或应用 dts/vpair-overlay.dts 后由 DT 描述。
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/skbuff.h>
#include <linux/ethtool.h>
#include <linux/if_ether.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/moduleparam.h>
#include <linux/u64_stats_sync.h>
#include <linux/slab.h>

#define DRV_NAME	"vpair"
#define DRV_VERSION	"1.0"

/* 每对网卡最多 8 对：再多就没有演示意义了，也防止误操作把内存吃满 */
#define VPAIR_MAX_PAIRS	8

/* 接收队列的“水位”：
 *   - 队列超过 VPAIR_STOP_THRESHOLD 时停掉发送端的发送队列（反压）
 *   - 队列降到 VPAIR_WAKE_THRESHOLD 以下时再唤醒
 * 真实网卡里这两个阈值由 TX/RX 描述符环的大小决定。
 */
#define VPAIR_STOP_THRESHOLD	1024
#define VPAIR_WAKE_THRESHOLD	256

/* NAPI 一次 poll 最多处理的包数（和真实驱动里的 budget 含义相同） */
// NAPI（New API）是 Linux 内核为解决高并发网络下的“中断风暴”而设计的“中断唤醒 + 批量轮询”混合收包机制。
/*
假设 CPU 上有三张网卡需要处理数据：
- 网卡 A：1000 个数据包。
- 网卡 B：20 个数据包。
- 网卡 C：30 个数据包。
如果 CPU 必须处理完 A 网卡的所有数据，才能处理 B 和 C，那么 A 网卡就可能长期独占 CPU。

所以 NAPI 引入了 budget，也就是单次轮询处理配额
*/
#define VPAIR_NAPI_WEIGHT	64

/* 每个网卡一对 16 字节对齐的统计（per-cpu，避免多核竞争） */
// 网卡的 Per-CPU（每核独立）流量统计结构体
/* 每个网卡的 Per-CPU 统计结构：每个 CPU 核心独享一份实例，消除多核写锁竞争 */
struct vpair_pcpu_stats {
	/*
	 * 64位统计同步器（轻量级顺序锁）：
	 * 1. 写端（vpair_stats_tx/rx）通过 u64_stats_update_begin/end() 包裹更新操作；
	 * 2. 读端（vpair_get_stats64）通过 u64_stats_fetch_begin/retry() 循环校验一致性；
	 * 3. 仅在 32 位架构下生效以防止 64 位变量读写撕裂，64 位架构下自动优化为零开销。
	 */
	struct u64_stats_sync	syncp;

	/* 接收统计：在 NAPI poll (vpair_poll) 成功收包上送协议栈时累加 */
	u64			rx_packets;	/* 接收总数据包数 */
	u64			rx_bytes;	/* 接收总字节数（不含以太网 FCS 校验尾） */

	/* 发送统计：在发包函数 (vpair_start_xmit) 成功入队对端 rxq 时累加 */
	u64			tx_packets;	/* 发送总数据包数 */
	u64			tx_bytes;	/* 发送总字节数 */

	/* 丢包统计：在 vpair_stats_drop() 中累加 */
	u64			rx_dropped;	/* 接收丢包数（如收包时本端网卡已 down、或关闭时清理残留队列） */
	u64			tx_dropped;	/* 发送丢包数（如对端网卡未 up 等同网线拔出、或包长超对端 MTU） */
};

/**
 * struct vpair_priv - netdev_priv(dev) 指向的那块内存
 * @peer:     对端 net_device（同一对里的另一张卡，A <-> B）
 * @napi:     本网卡的接收 NAPI 实例
 * @rxq:      本网卡的“硬件接收队列”，对端 xmit 往这里塞 skb
 * @lock:     保护 rxq 的自旋锁（skb_queue 有自己的锁，这里演示用）
 * @stats:    per-cpu 统计
 *
 * 真实驱动里 peer 换成“网卡寄存器 + DMA ring”，rxq 换成 RX 描述符数组。
 */
struct vpair_priv {
	struct net_device	*peer;
	struct napi_struct	napi;
	struct sk_buff_head	rxq;
	spinlock_t		lock;
	struct vpair_pcpu_stats __percpu *stats;
};

/*
 * 虚拟网卡对（A <-> B）的资源追踪节点：
 * 每成功创建一对网卡，就生成一个 bundle 并挂入全局链表 vpair_bundles，
 * 作为驱动卸载或异常回滚时的“回收索引”。
 */
 struct vpair_bundle {
	/* 指向该网卡对中的 A 端设备（如 vpair0a） */
	struct net_device	*a;

	/* 指向该网卡对中的 B 端设备（如 vpair0b） */
	struct net_device	*b;

	/*
	 * 内核标准侵入式双向链表节点：
	 * 1. 创建时通过 list_add_tail() 连接到全局头节点 vpair_bundles；
	 * 2. 销毁时配合 list_for_each_entry_safe() 安全遍历，并通过 list_del() 摘除。
	 */
	struct list_head	node;
};

// Linux 内核提供的声明并静态初始化宏
static LIST_HEAD(vpair_bundles);
static DEFINE_MUTEX(vpair_lock);

/* 模块参数：没有 DT 时，加载模块创建多少对 */
static unsigned int pairs = 1;
module_param(pairs, uint, 0644);
MODULE_PARM_DESC(pairs, "虚拟网卡对数 (1-8，默认 1)");

/* ------------------------------------------------------------------ */
/* 统计                                                                */
/* ------------------------------------------------------------------ */

static void vpair_stats_tx(struct net_device *dev, unsigned int len)
{
	struct vpair_priv *p = netdev_priv(dev);
	struct vpair_pcpu_stats *st = this_cpu_ptr(p->stats);

	u64_stats_update_begin(&st->syncp);
	st->tx_packets++;
	st->tx_bytes += len;
	u64_stats_update_end(&st->syncp);
}

static void vpair_stats_rx(struct net_device *dev, unsigned int len)
{
	struct vpair_priv *p = netdev_priv(dev);
	struct vpair_pcpu_stats *st = this_cpu_ptr(p->stats);

	u64_stats_update_begin(&st->syncp);
	st->rx_packets++;
	st->rx_bytes += len;
	u64_stats_update_end(&st->syncp);
}

static void vpair_stats_drop(struct net_device *dev, bool rx)
{
	struct vpair_priv *p = netdev_priv(dev);
	struct vpair_pcpu_stats *st = this_cpu_ptr(p->stats);

	u64_stats_update_begin(&st->syncp);
	if (rx)
		st->rx_dropped++;
	else
		st->tx_dropped++;
	u64_stats_update_end(&st->syncp);
}

/*
 * vpair_get_stats64 —— ndo_get_stats64：把 per-cpu 统计累加后交给协议栈
 *
 * 用户态 `ip -s link show vpair0a`、/proc/net/dev、SNMP 计数器都从这里取值。
 */
static void vpair_get_stats64(struct net_device *dev,
			      struct rtnl_link_stats64 *s)
{
	struct vpair_priv *p = netdev_priv(dev);
	int i;

	for_each_possible_cpu(i) {
		const struct vpair_pcpu_stats *st = per_cpu_ptr(p->stats, i);
		unsigned int start;
		u64 rx_packets, rx_bytes, tx_packets, tx_bytes, rx_dropped, tx_dropped;

		do {
			start = u64_stats_fetch_begin(&st->syncp);
			rx_packets = st->rx_packets;
			rx_bytes = st->rx_bytes;
			tx_packets = st->tx_packets;
			tx_bytes = st->tx_bytes;
			rx_dropped = st->rx_dropped;
			tx_dropped = st->tx_dropped;
		} while (u64_stats_fetch_retry(&st->syncp, start));

		s->rx_packets += rx_packets;
		s->rx_bytes += rx_bytes;
		s->tx_packets += tx_packets;
		s->tx_bytes += tx_bytes;
		s->rx_dropped += rx_dropped;
		s->tx_dropped += tx_dropped;
	}
}

/* ------------------------------------------------------------------ */
/* 接收路径：NAPI poll                                                 */
/* ------------------------------------------------------------------ */

/*
 * vpair_poll —— NAPI 回调，本驱动的“收包中断处理下半部”
 *
 * 真实驱动：
 *   1. 读网卡 RX 描述符，知道哪些描述符的 OWN 位被硬件清掉了
 *   2. 把 skb 从描述符里取出来，重新挂回协议栈
 *   3. 补充新的 empty 描述符给硬件
 *
 * 本驱动：
 *   1. 从 rxq 里 skb_dequeue
 *   2. skb->dev 指向本网卡，交给 napi_gro_receive（带 GRO 合并）
 *   3. 队列空了就 napi_complete_done
 */
/*
 * NAPI 软中断轮询回调（等价于真实网卡驱动的“收包中断下半部”）
 * @napi:   当前被调度的 NAPI 实例
 * @budget: 本次轮询允许处理的最大数据包配额（本驱动设为 64，防止独占 CPU）
 * 返回值:  实际处理的数据包数量（若等于 budget 表示队列未空，请求内核继续调度）
 */
static int vpair_poll(struct napi_struct *napi, int budget)
{
	/* 通过 napi 结构体反查所属的本地接收网卡及其私有数据 */
	struct net_device *dev = napi->dev;
	struct vpair_priv *p = netdev_priv(dev);
	int done = 0;

	/* 1. 在配额限制内循环提取数据包 */
	while (done < budget) {
		struct sk_buff *skb;

		/* 从本地“硬件接收队列”头部取出一个 skb（自带自旋锁保护） */
		skb = skb_dequeue(&p->rxq);
		if (!skb)
			break;	/* 队列已空，提前结束本轮循环 */

		/*
		* 2. 本地网卡状态防御检查：
		*    若收包过程中本端网卡被执行了 down（netif_running 为 false），
		*    直接计入接收丢包并释放 skb（仍计入本次 budget 消耗）。
		*/
		if (unlikely(!netif_running(dev))) {
			vpair_stats_drop(dev, true);
			dev_kfree_skb_any(skb);
			done++;
			continue;
		}

		/*
		* 3. 重置数据包归属信息（TX -> RX 身份转换）：
		*    - skb->dev:     从对端发送网卡改写为本端接收网卡（跨 netns 隔离全靠它）；
		*    - skb->skb_iif: 记录物理/虚拟入口网卡索引（供路由、tc 过滤与 netfilter 使用）。
		*/
		skb->dev = dev;
		skb->skb_iif = dev->ifindex;

		/* 4. 累加本端 Per-CPU 接收包数与字节数统计 */
		vpair_stats_rx(dev, skb->len);

		/*
		* 5. 带 GRO（通用接收卸载）的上送协议栈：
		*    内核会自动将同一条 TCP/UDP 流的连续小包在接收端合并成大包，
		*    减少后续协议栈逐包处理的开销，最后统一推入 netif_receive_skb。
		*/
		napi_gro_receive(napi, skb);
		done++;
	}

	/*
	* 6. 解除反压（唤醒对端发送队列）：
	*    当接收队列积压降到低水位（256）以下时，通知对端网卡恢复发包。
	*/
	if (p->peer && skb_queue_len(&p->rxq) < VPAIR_WAKE_THRESHOLD)
		netif_wake_queue(p->peer);

	/*
	* 7. 判断是否退出 NAPI 轮询态：
	*    - done < budget: 说明是因为队列取空而跳出循环，调用 napi_complete_done()
	*      将本 napi 移出 CPU 轮询队列，重新开启“中断唤醒”（允许对端再次 napi_schedule）；
	*    - done == budget: 说明配额用尽但队列可能还有包，不调 complete，直接返回 budget，
	*      内核软中断会在下一轮时间片继续回调 vpair_poll。
	*/
	if (done < budget) {
		napi_complete_done(napi, done);
		return done;
	}

	return budget;
}

/* ------------------------------------------------------------------ */
/* 发送路径                                                            */
/* ------------------------------------------------------------------ */

/*
 * vpair_start_xmit —— ndo_start_xmit：协议栈把 skb 交给我们“发给硬件”
 *
 * 返回 NETDEV_TX_OK 表示包已交给硬件（或已丢弃），NETDEV_TX_BUSY 表示
 * 队列忙、让协议栈稍后重试。真实网卡在这里写 DMA 描述符、敲门铃寄存器。
 *
 * 本驱动：把 skb 挂到对端 rxq，并 schedule 对端 NAPI —— 这就是“发给对面”。
 */
/*
 * 数据包发送回调（协议栈 dev_queue_xmit 向下发包的入口）
 * @skb: 协议栈封装好的以太网帧缓冲区（Socket Buffer）
 * @dev: 当前正在执行发包的本地网卡（如 vpair0a）
 * 返回值: NETDEV_TX_OK 表示驱动已接管（成功发送或已主动丢弃）
 */
static netdev_tx_t vpair_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct vpair_priv *p = netdev_priv(dev);
	struct net_device *peer = p->peer;
	struct vpair_priv *peer_priv;

	/*
	* 1. 链路状态检查：
	*    若对端网卡未绑定或未 UP（netif_running 为 false），模拟网线拔出状态，
	*    累加发送丢包计数并释放 skb。注意释放后必须返回 NETDEV_TX_OK。
	*/
	if (unlikely(!peer || !netif_running(peer))) {
		vpair_stats_drop(dev, false);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	/*
	* 2. 帧长合法性防御检查：
	*    skb->len 包含 14 字节以太网头（ETH_HLEN）和载荷，不应超过对端 MTU + ETH_HLEN。
	*/
	if (unlikely(skb->len > peer->mtu + ETH_HLEN)) {
		vpair_stats_drop(dev, false);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	peer_priv = netdev_priv(peer);

	/*
	* 3. 上下文切换与入队（TX -> RX）：
	*    - skb_orphan(): 解除 skb 与发送方 Socket 的绑定并归还发送缓冲区配额，
	*      使其变成一个纯粹的“待接收数据包”，防止跨网络命名空间（netns）转发时引用泄漏；
	*    - skb_queue_tail(): 自带自旋锁的线程安全尾插操作，将包放入对端“硬件接收队列”。
	*/
	skb_orphan(skb);
	// 直接把 skb 尾插进对端 vpair0b 的接收链表 rxq 中
	skb_queue_tail(&peer_priv->rxq, skb);

	/* 4. 更新本端 Per-CPU 发送包数与字节数统计 */
	vpair_stats_tx(dev, skb->len);

	/*
	* 5. 模拟硬件接收中断：
	*    将对端的 napi 实例挂入当前 CPU 的轮询列表并触发 NET_RX_SOFTIRQ 软中断，
	*    唤醒对端的 vpair_poll() 前来取包。若对端已在轮询中，此调用自动幂等忽略。
	*/
	napi_schedule(&peer_priv->napi);

	/*
	* 6. 反压流控（Backpressure）：
	*    若对端接收队列积压达到高水位（1024 个包），说明对端来不及消费，
	*    立即调用 netif_stop_queue() 通知协议栈暂停向本网卡发包（防止内存耗尽），
	*    直到对端 vpair_poll() 消费到低水位（< 256）后再调用 netif_wake_queue() 恢复。
	*/
	if (skb_queue_len(&peer_priv->rxq) >= VPAIR_STOP_THRESHOLD)
		netif_stop_queue(dev);

	return NETDEV_TX_OK;
}

/* ------------------------------------------------------------------ */
/* 打开 / 关闭 / 参数                                                  */
/* ------------------------------------------------------------------ */

static int vpair_open(struct net_device *dev)
{
	struct vpair_priv *p = netdev_priv(dev);

	/* 打开 NAPI（等价于真实驱动里申请中断、开 DMA、使能收发） */
	napi_enable(&p->napi);

	/* 队列清空，允许协议栈发包 */
	netif_start_queue(dev);
	netif_carrier_on(dev);

	/* 如果对端在运行而我们的发送队列之前被停过，这里唤醒它 */
	if (p->peer && netif_running(p->peer))
		netif_wake_queue(dev);

	netdev_info(dev, "link up (peer=%s)\n",
		    p->peer ? p->peer->name : "none");
	return 0;
}

static int vpair_stop(struct net_device *dev)
{
	struct vpair_priv *p = netdev_priv(dev);
	struct sk_buff *skb;

	netif_carrier_off(dev);
	netif_stop_queue(dev);

	/* 先关 NAPI，确保 poll 不会再跑；然后清空残留 skb */
	napi_disable(&p->napi);

	while ((skb = skb_dequeue(&p->rxq)) != NULL) {
		vpair_stats_drop(dev, true);
		dev_kfree_skb_any(skb);
	}

	netdev_info(dev, "link down\n");
	return 0;
}

static int vpair_change_mtu(struct net_device *dev, int new_mtu)
{
	/* 假装网卡支持 68~65535 的 MTU（真实网卡受 FIFO/描述符长度限制） */
	if (new_mtu < 68 || new_mtu > 65535)
		return -EINVAL;

	dev->mtu = new_mtu;
	return 0;
}

static int vpair_set_mac_address(struct net_device *dev, void *addr)
{
	struct sockaddr *sa = addr;

	if (!is_valid_ether_addr(sa->sa_data))
		return -EADDRNOTAVAIL;

	eth_hw_addr_set(dev, sa->sa_data);
	return 0;
}

/* ------------------------------------------------------------------ */
/* ethtool：让 `ethtool vpair0a` 像真实网卡一样工作                    */
/* ------------------------------------------------------------------ */

static void vpair_get_drvinfo(struct net_device *dev,
			      struct ethtool_drvinfo *info)
{
	strscpy(info->driver, DRV_NAME, sizeof(info->driver));
	strscpy(info->version, DRV_VERSION, sizeof(info->version));
	strscpy(info->bus_info, "virtual", sizeof(info->bus_info));
}

static u32 vpair_get_link(struct net_device *dev)
{
	/* 虚拟网卡：只要网卡 up，链路永远是 up */
	return netif_running(dev) ? 1 : 0;
}

static int vpair_get_link_ksettings(struct net_device *dev,
				    struct ethtool_link_ksettings *cmd)
{
	ethtool_link_ksettings_zero_link_mode(cmd, supported);
	ethtool_link_ksettings_zero_link_mode(cmd, advertising);

	cmd->base.speed = SPEED_10000;	/* 假装是万兆网卡 */
	cmd->base.duplex = DUPLEX_FULL;
	cmd->base.autoneg = AUTONEG_DISABLE;
	cmd->base.port = PORT_OTHER;
	return 0;
}

/* ethtool -S 的自定义统计项：字符串表 + 取值函数要一一对应 */
static const char vpair_gstrings[][ETH_GSTRING_LEN] = {
	"rx_packets", "rx_bytes", "tx_packets", "tx_bytes",
	"rx_dropped", "tx_dropped",
};

static int vpair_get_sset_count(struct net_device *dev, int sset)
{
	return sset == ETH_SS_STATS ? ARRAY_SIZE(vpair_gstrings) : -EOPNOTSUPP;
}

static void vpair_get_strings(struct net_device *dev, u32 stringset, u8 *data)
{
	if (stringset != ETH_SS_STATS)
		return;
	memcpy(data, vpair_gstrings, sizeof(vpair_gstrings));
}

static void vpair_get_ethtool_stats(struct net_device *dev,
				    struct ethtool_stats *stats, u64 *data)
{
	struct vpair_priv *p = netdev_priv(dev);
	int i;

	for (i = 0; i < ARRAY_SIZE(vpair_gstrings); i++) {
		struct vpair_pcpu_stats __percpu *pcpu = p->stats;
		const struct vpair_pcpu_stats *st;
		unsigned int start;
		u64 v = 0;
		int cpu;

		for_each_possible_cpu(cpu) {
			st = per_cpu_ptr(pcpu, cpu);
			do {
				start = u64_stats_fetch_begin(&st->syncp);
				switch (i) {
				case 0: v += st->rx_packets; break;
				case 1: v += st->rx_bytes; break;
				case 2: v += st->tx_packets; break;
				case 3: v += st->tx_bytes; break;
				case 4: v += st->rx_dropped; break;
				case 5: v += st->tx_dropped; break;
				}
			} while (u64_stats_fetch_retry(&st->syncp, start));
		}
		data[i] = v;
	}
}

/*
 * ethtool 操作回调表（挂载到 dev->ethtool_ops）：
 * 响应用户态 `ethtool` 命令发来的 Netlink / ioctl 查询请求。
 */
 static const struct ethtool_ops vpair_ethtool_ops = {
	/*
	 * 查询驱动与总线信息：
	 * 对应命令：`ethtool -i vpair0a`
	 * 返回内容：驱动名("vpair")、版本号("1.0")、总线位置("virtual")
	 */
	.get_drvinfo		= vpair_get_drvinfo,

	/*
	 * 查询物理链路连通状态：
	 * 对应命令：`ethtool vpair0a` 中的 "Link detected: yes/no"
	 * 返回内容：1 表示链路通（网线已插），0 表示断开
	 */
	.get_link		= vpair_get_link,

	/*
	 * 查询/配置链路物理层参数：
	 * 对应命令：`ethtool vpair0a` 中的 Speed、Duplex、Port 等字段
	 * 返回内容：伪装成 10000Mb/s（万兆）、全双工、关闭自协商
	 */
	.get_link_ksettings	= vpair_get_link_ksettings,

	/*
	 * 【以下 3 个回调必须成套出现，共同服务于 `ethtool -S vpair0a` 自定义统计】
	 * 内核与用户态通过“三步握手”动态传输不定长的私有计数器：
	 *   ① get_sset_count  ──▶ 询问“共有多少个统计项？”（返回 6，用于分配缓冲区）
	 *   ② get_strings     ──▶ 获取“这 6 个统计项分别叫什么名字？”（拷贝字符串表）
	 *   ③ get_ethtool_stats ▶ 获取“这 6 个统计项当前的具体数值是多少？”（累加 Per-CPU 数据）
	 */
	.get_sset_count		= vpair_get_sset_count,
	.get_strings		= vpair_get_strings,
	.get_ethtool_stats	= vpair_get_ethtool_stats,
};

/* ------------------------------------------------------------------ */
/* net_device_ops                                                      */
/* ------------------------------------------------------------------ */

/*
 * 网卡核心操作回调表（挂载到 dev->netdev_ops）：
 * 声明为 const 以放入只读数据段，防止运行时被意外篡改（增强内核安全性）。
 */
 static const struct net_device_ops vpair_netdev_ops = {
	/*
	 * 启用网卡回调：
	 * 触发时机：用户态执行 `ip link set vpair0a up` 或 `ifconfig vpair0a up`
	 * 核心动作：使能 NAPI、开启发送队列、拉高 carrier 链路状态
	 */
	.ndo_open		= vpair_open,

	/*
	 * 停用网卡回调：
	 * 触发时机：用户态执行 `ip link set vpair0a down` 或驱动卸载调用 unregister_netdev()
	 * 核心动作：拉低 carrier、停掉发送队列、关闭 NAPI、清空残留接收队列 rxq
	 */
	.ndo_stop		= vpair_stop,

	/*
	 * 数据包发送回调（核心数据面入口）：
	 * 触发时机：协议栈有数据包需要从本网卡发出时（dev_queue_xmit）
	 * 核心动作：剥离 socket 归属 -> 尾插对端 rxq -> 触发对端 napi_schedule -> 队列过深时反压停队列
	 */
	.ndo_start_xmit		= vpair_start_xmit,

	/*
	 * 修改最大传输单元（MTU）回调：
	 * 触发时机：用户态执行 `ip link set vpair0a mtu 9000`
	 * 核心动作：校验新值是否在 [68, 65535] 合法区间内并更新 dev->mtu
	 */
	.ndo_change_mtu		= vpair_change_mtu,

	/*
	 * 修改网卡 MAC 地址回调：
	 * 触发时机：用户态执行 `ip link set vpair0a address xx:xx:xx:xx:xx:xx`
	 * 核心动作：校验单播地址合法性后写入 dev->dev_addr
	 */
	.ndo_set_mac_address	= vpair_set_mac_address,

	/*
	 * 获取 64 位流量统计回调：
	 * 触发时机：用户态执行 `ip -s link show`、读取 `/proc/net/dev` 或查询 SNMP 统计
	 * 核心动作：无锁聚合所有 CPU 核心上的 Per-CPU 收发包与丢包计数
	 */
	.ndo_get_stats64	= vpair_get_stats64,

	/*
	 * 校验 MAC 地址合法性回调（直接复用内核标准库函数 eth_validate_addr）：
	 * 触发时机：网卡执行 up（ndo_open）之前，内核自动调用以检查当前 MAC 是否为合法单播地址
	 * 核心动作：若 MAC 为全 0 或多播地址，直接拦截并拒绝网卡启动（返回 -EADDRNOTAVAIL）
	 */
	.ndo_validate_addr	= eth_validate_addr,
};
/* ------------------------------------------------------------------ */
/* 网卡创建与销毁                                                      */
/* ------------------------------------------------------------------ */

/*
 * vpair_setup —— alloc_netdev 的回调，负责“配置一张裸网卡”
 *
 * ether_setup() 已经帮我们填好 Ethernet 网卡的公版字段
 * （type=ARPHRD_ETHER、hard_header_len=14、addr_len=6、ethtool 默认...）。
 */
/*
 * 裸网卡初始化回调（由 alloc_netdev_mqs 自动调用）
 * @dev: 刚分配好内存的 net_device 结构体
 */
static void vpair_setup(struct net_device *dev)
{
	/* 1. 提取紧跟在 net_device 尾部的驱动私有结构体指针 */
	struct vpair_priv *p = netdev_priv(dev);

	/*
	* 2. 填充以太网公版默认参数：
	*    自动设置 type=ARPHRD_ETHER、默认 MTU=1500、MAC长度=6、以太网头长度=14、
	*    广播地址 FF:FF:FF:FF:FF:FF 以及标准以太网头解析回调。
	*/
	ether_setup(dev);

	/* 3. 挂载核心操作函数表（启停、发包、改MTU等）与 ethtool 查询接口 */
	dev->netdev_ops = &vpair_netdev_ops;
	dev->ethtool_ops = &vpair_ethtool_ops;

	/* 4. 覆盖默认 MTU 范围：68 字节为 IPv4 协议规定的最小 MTU 下限，65535 为最大值 */
	dev->min_mtu = 68;
	dev->max_mtu = 65535;

	/*
	* 5. 配置网卡硬件特性标志（features）：
	*    - 清除 CSUM_MASK 与 SG：声明不支持硬件校验和与分散/聚集 I/O，
	*      迫使协议栈在交给驱动前完成校验和计算与 skb 数据线性化；
	*    - 开启 NETIF_F_LLTX（Lockless TX）：通知协议栈发包时无需获取 TX 队列锁，
	*      由驱动内部自行保证并发安全（显著提升多核发包吞吐）。
	*/
	dev->features &= ~(NETIF_F_CSUM_MASK | NETIF_F_SG);
	dev->features |= NETIF_F_LLTX;

	/* 6. 随机生成合法的单播 MAC 地址（自动将首字节置为本地管理标志位） */
	eth_hw_addr_random(dev);

	/*
	* 7. 为每个 CPU 核心独立分配流量统计结构体：
	*    因本函数返回值为 void 无法直接报错退出，若分配失败仅打印日志，
	*    留待外层 vpair_alloc_one() 检查 p->stats == NULL 后统一释放回收。
	*/
	p->stats = netdev_alloc_pcpu_stats(struct vpair_pcpu_stats);
	if (!p->stats)
		netdev_err(dev, "failed to alloc per-cpu stats\n");

	/* 8. 初始化模拟硬件接收队列（双向链表头 + 内部自旋锁）及驱动自用自旋锁 */
	skb_queue_head_init(&p->rxq);
	spin_lock_init(&p->lock);
}

/*
 * vpair_alloc_one —— 申请一张虚拟网卡（不注册）
 * @pair_idx: 第几对（用于 %d 展开成 vpair0a / vpair1a ...）
 * @name_fmt: 形如 "vpair%da"
 * @parent:   /sys/class/net/<name>/device 指向的父设备（平台设备）
 */
/*
 * 申请并初始化单张虚拟网卡（尚未调用 register_netdev，用户态不可见）
 * @parent:   父设备指针（平台设备），用于建立 sysfs 设备层级关系
 * @pair_idx: 网卡对编号（注：实际由 NET_NAME_ENUM 自动编号，此参数未直接使用）
 * @name_fmt: 设备命名模板（如 "vpair%da" 或 "vpair%db"）
 */
 static struct net_device *vpair_alloc_one(struct device *parent, int pair_idx,
	const char *name_fmt)
{
	struct net_device *dev;
	struct vpair_priv *p;

	/*
	* 1. 分配多队列网络设备核心结构体：
	*    - sizeof(struct vpair_priv): 紧跟在 net_device 尾部一同分配的私有数据大小
	*    - name_fmt & NET_NAME_ENUM:  由内核按枚举规则自动替换 %d（0, 1, 2...）
	*    - vpair_setup:               分配后立即执行的初始化回调
	*    - 1, 1:                      分配 1 个发送队列（TX）和 1 个接收队列（RX）
	*/
	dev = alloc_netdev_mqs(sizeof(struct vpair_priv), name_fmt,
	NET_NAME_ENUM, vpair_setup, 1, 1);
	if (!dev)
		return NULL;

	/*
	* 2. 检查 Per-CPU 统计内存是否分配成功：
	*    因为 vpair_setup() 返回值为 void 无法直接报错，所以在此处二次校验。
	*/
	p = netdev_priv(dev);
		if (!p->stats) {
		free_netdev(dev);
		return NULL;
	}

	/*
	* 3. 绑定父设备指针：
	*    在 /sys/class/net/<name>/device 创建指向平台设备的软链接，
	*    使 udev 规则、ethtool 和系统管理工具能追溯其总线归属。
	*/
	SET_NETDEV_DEV(dev, parent);

	/*
	* 4. 标志位与头部空间设置：
	*    - IFF_NO_QUEUE: 禁用默认 qdisc（流量控制队列），发包直接进入 ndo_start_xmit，
	*      减少锁开销（veth、loopback 等虚拟网卡的标准做法）。
	*    - needed_headroom = 0: 纯以太网帧，无需协议栈在 skb 头部额外预留隧道封装空间。
	*/
	dev->priv_flags |= IFF_NO_QUEUE;
	dev->needed_headroom = 0;

	/*
	* 5. 注册 NAPI 轮询实例（Linux 6.1+ API）：
	*    将收包回调 vpair_poll 与本网卡绑定，单次软中断轮询权重设为 64（VPAIR_NAPI_WEIGHT）。
	*    注意：此时 NAPI 处于禁用态，需等到 ndo_open 调用 napi_enable() 后才允许被调度。
	*/
	// 把你的收包函数指针存进 napi_struct 结构体
	netif_napi_add_weight(dev, &p->napi, vpair_poll, VPAIR_NAPI_WEIGHT);

	return dev;
}

/*
 * vpair_create_pair —— 创建一对 A/B 网卡，互相建立 peer 关系后注册
 *
 * 注意顺序：两张网卡都配置好、peer 指针指好之后才 register_netdev，
 * 否则协议栈可能在 A 刚注册时就用 A 发包，而 peer 还是 NULL。
 */
/*
 * 创建并注册一对背靠背虚拟网卡（vpair%da <-> vpair%db）
 * @parent:   父设备指针（平台设备，用于在 /sys/class/net/<dev>/device 建立关联）
 * @pair_idx: 网卡对编号（用于格式化设备名）
 * @bundle:   外部传入的台账节点，创建成功后记录这对网卡并挂入全局链表
 */
 static int vpair_create_pair(struct device *parent, int pair_idx,
	struct vpair_bundle *bundle)
{
	struct net_device *a, *b;
	struct vpair_priv *pa, *pb;
	u8 addr[ETH_ALEN];
	int err;

	/* 1. 分配并初始化 A 端裸网卡（此时尚未向内核注册，用户态不可见） */
	a = vpair_alloc_one(parent, pair_idx, "vpair%da");
	if (!a)
		return -ENOMEM;

	/* 2. 分配并初始化 B 端裸网卡；若失败需先释放已申请的 A */
	b = vpair_alloc_one(parent, pair_idx, "vpair%db");
	if (!b) {
		free_netdev(a);
		return -ENOMEM;
	}

	/*
	* 3. 建立双向背靠背连接（关键顺序）：
	*    必须在 register_netdev() 之前完成 peer 绑定。因为一旦注册，udev 或网络管理
	*    服务可能立刻将网卡 UP 并发送探测包（如 IPv6 RS/ARP），若 peer 为 NULL 会导致异常。
	*/
	pa = netdev_priv(a);
	pb = netdev_priv(b);
	pa->peer = b;
	pb->peer = a;

	/*
	* 4. 构造相邻 MAC 地址（仅便于调试观察）：
	*    拷贝 A 的随机合法 MAC，将最后一字节的最低位翻转（异或 0x01）。
	*    修改末字节不会破坏首字节的“单播/本地管理”标志位，确保 MAC 依然合法且相邻。
	*/
	// 把 B 网卡的 MAC 地址改成和 A 网卡只差最后 1 个二进制位的“兄弟地址”，
	// 让你在 ip a 或 tcpdump 抓包时一眼看出它俩是一对，同时确保新 MAC 合法有效。
	memcpy(addr, a->dev_addr, ETH_ALEN);
	addr[ETH_ALEN - 1] ^= 0x01;
	eth_hw_addr_set(b, addr);

	/* 5. 向内核网络协议栈正式注册 A 端（生成网络接口并触发 udev 事件） */
	err = register_netdev(a);
	if (err) {
		free_netdev(b);
		free_netdev(a);
		return err;
	}

	/* 6. 向内核网络协议栈正式注册 B 端；若失败需先注销已注册的 A 再释放内存 */
	err = register_netdev(b);
	if (err) {
		unregister_netdev(a);
		free_netdev(b);
		free_netdev(a);
		return err;
	}

	/* 7. 全部就绪，登记到 bundle 台账并挂入全局链表，供后续 remove 卸载回收 */
	bundle->a = a;
	bundle->b = b;
	list_add_tail(&bundle->node, &vpair_bundles);

	netdev_info(a, "pair created: %s <-> %s\n", a->name, b->name);
	return 0;
}

/*
 * 销毁并回收一对虚拟网卡（A <-> B）的全部资源
 * 调用时机：驱动卸载 (vpair_remove) 或初始化中途失败回滚 (err_destroy)
 */
static void vpair_destroy_pair(struct vpair_bundle *bundle)
{
	/*
	* 【第一阶段：从内核网络协议栈注销设备】
	* 1. unregister_netdev() 会自动触发网卡的 ndo_stop (vpair_stop)，
	*    完成关停队列、napi_disable()、清空残留 rxq 等收尾工作，并移除 sysfs 节点。
	* 2. 必须等 a 和 b 都注销完毕（彻底停止收发），才能进入下一阶段释放内存，
	*    防止一方在发包时访问另一方已释放的 peer 指针。
	*/
	if (bundle->a)
		unregister_netdev(bundle->a);
	if (bundle->b)
		unregister_netdev(bundle->b);

	/* 将当前网卡对节点从全局台账链表 vpair_bundles 中摘除 */
	list_del(&bundle->node);

	/*
	* 【第二阶段：释放私有资源与 net_device 结构体本身】
	*/
	if (bundle->a) {
		/* 获取嵌入在 net_device 尾部的驱动私有数据指针 */
		struct vpair_priv *p = netdev_priv(bundle->a);

		/* 注销 NAPI 实例，与创建时的 netif_napi_add_weight() 配对 */
		netif_napi_del(&p->napi);

		/* 释放为每个 CPU 核心独立分配的统计结构体内存 */
		free_percpu(p->stats);

		/* 释放 net_device 及其附带的 vpair_priv 内存（与 alloc_netdev_mqs 配对） */
		free_netdev(bundle->a);
	}

	/* 对 B 端网卡执行完全相同的资源释放流程 */
	if (bundle->b) {
		struct vpair_priv *p = netdev_priv(bundle->b);

		netif_napi_del(&p->napi);
		free_percpu(p->stats);
		free_netdev(bundle->b);
	}
}

/* ------------------------------------------------------------------ */
/* platform driver                                                     */
/* ------------------------------------------------------------------ */

static int vpair_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	unsigned int n = pairs;
	int i, err;

	if (dev->of_node &&
	    of_property_read_u32(dev->of_node, "pairs", &n))
		n = pairs;	/* DT 里没写就用模块参数 */

	if (n == 0 || n > VPAIR_MAX_PAIRS) {
		dev_err(dev, "invalid pairs=%u (1-%d)\n", n, VPAIR_MAX_PAIRS);
		return -EINVAL;
	}

	/* 循环创建 n 对虚拟网卡（n 来源于设备树或模块参数 pairs，范围 1~8） */
	for (i = 0; i < n; i++) {
		struct vpair_bundle *bundle;

		/*
		 * 为第 i 对网卡申请资源追踪节点（清零初始化）：
		 * 1. devm_kzalloc 是设备托管内存：绑定到平台设备 dev，当 probe 失败或
		 *    驱动 remove 卸载时内核会自动 kfree，无需手动释放；
		 * 2. GFP_KERNEL：probe 运行在进程上下文中，允许内存不足时休眠等待。
		 */
		bundle = devm_kzalloc(dev, sizeof(*bundle), GFP_KERNEL);
		if (!bundle) {
			err = -ENOMEM;		/* 内存不足错误码 */
			goto err_destroy;	/* 回滚销毁此前 0 ~ i-1 轮已建好的网卡对 */
		}

		/*
		 * 核心创建逻辑：
		 * 分配并配置 vpair%da 与 vpair%db -> 互绑 peer 指针 -> 注册到协议栈 ->
		 * 将当前 bundle 挂入全局链表 vpair_bundles。
		 */
		err = vpair_create_pair(dev, i, bundle);
		if (err) {
			dev_err(dev, "failed to create pair %d: %d\n", i, err);
			/*
			 * 注意：当前失败的 bundle 尚未挂入全局链表（由 devm 自动回收），
			 * 跳转 err_destroy 负责注销并释放前几轮已经挂入链表的网卡对。
			 */
			goto err_destroy;
		}
	}

	dev_info(dev, "created %u virtual NIC pair(s)\n", n);
	return 0;

err_destroy:
	/* 部分成功时，把已经建好的对回收掉，避免 probe 失败留下半成品 */
	mutex_lock(&vpair_lock);
	{
		struct vpair_bundle *b, *tmp;

		list_for_each_entry_safe(b, tmp, &vpair_bundles, node)
			vpair_destroy_pair(b);
	}
	mutex_unlock(&vpair_lock);
	return err;
}

/*
 * platform_driver 的卸载回调：
 * 在执行 rmmod vpair 或解绑平台设备时由内核自动调用。
 */
 static int vpair_remove(struct platform_device *pdev)
 {
	 /* bundle 指向当前遍历的节点，tmp 用于提前缓存下一个节点（防断链） */
	 struct vpair_bundle *bundle, *tmp;
 
	 /* 加互斥锁，保护全局链表 vpair_bundles 免受并发修改 */
	 mutex_lock(&vpair_lock);
 
	 /*
	  * 安全遍历全局台账链表：
	  * 遍历过程中会在 vpair_destroy_pair() 内执行 list_del() 删除节点，
	  * 因此必须使用带 _safe 后缀的宏。
	  */
	 list_for_each_entry_safe(bundle, tmp, &vpair_bundles, node) {
		 /*
		  * 逐对销毁该 bundle 下的 A/B 两张网卡：
		  * 注销网络设备 -> 摘除链表节点 -> 删除 NAPI -> 释放 percpu 统计 -> 释放 net_device
		  */
		 vpair_destroy_pair(bundle);
	 }
 
	 mutex_unlock(&vpair_lock);
 
	 /* 打印驱动卸载完成日志（函数返回后，devm_kzalloc 申请的 bundle 会由内核自动释放） */
	 dev_info(&pdev->dev, "removed\n");
	 return 0;
 }

static const struct of_device_id vpair_of_match[] = {
	{ .compatible = "work,vpair" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, vpair_of_match);

static struct platform_driver vpair_platform_driver = {
	.probe		= vpair_probe,
	.remove		= vpair_remove,
	.driver		= {
		.name		= DRV_NAME,
		.of_match_table	= vpair_of_match,
	},
};

/* ------------------------------------------------------------------ */
/* 模块入口 / 出口                                                     */
/* ------------------------------------------------------------------ */

/* 没有 DT 节点时手动创建的平台设备，退出时要记得注销 */
static struct platform_device *vpair_pdev;

static int __init vpair_init(void)
{
	int err;

	err = platform_driver_register(&vpair_platform_driver);
	if (err)
		return err;

	/* 没有 DT 节点时，手动注册一个平台设备，让 insmod 即可用。
	 * 真实网卡驱动没有这一步——平台设备由 DT 提供。
	 */
	if (!of_find_compatible_node(NULL, NULL, "work,vpair")) {
		vpair_pdev = platform_device_register_simple(DRV_NAME, -1, NULL, 0);
		if (IS_ERR(vpair_pdev)) {
			err = PTR_ERR(vpair_pdev);
			vpair_pdev = NULL;
			platform_driver_unregister(&vpair_platform_driver);
			return err;
		}
	}

	pr_info(DRV_NAME ": loaded (pairs=%u)\n", pairs);
	return 0;
}

static void __exit vpair_exit(void)
{
	if (vpair_pdev) {
		platform_device_unregister(vpair_pdev);
		vpair_pdev = NULL;
	}

	platform_driver_unregister(&vpair_platform_driver);
	pr_info(DRV_NAME ": unloaded\n");
}

module_init(vpair_init);
module_exit(vpair_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("fxy");
MODULE_DESCRIPTION("Virtual NIC pair driver for learning net_device/NAPI");
