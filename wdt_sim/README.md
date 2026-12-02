# wdt_sim 工程：platform + watchdog 子系统（虚拟看门狗）

> 泰山派 RK3566 / Linux 6.1.141
> 这是 /build/work 下第 9 个驱动工程，前面依次是 gpio3a1、led8、at24c02、w25q64、pwm_servo、gpio_key、vadc、rtc_sim。
> 本工程不需要任何硬件，`insmod` 就能跑。

## 1. 问题与背景

板子上**有**真看门狗：RK3566 内部的 DesignWare watchdog，

```
watchdog@fe600000 {
    compatible = "rockchip,rk3568-wdt","snps,dw-wdt";
    reg = <0x0 0xfe600000 0x0 0x100>;
    interrupts = <GIC_SPI 149 IRQ_TYPE_LEVEL_HIGH>;
    clocks = <&cru TCLK_WDT>, <&cru PCLK_WDT>;
    clock-names = "tclk", "pclk";
};
```

板级 dts 没有改它，默认就是使能；内核里 `CONFIG_DW_WATCHDOG=y` 把它编成了内建驱动，启动时绑定并注册成 `watchdog0`，同时占用 legacy 节点 `/dev/watchdog`。

所以：

- 想**用**看门狗：直接用 `/dev/watchdog` 就行（但用户态喂狗不在本工程范围）。
- 想**练** watchdog 子系统：写第二个真硬件驱动没有位置。本工程用纯软件模拟一个设备，完整走一遍框架，和板载 `watchdog0` 共存。

> 另外一个可选实验（不在本工程默认流程里）：把 `&wdt` 的 compatible 改成 `work,rk3566-wdt`，unbind 掉 `dw_wdt`，再用自己的驱动操作真实寄存器。那个实验超时会真复位，需要接串口看着，风险自担。

## 2. 目录结构

```
wdt_sim/
├── Makefile                       # 构建入口：all / dtb / compdb / verify / clean / help
├── .clangd                        # 过滤 clang 不认的内核编译参数
├── .gitignore                     # out/ build/ compile_commands.json .cache/
├── include/
│   └── wdt_sim_uapi.h             # 两边共享的常量（没有自定义 ioctl）
├── drivers/wdt_sim/
│   ├── wdt_sim.c                  # 驱动本体：platform_driver + watchdog_ops
│   └── Kbuild                     # obj-m := wdt_sim.o
├── dts/
│   ├── wdt_sim-overlay.dts        # overlay：根节点下加 wdt-sim 节点
│   └── tspi-rk3566-wdt-sim.dts    # 备用：整颗板级 dts
├── apps/wdt_sim_cli/
│   └── wdt_sim_cli.c              # CLI：info/status/timeout/timeleft/ping/...
├── scripts/
│   ├── verify_dtbo.sh             # 离线验证 overlay（7 项断言）
│   ├── gen_compile_commands.sh    # 生成 clangd 编译数据库
│   ├── set_overlay.sh             # 板端改 ubootEnv.txt 的 overlays=
│   ├── install_to_board.sh        # scp + 安装到 /boot/overlays 与 /usr/bin
│   └── wdt_test.sh                # 板端一键测试
└── out/                           # 构建产物（不提交）
```

## 3. 编译与验证（宿主机，不需要板子）

```bash
cd /build/work/wdt_sim

make                 # 出 out/wdt_sim.ko / wdt_sim.dtbo / wdt_sim_cli
make verify          # fdtoverlay 合并进基准 dtb，做 7 项断言
make dtb             # 可选：整颗板级 dtb
make W=1             # 内核文档/静态检查，0 warning
make compdb          # 生成 compile_commands.json（clangd 跳转用）
make clean && make   # 从零复现
```

`make verify` 的 7 项断言：

| # | 断言 | 说明 |
|---|---|---|
| 1 | 根节点下有 `wdt-sim`，且不带 `@地址` | 平台设备，不挂总线 |
| 2 | `compatible = "work,wdt-sim"` | 与 `of_match_table` 对应 |
| 3 | `status = "okay"` | 否则 platform 设备不创建 |
| 4 | `timeout-sec = <0x0a>` | 10 秒默认超时 |
| 5 | **没有** `reg` | 反向断言：不是总线设备 |
| 6 | **没有** `pinctrl-0` | 反向断言：不占引脚 |
| 7 | **没有** `interrupts` | 反向断言：超时由 hrtimer 模拟 |

## 4. 部署到板子

```bash
BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
```

脚本会：

1. `scp` 三个产物到板子 `/root/wdt_sim/`；
2. 把 `wdt_sim.dtbo` 放进 `/boot/overlays/`；
3. 把 CLI 装成 `/usr/bin/wdt_sim`；
4. 打印后续步骤。

然后在板子上（overlay 走 U-Boot，必须重启一次）：

```bash
/root/wdt_sim/set_overlay.sh      # 幂等写 /boot/ubootEnv.txt 的 overlays=
sync && reboot
ls /proc/device-tree | grep wdt-sim
insmod /root/wdt_sim/wdt_sim.ko
dmesg | tail
```

dmesg 里应看到：

```
wdt_sim wdt-sim: registered as watchdog1 (/dev/watchdog1), timeout 1..60 s, default 10 s, nowayout=0, reset_on_timeout=0
```

## 5. 板端测试

一键：

```bash
/root/wdt_sim/wdt_test.sh
```

它会依次做：insmod → info → 读/改超时 → ping → 连续喂狗 → 等超时 → magic close → 与 watchdog0 共存 → 卸载。

手动玩：

```bash
wdt_sim list                     # watchdog0=dw_wdt，watchdog1=wdt_sim
wdt_sim info                     # identity / options
wdt_sim timeout                  # 读超时
wdt_sim timeout 5                # 改成 5 秒
wdt_sim timeleft                 # 剩余秒数（没运行就是 0）
wdt_sim ping                     # 喂一次
wdt_sim keepalive -i 1 -d 10     # 每秒喂一次，共 10 秒
wdt_sim test-timeout -w 5        # 不喂狗，等 5 秒超时
wdt_sim stat                     # sysfs 统计：pings/timeouts/expired/running
wdt_sim magic-off                # 写 'V' 再 close，演示 MAGICCLOSE
```

`test-timeout` 之后：

```bash
dmesg | tail                     # 应出现 "timeout after 5 s ... the dog is barking"
wdt_sim stat                     # timeouts=1, expired=1
```

默认 `reset_on_timeout=0`，**不会复位**。想体验真复位：

```bash
rmmod wdt_sim
insmod /root/wdt_sim/wdt_sim.ko reset_on_timeout=1
wdt_sim test-timeout -w 5        # 5 秒后板子真的重启
```

## 6. 接口说明

### 6.1 `/dev/watchdog0`、`/dev/watchdog1`

这两个节点的 `open/read/write/ioctl` **全部由 watchdog 核心实现**（`drivers/watchdog/watchdog_dev.c`），驱动只提供 ops。用到的 ioctl：

| ioctl | 参数 | 驱动回调 | 说明 |
|---|---|---|---|
| `WDIOC_GETSUPPORT` | `struct watchdog_info` | —（读 wdd->info） | identity / firmware / options |
| `WDIOC_GETSTATUS` | `unsigned int` | `ops->status` | WDIOF_* 位 |
| `WDIOC_GETTIMEOUT` | `unsigned int` | —（读 wdd->timeout） | 当前超时 |
| `WDIOC_SETTIMEOUT` | `unsigned int` | `ops->set_timeout` | 改超时并重排定时器 |
| `WDIOC_GETTIMELEFT` | `unsigned int` | `ops->get_timeleft` | 剩余秒数 |
| `WDIOC_KEEPALIVE` | 0 | `ops->ping` | 喂狗 |
| `WDIOC_SETOPTIONS` | `WDIOF_*` 位 | `ops->start` / `ops->stop` | 使能/关闭 |

`write(fd, "V", 1)` 再 `close(fd)` = magic close：核心会调 `ops->stop`（前提：info 里有 `WDIOF_MAGICCLOSE` 且没设 nowayout）。直接 close 不写 `V` 的话，狗会继续跑。

### 6.2 sysfs 属性（本工程自定义）

本内核 `CONFIG_WATCHDOG_SYSFS` 没开，核心不创建 `timeout/state/timeleft`，所以驱动通过 `wdd.groups` 自己挂了一组：

```
/sys/class/watchdog/watchdog1/sim_identity     "wdt_sim virtual watchdog"
/sys/class/watchdog/watchdog1/sim_running      1=定时器在跑
/sys/class/watchdog/watchdog1/sim_pings        累计喂狗次数
/sys/class/watchdog/watchdog1/sim_timeouts     累计超时次数
/sys/class/watchdog/watchdog1/sim_expired      1=上次超时过
/sys/class/watchdog/watchdog1/sim_last_ping    最后一次喂狗的 ktime（毫秒）
```

`sim_identity` 也是 CLI 自动找设备用的探针：CLI 只读 sysfs，不打开设备，避免误启动板载的真看门狗。

## 7. 设备树属性

```dts
wdt_sim: wdt-sim {
    compatible = "work,wdt-sim";   /* 匹配 of_match_table */
    timeout-sec = <10>;            /* watchdog_init_timeout() 读取 */
    status = "okay";
};
```

没有 `reg`、没有 `pinctrl-0`、没有 `interrupts`——这正是虚拟设备的特征，`verify_dtbo.sh` 会用反向断言守住这一点。

## 8. 四个关键点

1. **cdev 不用自己写**：`devm_watchdog_register_device()` 里核心会 `alloc_chrdev_region`（16 个次设备号）、`cdev_init/cdev_add`、`device_create`，再挂 class 属性组。驱动只填 `watchdog_info` 和 `watchdog_ops`。对比 led8/at24c02 手写 `file_operations`，差别一目了然。
2. **hrtimer 模拟硬件计数器**：`start` 起定时器、`ping` 重排、`stop` 取消、到期在硬中断上下文里记账并打印。`hrtimer_cancel()` 放在锁外，回调里也绝不调它——否则"回调等锁、取消等回调"会死锁。
3. **nowayout 与 magic close 是核心实现的**：驱动只负责在 `watchdog_info.options` 里声明 `WDIOF_MAGICCLOSE`，再按需 `watchdog_set_nowayout()`；`write("V")` 的语义、close 时是否 stop，都由核心处理。
4. **默认不复位是刻意的**：虚拟设备超时只打 `dev_crit` 并累加 `timeouts`，方便反复测试；`reset_on_timeout=1` 才调 `emergency_restart()`，把"真狗咬人"留作可选演示。

## 9. 与前几个工程的差异

| 工程 | 总线/框架 | 字符设备谁创建 | 用户态 ABI |
|---|---|---|---|
| led8 | 无（platform，内存模拟） | 驱动自己 `cdev_add` | 自定义 ioctl + read/write |
| at24c02 | I2C | 驱动自己 `cdev_add` | 自定义 ioctl + read/write |
| w25q64 | SPI | 驱动自己 `cdev_add` | 自定义 ioctl + read/write |
| pwm_servo | platform + PWM consumer | 驱动自己 `cdev_add` | 自定义 ioctl |
| gpio_key | platform + GPIO 中断 | input 子系统 | evdev + sysfs |
| vadc | platform + IIO | IIO 子系统 | sysfs + `/dev/iio:deviceN` |
| rtc_sim | platform + RTC | RTC 核心 | `/dev/rtcN` + ioctl |
| **wdt_sim** | **platform + watchdog** | **watchdog 核心** | **`/dev/watchdogN` + WDIOC_\*** |

## 10. clangd 跳转

```bash
make compdb
```

会编一次驱动（`V=1`）并从日志里抓出真实 gcc 命令行，写进 `compile_commands.json`（含 `-I include`），CLI 也有一条记录。之后 VSCode 里执行一次 "clangd: Restart language server" 即可跳转。

跳转失效时按这个顺序查：

1. `/build/work/wdt_sim/compile_commands.json` 是否存在（它被 `.gitignore` 忽略，`make clean` 不删它，但手工 `rm -rf` 目录会丢）；
2. 文件里的 `-I` 是否包含 `/build/work/wdt_sim/include`；
3. 执行 `make compdb` 重新生成，再重启 clangd。
