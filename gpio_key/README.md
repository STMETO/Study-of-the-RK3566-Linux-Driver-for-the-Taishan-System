# gpio_key 工程：GPIO 中断 + input 子系统

## 1. 这个工程解决什么问题

前面四个工程（`led8` / `at24c02` / `w25q64` / `pwm_servo`）都是"用户主动下命令：
read / write / ioctl"。真机上更常见的是**硬件主动推事件**：按键按下、网卡收包、
传感器超阈值。本工程用最便宜的硬件（一根杜邦线）把这条完整链路走通：

```
GPIO3_A1 电平变化
   → GPIO 控制器（gpio@fe760000）产生中断
   → request_threaded_irq 注册的线程化处理函数
   → input_report_key / input_sync
   → evdev 把 struct input_event 放进 /dev/input/eventX 的队列
   → 用户态 read() 拿到事件
```

**板载的三个键为什么不用**（设备树里逐个查过）：

| 按键 | 实际接法 | 问题 |
|---|---|---|
| 电源键 | RK809 PMIC `pwrkey`，`rk8xx-pwrkey.c` 注册 | 中断已被占用，按下会关机/休眠 |
| 复位键 | 硬复位电路拉 SoC RESET 脚 | 根本不进内核，软件看不到 |
| recovery 键 | saradc 通道 0 的 ADC 按键（`adc-keys`，KEY_RESTART） | 靠 100ms 轮询，没有中断；且已被占用 |

所以用 **GPIO3_A1 自制按键**：overlay 里用 pinctrl 把该脚复用成 GPIO 并打开内部上拉，杜邦线碰 GND = 按下，松开 = 释放。

## 2. 目录结构

```
gpio_key/
├── Makefile                              # make / make dtb / make verify / make compdb
├── include/gpio_key_uapi.h               # 驱动与 CLI 共享的常量（设备名、sysfs 路径、消抖默认值）
├── drivers/gpio_key/
│   ├── gpio_key.c                        # platform_driver + GPIO 中断 + input 子系统
│   └── Kbuild
├── dts/
│   ├── gpio_key-overlay.dts              # 根节点下加 gpio-key 节点（overlay）
│   └── tspi-rk3566-gpio-key.dts          # 备用：整颗板级 dts
├── apps/gpio_key_cli/gpio_key_cli.c      # 用户态 CLI（读 evdev、读 sysfs）
├── scripts/
│   ├── verify_dtbo.sh                    # 离线校验 overlay（fdtoverlay + 反编译断言）
│   ├── gen_compile_commands.sh           # 生成 clangd 编译数据库
│   ├── set_overlay.sh                    # 改 /boot/ubootEnv.txt 的 overlays=
│   ├── install_to_board.sh               # scp 到板子并安装
│   └── key_test.sh                       # 板端一键测试
└── out/                                  # 构建产物（不入库）
```

## 3. 编译与验证

```bash
cd /build/work/gpio_key
make              # 出 out/gpio_key.ko、out/gpio_key.dtbo、out/gpio_key_cli
make dtb          # 可选：出 out/tspi-rk3566-gpio-key.dtb（整颗板级 dtb）
make verify       # 不需要板子：把 dtbo 合并进基准 dtb，检查节点和属性
make compdb       # 生成 compile_commands.json（clangd 跳转用）
make clean
```

`make verify` 的 7 项断言：

1. 根节点下存在平台设备节点 `gpio-key`（不带 `@地址`）；
2. `compatible = "work,gpio-key"`；
3. `key-gpios` 的第一个 cell 等于 `gpio@fe760000` 的 phandle（说明 `&gpio3` 解析对了），第三个 cell 是 1（低电平有效）；
4. `linux,code = <0x1c>`（KEY_ENTER = 28）；
5. `debounce-ms = <0x14>`（20ms）；
6. 节点上有 `pinctrl-names = "default"` 和 `pinctrl-0`，且 `pinctrl-0` 指向 overlay 定义的引脚组（phandle 对得上）；
7. 引脚组的 `rockchip,pins = <3 RK_PA1 RK_FUNC_GPIO &pcfg_pull_up>`：bank=3、pin=1（GPIO3_A1）、mux=0（GPIO），第 4 个 cell 等于基准 dtb 里 `pcfg-pull-up` 的 phandle（确实开了内部上拉）。

## 4. 部署到板子

```bash
# 板子是 root 登录、能 ssh 的 buildroot
BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
```

脚本会：

- 把 `gpio_key.ko` / `gpio_key.dtbo` / `gpio_key_cli` 拷到板子的 `/root/gpio_key`；
- 把 dtbo 放进 `/boot/overlays/`；
- 把 CLI 装成 `/usr/bin/gpio_key`。

然后在板子上：

```bash
/root/gpio_key/set_overlay.sh     # 把 gpio_key.dtbo 加进 /boot/ubootEnv.txt
sync && reboot
```

重启后确认：

```bash
ls /proc/device-tree/ | grep gpio-key
cat /proc/device-tree/gpio-key/compatible      # work,gpio-key
```

## 5. 板端验证：杜邦线按键 + pwm14 方波

### 5.1 手动按键

```bash
insmod /root/gpio_key/gpio_key.ko
dmesg | tail                                   # 应看到 "按键就绪：irq=... keycode=28..."
cat /proc/interrupts | grep gpio-key           # 中断计数从 0 开始
gpio_key list                                  # 找到 /dev/input/eventX，标着 <== 就是它
gpio_key watch                                 # 阻塞等待

# 现在用杜邦线：一头 GPIO3_A1，一头碰 GND
```

预期输出：

```
[     1234 ms] PRESS   code=28 (KEY_ENTER)
             按住 120 ms
[     1354 ms] RELEASE code=28
```

再按几次后：

```bash
gpio_key stat
# pressed           0
# press_count       3
# release_count     3
# glitch_count      0
# last_interval_ms  842
# debounce_ms       20
cat /proc/interrupts | grep gpio-key           # 计数应该增加了 6 次（3 按 + 3 松）
cat /proc/bus/input/devices                    # 能看到 N: Name="gpio-key"
```

### 5.2 消抖实验

机械按键抖动会产生多个边沿。把消抖窗口改小/改大，观察 `glitch_count`：

```bash
echo 0  > /sys/devices/platform/gpio-key/debounce_ms   # 关掉消抖
# 连续快速碰 GND，glitch_count 会涨，press/release 也可能翻倍
echo 40 > /sys/devices/platform/gpio-key/debounce_ms   # 放宽到 40ms
```

### 5.3 无接线自测（不需要杜邦线）

用模块参数让驱动自己"按"：

```bash
rmmod gpio_key
insmod /root/gpio_key/gpio_key.ko simulate_ms=500
gpio_key watch --count 10        # 每 500ms 按下、500ms 释放
```

注意：模拟走的是 `delayed_work`，**不经过 GPIO 中断**，所以 `/proc/interrupts`
不会变；但 input 事件和 evdev 队列与真实按键完全一样，适合先验证用户态链路。

### 5.4 可选：pwm14 方波当"电子按键"

把 pwm14（GPIO3_C4，板级 dts 里 status 是 okay）接一根线到 GPIO3_A1：

```bash
# pwm14 属于 /sys/class/pwm/pwmchip3 的通道 2（pwm0~3=chip0, 4~7=chip1, 8~11=chip2, 12~15=chip3）
ls /sys/class/pwm/
echo 2 > /sys/class/pwm/pwmchip3/export
echo 10000000 > /sys/class/pwm/pwmchip3/pwm2/period      # 10ms = 100Hz
echo 5000000  > /sys/class/pwm/pwmchip3/pwm2/duty_cycle  # 50%
echo 1 > /sys/class/pwm/pwmchip3/pwm2/enable

gpio_key bench --seconds 10     # 应统计到约 100 次按下（= 100Hz / 2 个边沿... 实际每秒 100 个下降沿）
echo 0 > /sys/class/pwm/pwmchip3/pwm2/enable             # 停掉
```

把 `debounce_ms` 设成大于 10ms 时，这些边沿会被当成抖动丢掉——正好用来验证
消抖逻辑是否生效。

## 6. 用户态接口

### 6.1 evdev（真正的 ABI）

驱动**不注册自己的字符设备**，设备节点是 input 子系统自动创建的：

```
/dev/input/eventX
```

读出来的是内核规定的 `struct input_event`：

```c
struct input_event {
        struct timeval time;
        __u16 type;    /* EV_KEY / EV_SYN ... */
        __u16 code;    /* 键码，这里是 28(KEY_ENTER) */
        __s32 value;   /* 1=按下，0=释放，2=自动重复 */
};
```

一次"按下"通常是一包两个事件：`EV_KEY value=1` + `EV_SYN`。用户态不需要
`ioctl` 命令号，也不需要自己定义 ABI——这就是用 input 子系统的好处。

### 6.2 sysfs 调试属性

路径：`/sys/devices/platform/gpio-key/`

| 属性 | 权限 | 含义 |
|---|---|---|
| `pressed` | ro | 当前是否按下（1/0） |
| `press_count` | ro | 累计按下次数 |
| `release_count` | ro | 累计释放次数 |
| `glitch_count` | ro | 被消抖丢掉的边沿数 |
| `last_interval_ms` | ro | 最近两次按下的间隔（ms） |
| `debounce_ms` | rw | 消抖窗口，0~1000ms |

这些属性是**调试用**的，不是 ABI；应用程序应该读 evdev。

### 6.3 CLI

```
gpio_key list                 列出 /dev/input/event*，标出 gpio-key
gpio_key info                 设备名/phys + sysfs 统计
gpio_key stat                 只读 sysfs 统计
gpio_key watch [--count N]    等事件，打印 PRESS/RELEASE/按住时长
gpio_key bench [--seconds N]  统计 N 秒内的次数与最短/最长/平均间隔
```

## 7. 设备树属性

```dts
/* 平台设备：告诉驱动用哪个脚、上报什么键码 */
gpio_key: gpio-key {
        compatible = "work,gpio-key";
        status = "okay";
        key-gpios = <&gpio3 RK_PA1 GPIO_ACTIVE_LOW>;
        linux,code = <KEY_ENTER>;
        debounce-ms = <20>;
        pinctrl-names = "default";
        pinctrl-0 = <&gpio_key_pins>;
};

/* 引脚配置：复用为 GPIO + 内部上拉（瑞芯微 pinctrl 要求 function/group 两层） */
&pinctrl {
        gpio-key {
                gpio_key_pins: gpio-key-pins {
                        rockchip,pins = <3 RK_PA1 RK_FUNC_GPIO &pcfg_pull_up>;
                };
        };
};
```

| 属性 | 必需 | 说明 |
|---|---|---|
| `compatible` | 是 | 必须与驱动 `of_match_table` 一致 |
| `key-gpios` | 是 | 三个 cell：控制器、引脚、有效电平 |
| `linux,code` | 否 | 默认 `KEY_ENTER`(28)，改成别的键码就能当别的键 |
| `debounce-ms` | 否 | 默认 20，0 表示不消抖 |
| `pinctrl-names` | 是 | 固定 `"default"`；内核在 probe 之前（`pinctrl_bind_pins`）先应用这个状态 |
| `pinctrl-0` | 是 | 指向引脚组，负责「复用为 GPIO + 内部上拉」 |

`rockchip,pins` 每四个 cell 一组：`<bank pin mux config>`。本工程是
`<3 RK_PA1 RK_FUNC_GPIO &pcfg_pull_up>`：GPIO3 的 A1 脚、复用成 GPIO（0 号功能）、
开内部上拉。**这一步不能省**：Linux 的 GPIO 接口（`GPIOD_IN`、`GPIO_ACTIVE_LOW`）
只表达方向和有效电平，没有"拉电阻"语义，pull 属于 pinctrl 的 pinconf；
不写 `pinctrl-0` 的话引脚保持复位默认值（多数是不拉/下拉），按键接 GND 时
松开也读不到高电平，永远不会产生边沿。

节点挂在**根节点下**（不是 `&i2c2` / `&spi3` 这种总线子节点），所以没有 `reg`，
内核会把它枚举成"没有地址的 platform_device"，sysfs 路径就是
`/sys/devices/platform/gpio-key`。

## 8. 驱动里的四个关键点

1. **`gpiod_to_irq()` 把 GPIO 变成中断号**
   `devm_gpiod_get(dev, "key", GPIOD_IN)` 拿到的是 `struct gpio_desc *`，不是裸的
   gpio 编号。控制器注册成中断控制器（节点里有 `interrupt-controller`），
   `gpiod_to_irq()` 才能成功。以后换成 I2C GPIO 扩展芯片，只要改设备树里的
   `key-gpios`，驱动代码不用动。

2. **线程化中断 + `IRQF_ONESHOT`**
   `devm_request_threaded_irq(..., NULL, handler, FALLING|RISING|ONESHOT, ...)`：
   上半部传 NULL（什么都不做），下半部在内核线程里跑。因为 RK3566 的 GPIO 中断
   是 oneshot 类型，不带 `IRQF_ONESHOT` 会直接 `-EINVAL`；而线程里可以
   `mutex_lock()`、可以调 `gpiod_get_value_cansleep()`。

3. **软件消抖**
   双边沿中断（RK3566 GPIO 是 V2 类型，硬件支持 `int_bothedge`）会把抖动也报上来。
   驱动用 `ktime_get_ns()` 记"上一次被接受的边沿"，窗口内的边沿直接丢弃并
   `glitch_count++`。没有用 `gpiod_set_debounce()`：那个只在控制器硬件支持时才有效，
   不是所有平台都有，自己算时间戳更通用。

4. **input 上报三件套**
   `input_set_capability(EV_KEY)` 声明能力 → `input_register_device()` 注册 →
   `input_report_key()` + `input_sync()` 上报。注册成功后 evdev 节点、`/proc/bus/input/devices`
   条目、`/sys/class/input/inputX` 全都由内核自动生成。

另外：`simulate_ms` 模块参数用 `delayed_work` 而不是 `hrtimer`，因为 workqueue
回调在进程上下文，可以拿 mutex；模拟按键和真实按键共用同一个上报函数。

## 9. 与前几个工程的差异

| 维度 | led8 / at24c02 / w25q64 / pwm_servo | gpio_key |
|---|---|---|
| 设备节点 | 自己 `cdev_add` + `device_create` | input 子系统自动创建 `/dev/input/eventX` |
| 数据方向 | 用户 read/write/ioctl 主动发起 | 硬件中断触发，内核主动推送 |
| 同步机制 | mutex 保护寄存器 | mutex 保护统计 + 线程化中断 |
| 资源管理 | 显式 goto 逆序回滚 | devm_* 托管，remove 只停 work |
| 学习重点 | 总线/子系统 producer | 中断处理 + input/evdev consumer |

## 10. 代码跳转（clangd）

```bash
cd /build/work/gpio_key
make compdb          # 生成 compile_commands.json（驱动 + CLI 两条）
```

VSCode 里执行 `clangd: Restart language server` 后，`gpio_key.c` 里的
`request_threaded_irq`、`input_report_key`、`gpiod_get_value_cansleep` 都能跳转到
内核源码。`compile_commands.json` 是绝对路径，换机器/换 SDK 路径后要重跑
`make compdb`。
