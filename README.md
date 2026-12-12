# 泰山派 RK3566 Linux 驱动工程集

一个仓库收所有泰山派（TSPI 1M / RK3566）驱动开发工程：

- **`main` 分支**＝所有已完成工程的总集，GitHub 首页显示的就是它。
- 每个工程在**自己的分支**上开发，**写完一个合回 `main`**。

## 工程一览

| 工程 | 驱动模型 | 硬件 | 分支 | 说明 |
|---|---|---|---|---|
| [`gpio3a1/`](gpio3a1/README.md) | miscdevice | GPIO3_A1（板载） | `gpio3a1` | GPIO 字符驱动 + overlay + CLI |
| [`led8/`](led8/README.md) | 纯 cdev + platform | 虚拟 8 路调光板 | `led8` | 不依赖具体硬件，练字符设备骨架 |
| [`at24c02/`](at24c02/README.md) | i2c_driver + 裸 cdev | I2C EEPROM | `at24c02` | 自带 `i2c-stub` 假总线，无芯片可测 |
| [`w25q64/`](w25q64/README.md) | spi_driver + 裸 cdev | SPI NOR Flash | `w25q64` | 自带假 SPI 控制器 + C++ CLI |
| [`pwm_servo/`](pwm_servo/README.md) | pwm consumer + 裸 cdev | PWM 舵机 | `pwm_servo` | 频率/占空比可调，可用示波器看波形 |
| [`gpio_key/`](gpio_key/README.md) | platform + input 子系统 | GPIO3_A1 按键（杜邦线） | `gpio_key` | GPIO 中断 + evdev，学硬件主动推事件 |
| [`vadc/`](vadc/README.md) | IIO（iio_dev + trigger） | 纯软件模拟 | `vadc` | 虚拟 4 路 ADC + 1 路 DAC，学 IIO 框架与缓冲数据流 |
| [`rtc_sim/`](rtc_sim/README.md) | platform + RTC 子系统 | 纯软件模拟 | `rtc_sim` | 虚拟 RTC，学 rtc_class_ops 与核心自动建 cdev |
| [`wdt_sim/`](wdt_sim/README.md) | platform + watchdog 子系统 | 纯软件模拟 | `wdt_sim` | 虚拟看门狗，学 watchdog_ops / nowayout / WDIOC_* |
| [`vblk/`](vblk/README.md) | platform + blk-mq 块设备 | 纯软件模拟 | `vblk` | 虚拟 RAM 磁盘，学 blk-mq / gendisk / queue_rq |
| [`vloop/`](vloop/README.md) | blk-mq + vfs | 普通文件 | `vloop` | 文件后端的块设备（loop 风格），学异步 queue_rq / 页缓存 / 动态容量 |
| [`can0/`](can0/README.md) | can_priv + netdev（CAN 子系统） | 板载 CAN0（GPIO2_A1/A2） | `can0` | BSP 级 CAN 设备驱动，学 net_device/can_priv 装配与收发路径 |
| [`vpair/`](vpair/README.md) | platform + 网络子系统 | 纯软件虚拟网卡对 | `vpair` | 虚拟网卡对：net_device_ops / NAPI / skb 全流程，可 ping/tcpdump |
| [`vnet/`](vnet/README.md) | platform + 网络子系统 | 纯软件虚拟网卡对 | `vnet` | 教学精简版虚拟网卡对：对照字符设备学 net_device_ops / NAPI / skb |
| [`gmac1/`](gmac1/README.md) | platform + 网络子系统 + MDIO/PHY | 板载 GMAC1 + RTL8211F | `gmac1` | 真实硬件千兆网卡教学骨架：DMA 描述符环 / 硬中断 NAPI / MDIO / phylib |

每个工程目录**自包含**，结构完全一致：

```
<工程名>/
├── Makefile          # make / make dtb / make verify / make compdb
├── drivers/<工程>/    # 内核模块源码 + Kbuild
├── dts/              # overlay dts（必要时含整板 dts）
├── include/          # uapi 头文件
├── apps/             # 用户态命令行工具
├── scripts/          # 部署 / overlay 挂载 / 离线验证脚本
└── out/              # 构建产物（不入库）
```

## 编译环境

- SDK 源码在容器 `taishan-dev` 内 `/build/sdk`（**不在本仓库**）。
- 交叉工具链：`/build/sdk/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-gcc`
- 本仓库位于容器内 `/build/work`（ext4 卷，Windows 侧不直接可见）。

## 编译

全部 out-of-tree 构建，**不改 SDK 源码**：

```bash
cd /build/work/<工程名>
make            # 编出 ko + dtbo + cli 到 out/
make verify     # 用 fdtoverlay 离线校验 overlay，不需要板子
```

内核路径由各工程 Makefile 的 `KDIR` 指定，默认 `/build/sdk/kernel`。

## 分支模型

| 分支 | 内容 | 规则 |
|---|---|---|
| `main` | 所有已完成工程的合集 | 只通过合并前进（文档除外） |
| `<工程名>` | 只有该工程一个目录 | 开发时的主战场 |

```bash
# 开新工程
git checkout -b pwm_servo main
mkdir pwm_servo && cd pwm_servo && ...写代码...
git add pwm_servo && git commit -m "drv: ..."
git push -u origin pwm_servo

# 写完合回 main
git checkout main
git merge --no-ff pwm_servo -m "merge: 并入 pwm_servo 工程"
git push origin main
```

每个工程占独立子目录 → 合并时改动路径不相交，**不会冲突**。

> **小提示**：分支名和目录名同名，`git log gpio3a1` 会报
> `ambiguous argument`。加 `heads/` 前缀即可：`git log heads/gpio3a1`、`git rev-list --count heads/gpio3a1`；
> 或者用 `--` 明确后面是路径：`git log gpio3a1 -- gpio3a1/`。


## 推送

远端：`git@github.com:STMETO/Study-of-the-RK3566-Linux-Driver-for-the-Taishan-System.git`

```bash
git push origin main          # 推总集
git push origin <工程名>       # 推某条工程分支
/build/work/tools/sync.sh     # 一次推 main + 全部工程分支
```

认证用容器内 `/root/.ssh/id_ed25519_github`（公钥已登记 GitHub）。

## 历史说明

2026-11-29 从"一工程一独立仓库"重组为"一仓库多分支"：每个工程的历史用
`git filter-branch --tree-filter` 加了 `<工程名>/` 前缀，**提交哈希变了，但作者、日期、提交说明全部保留**。
重组前的完整备份：容器内 `/build/backup/work-before-unify-*.tgz`。

## 添加新工程

1. `git checkout -b <新工程> main`
2. 按上面的目录结构建 `<新工程>/`，Makefile 从现有工程复制后改名字
3. `git add <新工程> && git commit`
4. 完工后合并回 `main`
