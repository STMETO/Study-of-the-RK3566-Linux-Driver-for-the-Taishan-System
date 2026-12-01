# rtc_sim：虚拟 RTC 驱动（platform + rtc_class_ops）

> 本工程是「RTC 子系统」的练习工程：板子上的真实 RTC 在 RK809 PMIC 内部，
> 已被 `rtc-rk808` 驱动占用，没法再写第二个。于是我们用一个**纯软件模拟**
> 的 RTC 设备，把 RTC 子系统的完整链路跑一遍：
> `platform_driver` → `rtc_class_ops` → RTC 核心 → `/dev/rtcN` + sysfs + `/proc/driver/rtc`。

---

## 1. 问题与背景

### 1.1 板载 RTC 在哪里

泰山派（RK3566）没有 SoC 内置 RTC，时间来自 **RK809 PMIC 内部的 RTC**：

| 项目 | 内容 |
| --- | --- |
| 硬件 | RK809 PMIC，I2C 地址 `0x20` |
| MFD | `drivers/mfd/rk808.c` 注册 cell `rk808-rtc` |
| 驱动 | `drivers/rtc/rtc-rk808.c`（platform driver，`.name = "rk808-rtc"`） |
| 设备节点 | 开机即有 `/dev/rtc0` |
| 系统时间 | `CONFIG_RTC_HCTOSYS=y`，启动时用 rtc0 初始化系统时间 |

### 1.2 为什么不能直接写 RK809 的 RTC 驱动

- I2C 地址 `0x20` 已被 rk808 MFD 占用，一个地址只能有一个 driver；
- RTC platform 设备 `rk808-rtc` 也已经注册，`driver_register` 会因匹配冲突失败；
- 就算强行 unregister 原驱动再注册自己的，也会破坏 PMIC 的关机/休眠链路。

### 1.3 所以本工程做什么

写一个**虚拟 RTC**：

- 时间 = 模块加载那一刻的墙上时间 + 单调时钟流逝量（可选 drift_ppm 模拟走时误差）；
- 闹钟用 hrtimer 模拟，到点通过 `rtc_update_irq()` 上报；
- 完整实现 `read_time / set_time / read_alarm / set_alarm / alarm_irq_enable` 五个回调；
- 因为 RTC 是**子系统化**设备，`/dev/rtcN`、ioctl 分发、sysfs、`/proc/driver/rtc`
  全部由内核 RTC 核心自动创建，驱动里**一行 cdev 代码都没有**。

与 led8 / at24c02 / w25q64 手写 cdev 的对比，正是本工程的学习重点。

---

## 2. 目录结构

```
rtc_sim/
├── Makefile                        # 编译驱动 / dtbo / CLI / 整颗 dtb
├── .clangd                         # clangd 过滤内核不认识的编译参数
├── .gitignore
├── include/
│   └── rtc_sim_uapi.h              # 驱动与 CLI 共享的常量（不是 ioctl 定义！）
├── drivers/
│   └── rtc_sim/
│       ├── rtc_sim.c               # 驱动主体：platform_driver + rtc_class_ops
│       └── Kbuild                  # obj-m := rtc_sim.o
├── dts/
│   ├── rtc_sim-overlay.dts         # overlay 版（target-path = "/"）
│   └── tspi-rk3566-rtc-sim.dts     # 整颗 dts 版（include 板级 dts 后追加节点）
├── apps/
│   └── rtc_sim_cli/
│       └── rtc_sim_cli.c           # 用户态 CLI：标准 RTC ioctl + sysfs
└── scripts/
    ├── verify_dtbo.sh              # 离线校验 overlay（6 项断言）
    ├── gen_compile_commands.sh     # 生成 clangd 用的 compile_commands.json
    ├── set_overlay.sh              # 写 /boot/ubootEnv.txt 的 overlays=
    ├── install_to_board.sh         # 推到板子
    └── rtc_test.sh                 # 板端一键测试
```

---

## 3. 编译与验证

```bash
cd /build/work/rtc_sim

make                # 三个产物：out/rtc_sim.ko、out/rtc_sim.dtbo、out/rtc_sim_cli
make dtb            # 整颗 dtb：out/tspi-rk3566-rtc-sim.dtb
make verify         # fdtoverlay 合并到基准 dtb 后反编译，做 6 项断言
make compdb         # 生成 compile_commands.json（clangd 跳转用）
make clean          # 清理 build/ 与 out/
```

`make verify` 的 6 项断言（本工程特有的**反向断言**）：

1. 节点名没有 `@地址`（无 reg 的纯平台设备）；
2. `compatible = "work,rtc-sim"`；
3. `status = "okay"`；
4. **没有 `reg` 属性**；
5. **没有 `pinctrl-0`**；
6. **没有 `interrupts`**。

后三项是"否定性检查"：虚拟设备不占地址、不占引脚、不占中断线，
如果哪天误加了这些属性，说明设备树写错了。

---

## 4. 部署到板子

```bash
# 1. 推送 ko / dtbo / CLI 到板子（默认 root@192.168.1.100）
./scripts/install_to_board.sh root@192.168.1.100

# 2. 板子上把 dtbo 写进 uboot 的环境变量（幂等，会备份 .bak）
./scripts/set_overlay.sh            # 板端执行，追加 rtc_sim.dtbo

# 3. 重启，让 U-Boot 应用 overlay
reboot

# 4. 加载驱动
insmod /root/rtc_sim/rtc_sim.ko
```

> 注意：overlay 里的 `compatible` 和驱动 `of_match_table` 必须一致，
> 否则 insmod 后 probe 不会执行。

---

## 5. 板端测试

### 5.1 一键测试

```bash
sh /root/rtc_sim/rtc_test.sh
```

脚本依次做：

1. `insmod` 驱动；
2. 扫 `/sys/class/rtc/rtc*/name`，找到名字含 `rtc-sim` 的那个（通常是 `/dev/rtc1`）；
3. 读时间 → 设置 `2026-01-01 08:30:00` → 回读确认；
4. 设 5 秒后的闹钟 → `watch --count 1` 等 RTC_AF 事件；
5. 打开 UIE → `watch --count 3` 收 3 个 1Hz 的 RTC_UF 事件；
6. 与真实的 `/dev/rtc0` 对照（`cat name/time`、`hwclock -r -f /dev/rtc0`）；
7. `rmmod`。

### 5.2 手动验证

```bash
# 基本信息
rtc_sim info

# 读 / 写时间（标准 RTC_RD_TIME / RTC_SET_TIME）
rtc_sim get
rtc_sim set 2026-01-01 08:30:00
rtc_sim get

# 闹钟
rtc_sim alarm set +5
rtc_sim alarm show
rtc_sim aie on
rtc_sim watch --count 1

# 1Hz 更新中断
rtc_sim uie on
rtc_sim watch --count 3
rtc_sim uie off

# sysfs
cat /sys/class/rtc/rtc1/name          # rtc-sim rtc-sim
cat /sys/class/rtc/rtc1/date
cat /sys/class/rtc/rtc1/since_epoch
cat /sys/class/rtc/rtc1/wakealarm

# proc
cat /proc/driver/rtc

# 与真实 RTC 对照
hwclock -r -f /dev/rtc0
```

### 5.3 观察点

| 位置 | 应该看到 |
| --- | --- |
| `dmesg` | probe 打印 base/range，remove 打印统计 |
| `/proc/devices` | `rtc` 主设备号（核心注册，不是我们的） |
| `/sys/class/rtc/rtc1/` | name/date/time/since_epoch/wakealarm/range/max_user_freq |
| `/proc/interrupts` | 不会出现我们的设备（没有硬件中断） |
| `/proc/driver/rtc` | 由 `rtc_proc_add_device()` 自动生成一行 |

---

## 6. 接口表

### 6.1 字符设备 `/dev/rtcN`

| 操作 | 语义 |
| --- | --- |
| `ioctl(RTC_RD_TIME)` | 读时间（`struct rtc_time`） |
| `ioctl(RTC_SET_TIME)` | 设时间 |
| `ioctl(RTC_ALM_READ/SET)` | 读/设闹钟（旧接口，不带 enabled 位） |
| `ioctl(RTC_WKALM_RD/SET)` | 读/设闹钟（新接口，含 enabled/pending） |
| `ioctl(RTC_AIE_ON/OFF)` | 闹钟中断开关 → `alarm_irq_enable` |
| `ioctl(RTC_UIE_ON/OFF)` | 1Hz 更新中断开关（**核心实现**，见第 8 节） |
| `read()` | 读事件：`unsigned long`，位定义 `RTC_IRQF/RTC_AF/RTC_UF` |
| `poll()` | 等事件可读 |

### 6.2 sysfs

| 属性 | 说明 |
| --- | --- |
| `name` | `"rtc-sim rtc-sim"`（核心用 `dev_driver_string` + `dev_name` 拼的） |
| `date` / `time` | 核心调用 `read_time` 得到 |
| `since_epoch` | 同上，转成 epoch 秒 |
| `wakealarm` | 读写闹钟，写 `0` 表示清除 |
| `range` | `2000-01-01 ~ 2099-12-31`（来自 `range_min/max`） |
| `max_user_freq` | 核心默认 |
| `base_epoch` | 本工程自定义：模块加载时的基准时间（只读） |
| `drift_ppm` | 本工程自定义：走时漂移，单位 ppm，可写 |

### 6.3 CLI 命令

```
rtc_sim list
rtc_sim info
rtc_sim get
rtc_sim set <YYYY-MM-DD HH:MM:SS | @epoch>
rtc_sim sync          # 系统时间 -> RTC
rtc_sim sys           # RTC -> 系统时间（需 root）
rtc_sim alarm show|set <+秒|@epoch|时间>|clear
rtc_sim aie on|off
rtc_sim uie on|off
rtc_sim watch [--count N] [--seconds N]
rtc_sim wakealarm show|+秒|epoch|clear
```

CLI 默认按 sysfs 的 `name` 自动找设备；也可以用 `--dev /dev/rtcN` 指定。

---

## 7. 设备树

```dts
rtc_sim: rtc-sim {
    compatible = "work,rtc-sim";
    status = "okay";
};
```

只有两个属性。没有 `reg`（不占地址）、没有 `pinctrl`（不占引脚）、
没有 `interrupts`（没有硬件中断）——这是"平台设备 + 子系统"型驱动的典型形态。

| 属性 | 作用 |
| --- | --- |
| `compatible` | 与驱动 `of_match_table` 匹配，决定 probe |
| `status` | `okay` 才创建平台设备 |

驱动还支持一个模块参数：

```bash
insmod rtc_sim.ko start_epoch=1767227400   # 指定初始时间（默认取当前系统时间）
```

---

## 8. 四个关键点

### 8.1 cdev 是核心建的，驱动不建

`__devm_rtc_register_device()`（`drivers/rtc/class.c:389`）里做了：

- `cdev_device_add(&rtc->char_dev, &rtc->dev)` → 才有 `/dev/rtcN`；
- `rtc_proc_add_device()` → 才有 `/proc/driver/rtc`；
- `rtc_hctosys()` → 开机同步系统时间。

驱动只需提供 `rtc_class_ops`。这就是 input / IIO / RTC 这类"子系统化"驱动的写法，
和 led8 那种自己 `cdev_init` + `device_create` 的裸字符设备完全不同。

### 8.2 闹钟用 hrtimer 模拟

`set_alarm` 里把 `rtc_time` 换算成相对现在的纳秒数，`hrtimer_start()`；
到点回调里 `rtc_update_irq(rtc, 1, RTC_IRQF | RTC_AF)` 上报。

**死锁陷阱**：回调里绝对不能拿 `priv->lock`，因为 `set_alarm` 是持锁调用
`hrtimer_cancel()` 的——如果回调也抢同一把锁，就是经典的自死锁。

回调只置 `enabled = 0` 并上报事件，加锁的事留给调用者。

### 8.3 UIE（1Hz 更新中断）不用驱动实现

内核 RTC 核心（`interface.c`）在 `RTC_UIE_ON` 时：

1. 要求设备有 `RTC_FEATURE_UPDATE_INTERRUPT` 和 `RTC_FEATURE_ALARM`；
2. 起一个 1 秒周期的 `uie_rtctimer`；
3. 每次到期产生 `RTC_UF`，并用 `__rtc_set_alarm()` 把"下一次 tick"
   通过我们驱动的 `set_alarm` 重新排进去。

所以只要 `set_alarm` / `alarm_irq_enable` 写对了，UIE 自动可用。

### 8.4 时间基准

```
now = base_epoch + (monotonic_now - base_ktime) / 1e9 + drift
```

`set_time` 会把 `base_epoch` 和 `base_ktime` 一起重置，保证"设完之后从这里开始走"。
`drift_ppm` 用来模拟晶振误差（±100000 ppm，即 ±10%）。

---

## 9. 与前几个工程的差异

| 维度 | led8 / at24c02 / w25q64 | gpio_key | vadc | rtc_sim |
| --- | --- | --- | --- | --- |
| 总线 | platform / I2C / SPI | platform | platform | platform |
| 设备节点 | 驱动自己 cdev_init | input 核心建 | IIO 核心建 | **RTC 核心建** |
| 用户接口 | 自定义 ioctl | evdev + sysfs | sysfs + buffer | **标准 RTC ioctl + sysfs** |
| 中断 | 无 | GPIO 中断 | hrtimer 触发 | hrtimer 闹钟 |
| 时间/事件 | 无 | 按键事件 | 采样数据 | 时间 + 闹钟事件 |

---

## 10. clangd 跳转

```bash
make compdb        # 生成 compile_commands.json
```

生成后 VSCode 里执行 `clangd: Restart language server`，
`rtc_sim.c` / `rtc_sim_cli.c` 里的 `rtc_class_ops`、`rtc_update_irq` 等
都能跳转到 `/build/sdk/kernel` 的头文件。

> **跳转失效时先看这里**：`compile_commands.json` 被 `.gitignore` 忽略，
> 所以「重新 clone / 重新 checkout / 删过工程目录」之后它就不存在了，
> clangd 只能用启发式解析。此时 `#include "rtc_sim_uapi.h"`、`RTC_SIM_CLASS_DIR`
> 这类东西跳不动——因为头文件在 `include/`，而 `.c` 在 `drivers/rtc_sim/`，
> 没有 `-I include` 就找不到它。
>
> 解决方法：`make compdb`，然后 VSCode 里 `clangd: Restart language server`。
> 判断标准：`clangd --check=drivers/rtc_sim/rtc_sim.c` 应该输出
> `Loaded compilation database from .../compile_commands.json`。
