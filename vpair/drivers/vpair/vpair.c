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
#define VPAIR_NAPI_WEIGHT	64

/* 每个网卡一对 16 字节对齐的统计（per-cpu，避免多核竞争） */
struct vpair_pcpu_stats {
	struct u64_stats_sync	syncp;
	u64			rx_packets;
	u64			rx_bytes;
	u64			tx_packets;
	u64			tx_bytes;
	u64			rx_dropped;
	u64			tx_dropped;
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

/* 每对网卡在 probe 里申请一个 bundle，remove 时按下表逐个释放 */
struct vpair_bundle {
	struct net_device	*a;
	struct net_device	*b;
	struct list_head	node;
};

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
static int vpair_poll(struct napi_struct *napi, int budget)
{
	struct net_device *dev = napi->dev;
	struct vpair_priv *p = netdev_priv(dev);
	int done = 0;

	while (done < budget) {
		struct sk_buff *skb;

		skb = skb_dequeue(&p->rxq);
		if (!skb)
			break;

		/* 对端在我们收包期间可能已经 down 了 */
		if (unlikely(!netif_running(dev))) {
			vpair_stats_drop(dev, true);
			dev_kfree_skb_any(skb);
			done++;
			continue;
		}

		/* skb 的 dev 字段必须指向“收到它的网卡”，协议栈靠它选 netns、
		 * 选协议处理函数、更新 /proc/net/dev 统计。
		 */
		skb->dev = dev;
		skb->skb_iif = dev->ifindex;

		vpair_stats_rx(dev, skb->len);

		/* napi_gro_receive 会把同一条流的小包合并成大包（GRO），
		 * 效果和真实网卡上的 GRO 一样，tcpdump 里能看到大包。
		 */
		napi_gro_receive(napi, skb);
		done++;
	}

	/* 水位降到阈值以下，唤醒对端的发送队列（反压解除） */
	if (p->peer && skb_queue_len(&p->rxq) < VPAIR_WAKE_THRESHOLD)
		netif_wake_queue(p->peer);

	if (done < budget) {
		napi_complete_done(napi, done);
		return done;
	}

	/* 没处理完，返回满 budget，内核会继续调度本 NAPI */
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
static netdev_tx_t vpair_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct vpair_priv *p = netdev_priv(dev);
	struct net_device *peer = p->peer;
	struct vpair_priv *peer_priv;

	if (unlikely(!peer || !netif_running(peer))) {
		/* 对端没 up，等同于网线没插：丢包 + 计数 */
		vpair_stats_drop(dev, false);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	if (unlikely(skb->len > peer->mtu + ETH_HLEN)) {
		/* 超过对端 MTU 的包不该走到这里（协议栈会先分片），防御一下 */
		vpair_stats_drop(dev, false);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	peer_priv = netdev_priv(peer);

	/* skb 从“发送上下文”转到“接收上下文”：
	 *  - skb_orphan 断开和 socket 的关系（真实驱动写在完成中断里）
	 *  - 队列长度由 skb_queue 自己维护
	 */
	skb_orphan(skb);
	skb_queue_tail(&peer_priv->rxq, skb);

	vpair_stats_tx(dev, skb->len);

	/* 通知对端“有包了”，等价于真实网卡收到中断后 napi_schedule */
	napi_schedule(&peer_priv->napi);

	/* 反压：对端接收队列太深就停掉本网卡发送队列，
	 * 等对端 poll 把水位降下来再 netif_wake_queue。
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

static const struct ethtool_ops vpair_ethtool_ops = {
	.get_drvinfo		= vpair_get_drvinfo,
	.get_link		= vpair_get_link,
	.get_link_ksettings	= vpair_get_link_ksettings,
	.get_sset_count		= vpair_get_sset_count,
	.get_strings		= vpair_get_strings,
	.get_ethtool_stats	= vpair_get_ethtool_stats,
};

/* ------------------------------------------------------------------ */
/* net_device_ops                                                      */
/* ------------------------------------------------------------------ */

/* .ndo_start_xmit 的签名在 6.x 里是 netdev_tx_t (*)(struct sk_buff *, struct net_device *) */
static const struct net_device_ops vpair_netdev_ops = {
	.ndo_open		= vpair_open,
	.ndo_stop		= vpair_stop,
	.ndo_start_xmit		= vpair_start_xmit,
	.ndo_change_mtu		= vpair_change_mtu,
	.ndo_set_mac_address	= vpair_set_mac_address,
	.ndo_get_stats64	= vpair_get_stats64,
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
static void vpair_setup(struct net_device *dev)
{
	struct vpair_priv *p = netdev_priv(dev);

	ether_setup(dev);

	dev->netdev_ops = &vpair_netdev_ops;
	dev->ethtool_ops = &vpair_ethtool_ops;

	dev->min_mtu = 68;
	dev->max_mtu = 65535;

	/* 不要求硬件校验和 / SG：让协议栈走最普通的软件路径，便于观察 */
	dev->features &= ~(NETIF_F_CSUM_MASK | NETIF_F_SG);
	dev->features |= NETIF_F_LLTX;	/* 本驱动自己保证并发安全 */

	/* 虚拟网卡也有 MAC 地址：随机生成一个本地管理地址 */
	eth_hw_addr_random(dev);

	p->stats = netdev_alloc_pcpu_stats(struct vpair_pcpu_stats);
	if (!p->stats) {
		/* 这里不能返回错误，只能标记；probe 里会检查 */
		netdev_err(dev, "failed to alloc per-cpu stats\n");
	}

	skb_queue_head_init(&p->rxq);
	spin_lock_init(&p->lock);
}

/*
 * vpair_alloc_one —— 申请一张虚拟网卡（不注册）
 * @pair_idx: 第几对（用于 %d 展开成 vpair0a / vpair1a ...）
 * @name_fmt: 形如 "vpair%da"
 * @parent:   /sys/class/net/<name>/device 指向的父设备（平台设备）
 */
static struct net_device *vpair_alloc_one(struct device *parent, int pair_idx,
					  const char *name_fmt)
{
	struct net_device *dev;
	struct vpair_priv *p;

	dev = alloc_netdev_mqs(sizeof(struct vpair_priv), name_fmt,
			       NET_NAME_ENUM, vpair_setup, 1, 1);
	if (!dev)
		return NULL;

	p = netdev_priv(dev);
	if (!p->stats) {
		free_netdev(dev);
		return NULL;
	}

	/* 让 /sys/class/net/vpair0a/device 指向平台设备，方便 udev/sysfs 追踪 */
	SET_NETDEV_DEV(dev, parent);

	dev->priv_flags |= IFF_NO_QUEUE;	/* 不使用 qdisc 多队列，简化路径 */
	dev->needed_headroom = 0;

	/* 注册 NAPI：之后 ndo_open 里 napi_enable、对端 xmit 里 napi_schedule。
	 * 注意 6.1 主线把 weight 拆到了 netif_napi_add_weight()，
	 * netif_napi_add() 只剩 3 个参数（内部用 NAPI_POLL_WEIGHT）。
	 */
	netif_napi_add_weight(dev, &p->napi, vpair_poll, VPAIR_NAPI_WEIGHT);

	return dev;
}

/*
 * vpair_create_pair —— 创建一对 A/B 网卡，互相建立 peer 关系后注册
 *
 * 注意顺序：两张网卡都配置好、peer 指针指好之后才 register_netdev，
 * 否则协议栈可能在 A 刚注册时就用 A 发包，而 peer 还是 NULL。
 */
static int vpair_create_pair(struct device *parent, int pair_idx,
			     struct vpair_bundle *bundle)
{
	struct net_device *a, *b;
	struct vpair_priv *pa, *pb;
	u8 addr[ETH_ALEN];
	int err;

	a = vpair_alloc_one(parent, pair_idx, "vpair%da");
	if (!a)
		return -ENOMEM;

	b = vpair_alloc_one(parent, pair_idx, "vpair%db");
	if (!b) {
		free_netdev(a);
		return -ENOMEM;
	}

	pa = netdev_priv(a);
	pb = netdev_priv(b);
	pa->peer = b;
	pb->peer = a;

	/* 两张卡的 MAC 本来由 eth_hw_addr_random 随机生成；这里把 B 的
	 * 地址改成与 A 相邻，方便肉眼区分（真实网卡不需要这一步）。
	 */
	memcpy(addr, a->dev_addr, ETH_ALEN);
	addr[ETH_ALEN - 1] ^= 0x01;
	eth_hw_addr_set(b, addr);

	err = register_netdev(a);
	if (err) {
		free_netdev(b);
		free_netdev(a);
		return err;
	}

	err = register_netdev(b);
	if (err) {
		unregister_netdev(a);
		free_netdev(b);
		free_netdev(a);
		return err;
	}

	bundle->a = a;
	bundle->b = b;
	list_add_tail(&bundle->node, &vpair_bundles);

	netdev_info(a, "pair created: %s <-> %s\n", a->name, b->name);
	return 0;
}

static void vpair_destroy_pair(struct vpair_bundle *bundle)
{
	if (bundle->a)
		unregister_netdev(bundle->a);
	if (bundle->b)
		unregister_netdev(bundle->b);
	list_del(&bundle->node);

	if (bundle->a) {
		struct vpair_priv *p = netdev_priv(bundle->a);
		netif_napi_del(&p->napi);
		free_percpu(p->stats);
		free_netdev(bundle->a);
	}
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

	for (i = 0; i < n; i++) {
		struct vpair_bundle *bundle;

		bundle = devm_kzalloc(dev, sizeof(*bundle), GFP_KERNEL);
		if (!bundle) {
			err = -ENOMEM;
			goto err_destroy;
		}

		err = vpair_create_pair(dev, i, bundle);
		if (err) {
			dev_err(dev, "failed to create pair %d: %d\n", i, err);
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

static int vpair_remove(struct platform_device *pdev)
{
	struct vpair_bundle *bundle, *tmp;

	mutex_lock(&vpair_lock);
	list_for_each_entry_safe(bundle, tmp, &vpair_bundles, node) {
		vpair_destroy_pair(bundle);
	}
	mutex_unlock(&vpair_lock);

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
