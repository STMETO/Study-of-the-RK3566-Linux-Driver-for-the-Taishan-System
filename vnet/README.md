# vnet —— 教学用纯软件虚拟网卡对驱动（platform + net_device + NAPI）

一个专门面向**Linux 网络设备驱动初学者**的精简教学工程：加载模块后创建一对背靠背相连的虚拟以太网卡 `vnet0a` ↔ `vnet0b`，不依赖任何真实硬件，也不影响板子用于 SSH 的 `eth0`，可以在板端用 `ip`、`ping`、`tcpdump`、`ethtool` 跑通完整的网络协议栈。

代码全程配有详细中文注释，重点讲透**「字符设备驱动框架」与「网络设备驱动框架」的对应关系**以及网络收发主干流程。

---

## 1. 先看框架对照（从字符设备平滑过渡到网络设备）

| 你已学过的字符设备（`led8`） | 本工程网络设备（`vnet`） | 核心作用 |
|---|---|---|
| `platform_driver` + 设备树节点 | `platform_driver` + `work,vnet` | 设备树匹配，触发 `probe()` |
| `cdev_init()` + `cdev_add()` | `alloc_netdev()` + `register_netdev()` | 分配设备对象并注册进内核 |
| `dev_set_drvdata()` | `netdev_priv(ndev)` | 取回紧跟在 `net_device` 后的私有数据 |
| `struct file_operations` | `struct net_device_ops` | 内核回调操作表 |
| `.open` / `.release` | `.ndo_open` / `.ndo_stop` | 网卡 `up` / `down` 时开关队列与 NAPI |
| `.write` | `.ndo_start_xmit` | 发包：把协议栈传入的 `sk_buff` 发出去 |
| 中断/等待队列 + `.read` | **NAPI**（`napi_schedule` → `vnet_poll` → `napi_gro_receive`） | 收包：驱动主动把 `sk_buff` 推给协议栈 |
| `/dev/led8` + `open/ioctl` | `/sys/class/net/vnet0a` + `socket` ioctl / `ethtool` | 网络设备**没有 `/dev` 节点** |

## 2. 目录结构

```text
vnet/
├── Makefile                    # 交叉编译：ko / dtbo / dtb / cli / compdb / verify
├── .clangd                     # 剔除 GCC 专用编译选项，支持 VSCode clangd 跳转
├── .gitignore
├── README.md
├── drivers/vnet/
│   ├── Kbuild                  # obj-m := vnet.o
│   └── vnet.c                  # 驱动本体（详细中文注释）
├── dts/
│   ├── vnet-overlay.dts        # 设备树 overlay（挂载到根节点）
│   └── tspi-rk3566-vnet.dts    # 整板 dts（备用）
├── apps/vnet_cli/
│   └── vnet_cli.c              # 用户态管理工具（socket ioctl / ethtool / sysfs）
├── scripts/
│   ├── verify_dtbo.sh          # fdtoverlay 合并基准 dtb 并断言节点属性
│   ├── gen_compile_commands.sh # 生成 clangd 编译数据库
│   ├── set_overlay.sh          # 板端挂载 overlay 到 ubootEnv.txt
│   ├── install_to_board.sh     # scp 一键部署到板端
│   └── vnet_test.sh            # 板端自动化功能验证脚本
└── out/                        # 产物目录：vnet.ko / vnet.dtbo / vnet_cli（不入库）
```

## 3. 推荐代码阅读顺序

1. 先读 `drivers/vnet/vnet.c` 文件头注释（对照表 + 11 步收发数据流）。
2. 看第 1 节结构体：`vnet_pcpu_stats` → `vnet_priv` → `vnet_pair` → `vnet_plat_data`。
3. 看第 4 节 `vnet_netdev_ops`：`vnet_open` → `vnet_start_xmit` → `vnet_stop` → `vnet_get_stats64`。
4. 看第 3 节 `vnet_poll()`：理解 NAPI `budget`、流控唤醒与 `napi_complete_done()`。
5. 看第 6、7 节：理解 `alloc_netdev` / `register_netdev` 的创建与防 UAF 卸载顺序，以及 `platform_driver` + 设备树兜底逻辑。
6. 最后读 `apps/vnet_cli/vnet_cli.c`：看用户态怎么用 `socket` + `struct ifreq` 调 `SIOCGIFFLAGS` / `SIOCSIFMTU` / `SIOCETHTOOL`。

## 4. 编译与离线验证（容器内 `/build/work/vnet`）

```bash
make            # 编译出 out/vnet.ko + out/vnet.dtbo + out/vnet_cli
make clean && make W=1   # 严格告警检查（应为 0 warning）
make verify     # fdtoverlay 合并基准 dtb 并校验 vnet 节点 7 项断言
make compdb     # 生成 compile_commands.json（驱动与 CLI 均可 clangd 跳转）
make dtb        # 备用：编译整板 dtb
```

## 5. 板端部署与实验步骤

```bash
# 1. 部署到开发板
BOARD=root@192.168.1.100 ./scripts/install_to_board.sh

# 2. 登录板子，加载驱动（二选一）
# 方式 A：免重启直接加载（自动创建兜底 platform_device）
insmod /root/vnet/vnet.ko pairs=1
# 方式 B：走完整设备树链路（挂载 overlay 后重启）
/root/vnet/set_overlay.sh && reboot

# 3. 一键自动测试
/root/vnet/vnet_test.sh
```

手工体验每一步：

```bash
# 观察初始状态（两张卡都是 DOWN，LINK=no）
vnet_cli list

# 只拉起 vnet0a：注意此时对端未 UP，LINK 仍为 no（模拟网线另一头没插）
vnet_cli up vnet0a
vnet_cli show vnet0a

# 再拉起 vnet0b：两端立刻同时变为 LINK=yes（LOWER_UP）
vnet_cli up vnet0b
vnet_cli show vnet0a

# 配 IP 并 ping（推荐用 netns 把 vnet0b 放到独立网络命名空间，避免本机回环短路）
ip netns add vnet_ns
ip link set vnet0b netns vnet_ns
ip addr add 10.66.0.1/24 dev vnet0a
ip -n vnet_ns link set vnet0b up
ip -n vnet_ns addr add 10.66.0.2/24 dev vnet0b

ping -c 4 10.66.0.2

# 观察收发统计与驱动内部 NAPI 调度次数
vnet_cli stats vnet0a
ip netns exec vnet_ns vnet_cli stats vnet0b

# 修改 MTU 验证 ndo_change_mtu
vnet_cli mtu vnet0a 9000
vnet_cli show vnet0a

# 清理命名空间并卸载模块
ip netns del vnet_ns
rmmod vnet
```
