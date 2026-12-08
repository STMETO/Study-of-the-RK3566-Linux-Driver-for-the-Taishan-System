# vpair —— 纯软件虚拟网卡对（net_device_ops / NAPI / skb 全流程）

一个**不接任何硬件**的虚拟网卡驱动：一次 `insmod` 创建一对网卡 `vpair0a` / `vpair0b`，
两张卡用 `peer` 指针互指，从一张卡发出的包直接进另一张卡的 NAPI 接收队列，
于是可以在板端用 `ping`、`tcpdump`、`iperf3`、`ip netns` 真实地跑通整个网络协议栈。

它和 veth / dummy / loopback 属于同一类"软件网卡"，目的不是造轮子，而是把
**真实网卡驱动（如板子的 gmac1 + RTL8211F）里的 net_device_ops、NAPI、skb 生命周期**
用最短的代码完整走一遍。

## 1. 问题与思路

- 板子上唯一的真实网卡 `eth0`（gmac1，DWMAC + RTL8211F PHY）就是 SSH 的生命线，
  重写/替换它的驱动会立刻断掉连接，不适合当练习场。
- 但网络驱动该学的东西（`ndo_open/stop`、`ndo_start_xmit`、NAPI `poll`、
  `napi_gro_receive`、`ndo_get_stats64`、ethtool、`netif_stop/wake_queue`、
  MAC 地址、MTU）在虚拟网卡上一模一样，只是把"写硬件寄存器 / 操作 DMA ring"
  换成"把 skb 塞进对端的队列"。
- 对比：`torvalds/linux/drivers/net/veth.c` 是同一个骨架的"工业版"
  （支持多队列、XDP、分散聚合），本驱动是它的教学精简版。

## 2. 目录结构

```
vpair/
├── Makefile                 # 交叉编译：kernel module / dtbo / dtb / cli / compdb / verify
├── .clangd                  # clangd 去掉内核 GCC 专用编译选项
├── .gitignore
├── README.md
├── drivers/vpair/
│   ├── Kbuild               # obj-m := vpair.o
│   └── vpair.c              # 驱动本体（~750 行，中文注释）
├── dts/
│   ├── vpair-overlay.dts    # 运行时 overlay（推荐）
│   └── tspi-rk3566-vpair.dts# 整板 dts（备用）
├── apps/vpair_cli/
│   └── vpair_cli.c          # 用户态管理工具（静态链接 arm64）
├── scripts/
│   ├── verify_dtbo.sh       # overlays 合并 + 7 项断言
│   ├── gen_compile_commands.sh
│   ├── set_overlay.sh
│   ├── install_to_board.sh
│   └── vpair_test.sh        # 板端自动测试
└── out/                     # 编译产物（不入库）
```

## 3. 编译与验证

```bash
make                 # vpair.ko + vpair.dtbo + vpair_cli
make W=1             # 严格告警（应为 0 warning）
make dtb             # 整板 dtb
make compdb          # 生成 compile_commands.json（clangd 跳转）
make verify          # fdtoverlay 合并 + dtc 反编译 + 断言
make clean
```

`verify` 的 7 项断言：节点名 `vpair`、`compatible = "work,vpair"`、
`pairs = <1>`、`status = "okay"`、无 `reg`、无 `interrupts`、无 `pinctrl-0`。

## 4. 部署

```bash
# 主机上（板子已开机、SSH 可达）
BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
ssh root@192.168.1.100
cd /root/vpair && ./set_overlay.sh          # 开机自动挂 overlay
reboot                                       # 重启后 /sys/class/net 出现 vpair0a/0b
# 或者不重启，直接 insmod（驱动同时支持无设备树自动建 platform_device）
insmod vpair.ko pairs=2
```

## 5. 板端测试

```bash
./vpair_test.sh       # 自动执行下面的步骤
```

手工测试：

```bash
vpair list                       # 列出 vpair* 网卡
ip link set vpair0a up
ip link set vpair0b up
ip addr add 10.9.9.1/24 dev vpair0a
ip addr add 10.9.9.2/24 dev vpair0b
ping -c 3 10.9.9.2               # A -> B，本机内回环，秒级
# 观察计数：xmit 的包应该等于对端 rx 的包，可能多一个（探测/ICMP 重复）
vpair stats vpair0a
vpair stats vpair0b
# tcpdump 能看到真实的两跳流量
tcpdump -i vpair0a -n icmp &
ping -c 5 10.9.9.2
# 速率（iperf3 需要板端有该工具；没有就 dd + nc 也行）
ip netns add ns1 && ip link set vpair0b netns ns1   # 练习 netns 隔离
```

`link` / `show` 用的是标准 ioctl（`SIOCETHTOOL` / `SIOCGIFFLAGS`），
和 `ethtool vpair0a`、`ip link show` 看到的信息一致。

## 6. 接口

| 层 | 接口 | 说明 |
| --- | --- | --- |
| 用户态 | `/dev` 无；`/sys/class/net/vpair*` | 网卡靠 sysfs 暴露，不搞字符设备 |
| ioctl | `SIOCGIFFLAGS` / `SIOCSIFFLAGS` | up/down（`vpair_cli up/down`） |
| ioctl | `SIOCSIFMTU` / `SIOCGIFMTU` | 改 MTU（68 ~ 65535） |
| ioctl | `SIOCETHTOOL` + `ETHTOOL_GDRVINFO` / `GLINK` | 驱动信息与链路状态 |
| 内核 | `ndo_open` / `ndo_stop` | `napi_enable/disable` + `netif_start/stop_queue` |
| 内核 | `ndo_start_xmit` | A 的包塞进 B 的 `rxq` 并 `napi_schedule(B)` |
| 内核 | `ndo_get_stats64` | 逐 CPU 汇总 `rx/tx packets/bytes/dropped` |
| 内核 | `napi_poll` | 从 `rxq` 取出 skb → `napi_gro_receive` |

## 7. 设备树属性

```dts
&{/} {
	vpair {
		compatible  = "work,vpair";
		pairs       = <1>;        /* 创建几对网卡：1~8 */
		status      = "okay";
	};
};
```

- 不需要地址、时钟、中断、引脚——这是"平台设备 + 字符设备之外"的第 4 种典型：
  **平台设备 + 网络子系统**。
- `pairs` 缺省时取模块参数 `pairs`（默认 1）。

## 8. 关键实现点（对应真实网卡）

| 虚拟网卡 vpair | 真实网卡（gmac1 / RTL8211F） |
| --- | --- |
| `peer` 指针 | 网卡 MAC 控制器 + PHY + 双绞线 |
| `rxq`（skb_queue） | RX DMA 描述符环 + 硬件 RX FIFO |
| `napi_schedule` | 硬件中断 → 软中断 |
| `napi_poll` 里 `skb_dequeue` | `dma_unmap` + 从 ring 取包 |
| `napi_gro_receive` | 驱动把包交给协议栈（`netif_receive_skb` 系） |
| `vpair_start_xmit` 里 `kfree_skb` | 写 TX 描述符 + 启动 DMA |
| `netif_stop_queue` / `netif_wake_queue` | TX ring 满 / 有空间时反压协议栈 |
| `eth_hw_addr_random` | 从 OTP / eFuse 读 MAC |
| `ndo_get_stats64` | 读 MAC 统计寄存器 |

## 9. 与前几个工程的差异

- 前 10 个工程是"字符设备 / 块设备 / CAN 网络设备"的**子系统练习**；
  vpair 是第一个**纯软件、不碰寄存器**的网卡，重点全在 `net_device` 生命周期与数据路径。
- 没有 `include/vpair_uapi.h`：用户态只走标准 socket/ioctl，不需要自定义 ioctl 号。
- 是**唯一能在一台机器内部跑通 ping/tcpdump/netns** 的工程。

## 10. 代码跳转（clangd）

```bash
make compdb      # 生成 compile_commands.json（已 gitignore）
code .           # VSCode + clangd 打开即可跳转
```

- 驱动记录用 `V=1` 抓取真实内核编译命令，CLI 记录用交叉 gcc。
- `.clangd` 会去掉 `-mabi=lp64` 等 clang 不认的选项。
- 如果跳转失效：先确认 `compile_commands.json` 在项目根（`ls`），
  再执行 clangd 的 "Restart language server"。
