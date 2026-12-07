# can0 —— RK3568 板载 CAN0 设备驱动（经典 CAN，BSP 学习版）

> 目标：**只学 BSP 设备驱动层**。寄存器操作照抄原厂 `rockchip_canfd.c`，
> 我们写的部分是 Linux 网络设备 / CAN 子系统的装配与收发路径。
> 不做 CANFD、不做控制器时序研究、不依赖收发器（用控制器内部回环验证）。

---

## 1. 这是什么 / 为什么不是字符设备

CAN 在 Linux 里是**网络设备**，不是字符设备：

| | 字符设备工程（led8/at24c02/vblk…） | 本工程 |
|---|---|---|
| 注册 | `cdev_add` + `class_create` + `device_create` | `alloc_candev` + `register_candev` |
| 设备节点 | `/dev/xxx` | 无，只有网卡 `can0` |
| 读写 | `file_operations` | `net_device_ops.ndo_start_xmit` + 中断收包 |
| 配置 | `unlocked_ioctl` | `ip link set can0 type can …`（netlink） |
| 用户态 | `open/ioctl` | `socket(PF_CAN, SOCK_RAW, CAN_RAW)` |
| 状态 | sysfs class 属性 | `/sys/class/net/can0/…` + `ethtool` |

驱动里的核心结构只有两个：

```c
struct can_priv  can;   /* 放在私有结构体第一位 */
struct net_device *ndev /* CAN 子系统/网络栈眼里的"网卡" */
```

## 2. 硬件

| 项 | 值 |
|---|---|
| 控制器 | `can@fe570000`，`rockchip,rk3568-can-2.0`，寄存器窗口 4 KiB |
| 时钟 | `baudclk`（150 MHz）+ `apb_pclk` |
| 复位 | `can`、`can-apb` |
| 中断 | GIC SPI 1，电平高 |
| 引脚 | `can0m1`：TX=`GPIO2_A1`、RX=`GPIO2_A2`（都 mux 4） |
| 收发器 | 板上没有；**只做内部 loopback，不接线也能验证** |
| 坑 | `can1m1` 的 RX/TX = `GPIO4_C2/GPIO4_C3`，和 SPI3 的 CLK/MOSI 冲突；`can2` 引脚也被复用 |

板级 `tspi-rk3566-core-v10.dtsi` 已经把 `&can0` 的时钟、pinctrl 写好，但
`status = "disabled"`；所以工程只需要一个"打开状态"的 overlay。

## 3. 目录结构

```
can0/
├── Makefile                     # ko / dtbo / dtb / cli / compdb / verify
├── .clangd  .gitignore
├── drivers/can0/
│   ├── can0.c                   # 驱动主体（~700 行，逐段中文注释）
│   └── Kbuild                   # obj-m := can0.o
├── dts/
│   ├── can0-overlay.dts         # fragment: target=<&can0>, status="okay"
│   └── tspi-rk3566-can0.dts     # 备用整颗 dts
├── apps/can0_cli/can0_cli.c     # SocketCAN 工具：info/send/recv/loop/stats
└── scripts/
    ├── verify_dtbo.sh           # fdtoverlay 离线校验
    ├── gen_compile_commands.sh  # clangd 跳转
    ├── set_overlay.sh           # 板端挂 overlay
    ├── install_to_board.sh      # scp 部署
    └── can0_test.sh             # 板端一键回环自测
```

## 4. 编译与验证（容器里）

```bash
make            # out/can0.ko + out/can0.dtbo + out/can0_cli
make W=1        # 严格警告（应 0 warning）
make verify     # fdtoverlay 合并基准 dtb，断言 can@fe570000 已 okay
make dtb        # 备用：整颗 dtb
make compdb     # 生成 compile_commands.json（clangd 跳转）
make clean
```

`make verify` 的 7 条断言：

1. 节点 `can@fe570000` 存在；
2. `compatible = "rockchip,rk3568-can-2.0"`；
3. `status = "okay"`（overlay 生效）；
4. `reg = <0x0 0xfe570000 0x0 0x1000>` 保留；
5. `clock-names = "baudclk", "apbclk"` 保留；
6. `interrupts` 保留；
7. `pinctrl-0`（can0m1 引脚）保留。

## 5. 部署到板子

```bash
BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
```

板上：

```bash
cd /root/can0
./scripts/set_overlay.sh && reboot     # must：驱动依赖 DT 里的 reg/clocks/interrupts
```

## 6. 板端测试（回环，不需要收发器）

```bash
insmod can0.ko
ip link set can0 type can bitrate 500000 loopback on
ip link set can0 up

can0_cli info
can0_cli send 123#1122334455667788
can0_cli recv --count 1 --timeout 2000
can0_cli loop --count 5
ip -s -d link show can0

ip link set can0 down
rmmod can0
```

或者直接 `./scripts/can0_test.sh`。

> 没有硬件回环也至少能验证"驱动加载 / netdev 注册 / 配置回调 / 发送路径"；
> 回环收不到时看 `dmesg` 里的错误中断与 ERR_CODE 打印。

## 7. 代码导读（按调用顺序）

1. **probe**（`rk_can0_probe`）：`alloc_candev(sizeof(*priv), 1)`
   → `devm_platform_ioremap_resource` → 时钟/复位/中断 → 填 `can_priv`
   （`clock.freq`、`bittiming_const`、`do_set_bittiming`、`do_set_mode`、
   `do_get_berr_counter`、`ctrlmode_supported`）→ `register_candev`。
2. **配置**：`ip link set can0 type can bitrate 500000` 由 CAN 子系统算出
   `bittiming`，然后回调 `rk_can0_set_bittiming()` 写 `CAN_NBTP`。
3. **open**：`ndo_open` → `open_candev()` → `rk_can0_start()`（复位模式 →
   过滤器全开 → RX FIFO 使能 → 模式位 → 位定时 → `WORK_MODE`）→
   `napi_enable` → `netif_start_queue`。
4. **发送**：`ndo_start_xmit` → 校验 → `netif_stop_queue` → 写 `TXID/TXFIC/
   TXDAT` → `can_put_echo_skb` → 置 `MODE.SPACE_RX` → `CMD.TX0_REQ`。
5. **发送完成**：`rk_can0_irq` 里 `TX_FINISH_INT` → 等 `CMD` 清位 →
   `can_get_echo_skb` → 统计 → `netif_wake_queue`。
6. **接收**：`RX_FINISH_INT` → 屏蔽 RX 中断 → `napi_schedule` →
   `rk_can0_rx_poll` 里按 FIFO 计数逐帧读 `RXFIC/RXID/RXTS/RXDAT` →
   `alloc_can_skb` → `netif_rx`。
7. **错误/重启**：`BUS_OFF_INT` → 置 `CAN_STATE_BUS_OFF` 并停队列；
   用户 `ip link set can0 type can restart` → `rk_can0_set_mode(CAN_MODE_START)`
   → 重新 `rk_can0_start()`。

## 8. 和原厂 `rockchip_canfd.c` 的差异（刻意的简化）

| 原厂 | 本工程 | 原因 |
|---|---|---|
| CANFD（DBTP/TDCR/BRS/FDF） | 不做，`mtu` 固定 `CAN_MTU` | 学习经典 CAN 架构 |
| TX1 双帧 workaround（扩展帧） | 单帧直发 | 否则代码量翻倍且与学习目标无关 |
| `tx_err_delay_work`（no-ACK 重发） | 不做 | 交给 CAN 子系统错误计数 |
| runtime PM / system PM | probe 使能时钟、remove 关闭 | 减少无关代码 |
| `napi` 只用于 V2 控制器 | 统一用 NAPI | 两种硬件都能跑 |

## 9. 常见坑

- **overlay 不生效**：`/proc/device-tree/can@fe570000/status` 不是 `okay`，
  `insmod` 后 `can0` 不会出现（probe 因为 no compatible device 直接不触发）。
- **bitrate 配错**：`brp_inc=2`，非法 brp 会被 `rk_can0_set_bittiming` 打回。
- **can1 别开**：引脚和 SPI3 冲突。
- **loopback** 要求 `ip link set can0 type can … loopback on` 后再 `up`。
- **实时性**：`cansend`/本工具发的帧进入 qdisc，回环测试偶发丢帧先看统计。

## 10. clangd 跳转

```bash
make compdb          # 生成 compile_commands.json
clangd --check=drivers/can0/can0.c
clangd --check=apps/can0_cli/can0_cli.c
```

两条都应 `All checks completed, 0 errors`。`.clangd` 里 `Remove:` 的那 10 个
参数是 clangd 不认识的 GCC 内核专用选项，删掉它们解析才不报错。
