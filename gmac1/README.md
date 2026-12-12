# gmac1 —— 泰山派 RK3566 板载千兆以太网驱动（DWMAC 4.20a 教学精简版）

> 定位：**真实硬件以太网 MAC + MDIO/PHY 教学骨架**。寄存器偏移、位定义、16 字节 DMA 描述符格式全部直接取自泰山派 RK3566 真实硬件（`ethernet@fe010000` / Synopsys DWMAC 4.20a + 外挂 `RTL8211F` PHY），刻意裁掉了多队列、SG/TSO、PTP、EEE、VLAN 等生产级复杂度，让你把注意力集中在**真实网卡驱动最核心的 5 块硬件机制**上。

---

## 1. 硬件对照（泰山派 RK3566 真实板卡）

| 硬件项 | 设备树真实值（`rk356x.dtsi` + `tspi-rk3566-gmac1-v10.dtsi`） |
| --- | --- |
| 控制器 | `gmac1: ethernet@fe010000`，寄存器窗口 `64 KiB`（Synopsys DWMAC 4.20a） |
| 中断 | `GIC_SPI 32`（`macirq`），高电平触发 |
| 时钟 | `stmmaceth`（125 MHz）、`aclk_mac`、`pclk_mac`、`mac_clk_rx/tx` 等 |
| MAC 复位 | `SRST_A_GMAC1`（`reset-names = "stmmaceth"`） |
| 外挂 PHY | Realtek `RTL8211F`（千兆 RGMII，挂在 `mdio1` 下 `phy@0`，PHY ID `0x001cc916`） |
| PHY 复位脚 | `GPIO0_C7`（低电平有效，拉低 20 ms 后等待 100 ms） |

---

## 2. 对比虚拟网卡（`vnet`），真实网卡驱动多了哪 5 块？

| 核心拼图 | 虚拟网卡 `vnet` | 真实硬件网卡 `gmac1`（本工程） |
| --- | --- | --- |
| 1. 硬件资源 (`probe`) | 无硬件 | `ioremap`、`platform_get_irq_byname`、`clk`、`reset`、PHY 复位 GPIO |
| 2. MDIO + PHY | 软件模拟载波 | `mii_bus` 读写 PHY 寄存器 + `of_phy_connect()` + `gmac1_adjust_link()` 写速率/双工到 `GMAC_CONFIG` |
| 3. DMA 描述符环 | 软件 `skb_queue_head` | `dma_alloc_coherent()` 申请 16B TX/RX 描述符环 + `dma_map_single()` + `dma_wmb()` + 尾指针门铃 |
| 4. 硬中断 + NAPI | 发包直接调 `napi_schedule` | `request_irq()` 硬中断 `gmac1_isr()` 清 W1C 状态 → 关 DMA 中断 → `napi_schedule_irqoff()` → poll 结束重开中断 |
| 5. RX 预填充 & TX 回收 | 队列直接移交 `skb` | `open` 预先填满 64 个空 RX `skb`；收包后立刻补新 `skb`；发完由 `tx_clean()` 异步解映射并释放 |

---

## 3. 目录结构

```text
gmac1/
├── Makefile                    # make / make W=1 / make dtb / make verify / make compdb
├── .clangd                     # clangd 跳转配置
├── .gitignore
├── README.md
├── include/
│   └── gmac1_regs.h            # DWMAC 4.20a 寄存器偏移、位掩码、16B DMA 描述符结构体
├── drivers/gmac1/
│   ├── Kbuild                  # obj-m := gmac1.o（通过 ccflags-y 引入 include/）
│   └── gmac1.c                 # 真实 MAC+DMA+MDIO+PHY+NAPI 教学驱动主体（全中文注释）
├── dts/
│   ├── gmac1-overlay.dts       # 基于板载 &gmac1 的教学 overlay（离线 verify 用）
│   └── tspi-rk3566-gmac1.dts   # 整板 dts 参考
├── apps/gmac1_cli/
│   └── gmac1_cli.c             # 网卡/PHY 诊断工具（info / stats / phy-dump / phy-read / phy-write）
├── scripts/
│   ├── verify_dtbo.sh          # fdtoverlay 合并基准 dtb 并断言 ethernet@fe010000 真实属性
│   ├── gen_compile_commands.sh # 生成 clangd 跳转数据库（驱动 + include + CLI）
│   ├── set_overlay.sh          # 参考挂载脚本（带安全保护，防止误断 eth0 SSH）
│   ├── install_to_board.sh     # 部署脚本
│   └── gmac1_test.sh           # 板端只读诊断脚本（直接读板上 eth0 的 RTL8211F PHY）
└── out/                        # 产物：gmac1.ko / gmac1.dtbo / gmac1_cli（不入库）
```

---

## 4. 推荐代码阅读顺序

1. 先读 `include/gmac1_regs.h`：建立 **MAC（0x0000）→ MTL（0x0D00）→ DMA（0x1000）** 三层硬件模型，看懂 16 字节 `struct gmac1_desc` 的 `OWN` 位交权机制。
2. 读 `drivers/gmac1/gmac1.c` 第 1~2 节：看 `struct gmac1_priv` 里的硬件资源字段、软件跟踪数组 `tx_bufs/rx_bufs` 与寄存器初始化顺序 `gmac1_hw_start()`。
3. 读第 3 节：看 `gmac1_mdio_read/write()` 如何通过 `GMAC_MDIO_ADDR/DATA` 读写外部 PHY，以及 `gmac1_adjust_link()` 如何把 PHY 协商结果回写到 MAC。
4. 读第 4、5、6 节：对照走通整条数据流：
   - 发包：`gmac1_start_xmit()` → `dma_map_single` → 填 TX 描述符 + `dma_wmb()` + 置 `TDES3_OWN` → 写 `DMA_CH0_TX_END_ADDR` 门铃 → 硬中断 `gmac1_isr()` → `gmac1_tx_clean()` 回收。
   - 收包：`gmac1_open()` 预填 RX 环 → 硬中断 `gmac1_isr()` 关中断并调 NAPI → `gmac1_rx_poll()` 检查 `RDES3_OWN=0` → `dma_unmap_single` → `eth_type_trans` + `napi_gro_receive` → 立刻 `gmac1_rx_refill_one()` 补新 `skb` → `napi_complete_done()` 重开中断。
5. 读 `apps/gmac1_cli/gmac1_cli.c`：看用户态如何通过 `SIOCETHTOOL` 和 `SIOCGMIIPHY/SIOCGMIIREG` 与驱动/PHY 交互。

---

## 5. 编译与离线验证（容器内 `/build/work/gmac1`）

```bash
make                        # 编译 out/gmac1.ko + out/gmac1.dtbo + out/gmac1_cli
make clean && make W=1      # 严格告警检查（应为 0 warning）
make verify                 # fdtoverlay 合并基准 dtb 并校验 ethernet@fe010000 节点
make compdb                 # 生成 compile_commands.json（支持 clangd 跨文件跳转）
make dtb                    # 备用：编译整板 dtb
```

---

## 6. 板端安全体验（不替换 `eth0`，不会断 SSH）

本驱动定位为教学代码，**无需在板上挂载 overlay 或替换原厂 `stmmac`**。你可以把编译好的 `out/gmac1_cli` 拷到板子上，直接观察现有 `eth0` 的真实硬件与 RTL8211F PHY：

```bash
gmac1_cli info eth0         # 查看驱动信息与 DMA 环长
gmac1_cli phy-dump eth0     # 通过 MDIO 实时读取板载 RTL8211F 的 0x00~0x05 寄存器
gmac1_cli stats eth0        # 查看收发计数与 ethtool 扩展统计
```
