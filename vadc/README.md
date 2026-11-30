# vadc 工程：虚拟 ADC/DAC 的 IIO 驱动示例

## 1. 这个工程解决什么问题

前面几个工程（`led8`、`at24c02`、`w25q64`、`pwm_servo`、`gpio_key`）覆盖的是
「字符设备 + cdev / platform / I2C / SPI / PWM / 中断 + input」。它们的共同点是：
**驱动的用户态接口由自己定义**（一组 `ioctl`、或者 `read/write` 的语义）。

但内核里还有一大类器件不这么干：**传感器、ADC、DAC**。它们统一归 **IIO
（Industrial I/O）子系统**管，用户态接口是子系统给的固定形状：

```
/sys/bus/iio/devices/iio:deviceN/                单次读取（sysfs 文件）
/dev/iio:deviceN                                 连续采样（定长二进制记录流）
```

所以这个工程的重点不是「怎么造 ioctl」，而是：

1. 怎么用 `iio_dev` / `iio_chan_spec` / `iio_info` 三件套把通道注册给 IIO 核心；
2. 怎么用 `read_raw` / `write_raw` 把「读寄存器」翻译成 IIO 的 `val`/`val2`；
3. 怎么用 `iio_trigger` + `iio_triggered_buffer` 把「定时/中断采样」搬进
   `/dev/iio:deviceN`。

为了让工程**不依赖任何硬件**就能跑通全链路，这里模拟一块：

- **4 通道、12 bit、1.8V 基准**的 ADC：数据由内置波形发生器产生
  （`const` / `sine` / `triangle` / `sawtooth` / `square` / `noise`，频率可调），
  所以读数会随时间变化；
- **1 路 12 bit DAC**：可写，走 `write_raw`，值存在内存里；
- **自带 hrtimer 触发源**：打开 buffer 后按设定采样率自动出数据。

一句话：把 `vadc_wave_value()` 换成「读 ADC 寄存器」、把 hrtimer 换成
「ADC 转换完成中断」，这个驱动就是真的 ADC 驱动。

## 2. 目录结构

```
vadc/
├── Makefile                          # 统一构建入口（ko / dtbo / dtb / cli / compdb / verify）
├── .clangd                           # clangd 参数过滤（删掉 clang 不认识的 gcc 选项）
├── .gitignore                        # 忽略 out/ build/ compile_commands.json
├── include/
│   └── vadc_uapi.h                   # 驱动与 CLI 共用的常量（设备名、通道数、波形编号）
├── drivers/vadc/
│   ├── vadc.c                        # 驱动本体：IIO 通道、波形发生器、trigger + buffer
│   └── Kbuild                        # obj-m := vadc.o
├── dts/
│   ├── vadc-overlay.dts              # overlay：根节点下加 vadc 节点（平时用这个）
│   └── tspi-rk3566-vadc.dts          # 整颗板级 dts（备用，替换 dtb 时用）
├── apps/vadc_cli/
│   └── vadc_cli.c                    # C 写的 CLI：读写 sysfs + 解析缓冲记录
└── scripts/
    ├── verify_dtbo.sh                # 不用板子：fdtoverlay 合并后断言 6 项
    ├── gen_compile_commands.sh       # 生成 clangd 的 compile_commands.json
    ├── set_overlay.sh                # 板端：把 dtbo 加进 /boot/ubootEnv.txt
    ├── install_to_board.sh           # 宿主机：scp 到板子并安装
    └── vadc_test.sh                  # 板端：一键测试脚本
```

## 3. 编译与离线验证（宿主机）

```bash
cd /build/work/vadc

# 设备树 overlay + 驱动 + CLI
make

# 可选：整颗板级 dtb（替换 boot.img 里的 dtb 时才需要）
make dtb

# 不需要板子：把 dtbo 合并进 SDK 的基准 dtb，反编译检查 6 项
make verify

# clangd 跳转（生成 compile_commands.json）
make compdb

# 清理
make clean
```

产物在 `out/`：

| 文件 | 说明 |
| --- | --- |
| `vadc.ko` | 内核模块 |
| `vadc.dtbo` | 设备树 overlay |
| `vadc_cli` | 用户态命令行工具（静态链接，板子上可直接跑） |
| `tspi-rk3566-vadc.dtb` | 整颗板级 DTB（仅 `make dtb`） |

`make verify` 的 6 项断言：

1. 根节点下存在平台设备节点 `vadc`（不带 `@地址`）；
2. `compatible = "work,vadc"`；
3. `vref-mv = <1800>`；
4. `sample-rate-hz = <100>`；
5. `wave-freq-mhz = <1000>`（1 Hz）；
6. `waveform = "sine"`。

## 4. 部署到板子

```bash
# 宿主机：把 ko / dtbo / cli 传过去，并装到 /boot/overlays 与 /usr/bin
BOARD=root@192.168.1.100 ./scripts/install_to_board.sh

# 板子上：把 overlay 加进 U-Boot 的环境变量（幂等）
/root/vadc/set_overlay.sh
sync && reboot
```

重启后确认节点存在：

```bash
ls /proc/device-tree | grep vadc
cat /proc/device-tree/vadc/compatible    # work,vadc
```

## 5. 运行与验证（板端）

```bash
insmod /root/vadc/vadc.ko
dmesg | tail                             # vadc 就绪：4 路 ADC + 1 路 DAC，vref=1800mV ...

# 一键脚本（info/dump/改波形/改频率/DAC/缓冲/卸载）
/root/vadc/vadc_test.sh
```

手动体验：

```bash
vadc info                     # 设备路径、参数、4 个通道的 raw 与 mV
vadc read 0                   # 读一次通道 0
vadc dump                     # 4 个通道各读一次（会看到数值随时间变化）
vadc monitor 5                # 连续 5 秒，每 200ms 打一组
vadc set-waveform triangle    # 换波形
vadc set-freq 2.5             # 波形 2.5 Hz
vadc set-rate 500             # 缓冲采样率 500 Hz
vadc dac 900                  # DAC 输出 900 mV
vadc buf 10                   # 从 /dev/iio:deviceN 读 10 条缓冲记录
rmmod vadc
```

也可以完全不用 CLI，直接看 sysfs：

```bash
D=$(grep -l vadc /sys/bus/iio/devices/*/name | xargs dirname)
cat $D/in_voltage0_raw
cat $D/in_voltage0_scale       # 0.439453（= 1800/4096 mV/LSB）
echo triangle > $D/waveform
echo 2 > $D/wave_freq_mhz      # 单位是毫赫兹，2 = 0.002 Hz
echo 900 > $D/out_voltage0_raw # DAC
cat $D/dac_mv
```

## 6. 接口说明

### 6.1 sysfs 属性（IIO 核心生成 + 本驱动自定义）

| 文件 | 读写 | 含义 |
| --- | --- | --- |
| `in_voltage0_raw` ~ `in_voltage3_raw` | ro | 4 个 ADC 通道的原始值（0~4095） |
| `in_voltageN_scale` | ro | 每 LSB 多少 mV，`1800/4096 = 0.439453` |
| `out_voltage0_raw` | rw | DAC 输出值（0~4095） |
| `out_voltage0_scale` | ro | 同上 |
| `waveform` | rw | 波形名：`const/sine/triangle/sawtooth/square/noise` |
| `wave_freq_mhz` | rw | 波形频率，**毫赫兹**，1~1000000 |
| `sample_rate_hz` | rw | 缓冲采样率，1~10000 |
| `dac_mv` | ro | DAC 当前输出的毫伏值 |
| `channel_count` | ro | ADC 通道数（4） |
| `scan_elements/in_voltageN_en` | rw | 该通道是否进缓冲 |
| `buffer/enable` | rw | 打开/关闭缓冲 |

> 为什么频率用 mHz：内核态不用浮点，用整数毫赫兹就能表达 `1.5 Hz` 这种小数。

### 6.2 缓冲记录格式（`/dev/iio:deviceN`）

每条记录 16 字节：

| 偏移 | 类型 | 内容 |
| --- | --- | --- |
| 0 | `s16` | ch0 raw |
| 2 | `s16` | ch1 raw |
| 4 | `s16` | ch2 raw |
| 6 | `s16` | ch3 raw |
| 8 | `s64` | 采样时间戳（ns） |

时间戳偏移 = `ALIGN(通道数据字节数, 8)`：4 个 `s16` 正好 8 字节，所以紧跟其后。
如果以后加通道到 5 个（10 字节），时间戳会挪到 offset 16，中间留 6 字节 padding。

## 7. 设备树属性

```dts
vadc {
        compatible = "work,vadc";
        status = "okay";

        vref-mv = <1800>;          /* 参考电压，决定 scale */
        sample-rate-hz = <100>;    /* 缓冲默认采样率 */
        waveform = "sine";         /* 上电默认波形 */
        wave-freq-mhz = <1000>;    /* 波形频率，毫赫兹；1000 = 1 Hz */
};
```

| 属性 | 必需 | 默认 | 说明 |
| --- | --- | --- | --- |
| `compatible` | 是 | — | `work,vadc`，与驱动 `of_match_table` 对应 |
| `vref-mv` | 否 | 1800 | 参考电压 |
| `sample-rate-hz` | 否 | 100 | 缓冲采样率，会被钳到 1~10000 |
| `waveform` | 否 | sine | 认不出的名字保持默认 |
| `wave-freq-mhz` | 否 | 1000 | 会被钳到 1~1000000 |

节点挂在根节点下、**没有 `reg`**，所以是平台设备（`platform_bus`）。

## 8. 四个关键点

### 8.1 `iio_chan_spec` 决定 sysfs 名字

```c
#define VADC_CHAN(_idx) {                       \
        .type = IIO_VOLTAGE, .indexed = 1, .channel = (_idx), \
        .info_mask_separate = BIT(IIO_CHAN_INFO_RAW) | BIT(IIO_CHAN_INFO_SCALE), \
        .scan_index = (_idx),                   \
        .scan_type = { .sign = 'u', .realbits = 12, .storagebits = 16 }, \
}
```

`type + channel + indexed` 拼出 `in_voltage0_raw`；
`info_mask_separate` 决定生成哪些属性；
`scan_type` 决定缓冲里怎么排（12 位数据放 16 位里，真实 ADC 也常这样）。

### 8.2 `read_raw` 的 `val` / `val2`

```c
case IIO_CHAN_INFO_SCALE:
        *val = priv->vref_mv;         /* 1800 */
        *val2 = VADC_FULL_SCALE;      /* 4096 */
        return IIO_VAL_FRACTIONAL;    /* 用户态看到 0.439453 */
```

IIO 用「`val` 和 `val2` 两个整数 + 一个格式码」表达浮点数，避免内核浮点。

### 8.3 trigger + triggered buffer

```c
hrtimer_init(&priv->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
priv->trig = devm_iio_trigger_alloc(dev, "%s-trigger", VADC_DEVICE_NAME);
iio_trigger_set_drvdata(priv->trig, indio_dev);
priv->trig->ops = &vadc_trigger_ops;              /* set_trigger_state 启停定时器 */
devm_iio_trigger_register(dev, priv->trig);
indio_dev->trig = iio_trigger_get(priv->trig);    /* 设为默认触发源 */
devm_iio_triggered_buffer_setup(dev, indio_dev,
                                iio_pollfunc_store_time,   /* 上半部：记时间戳 */
                                vadc_trigger_handler,      /* 下半部：填数据并 push */
                                NULL);
```

`buffer/enable` 写 1 时，IIO 核心调用 `vadc_trigger_set_state(true)` 启动 hrtimer；
每次触发进 `vadc_trigger_handler()`，把 4 个通道值 + 时间戳推进 kfifo，
用户态 `read(/dev/iio:deviceN)` 就能一帧帧取。

### 8.4 为什么这个工程没有 ioctl

IIO 的 ABI 是**子系统统一**的：参数走 sysfs，数据走 `/dev/iio:deviceN`。
驱动只需要实现 `read_raw` / `write_raw`，用户态不用（也不该）为每个传感器
发明新 ioctl。这样 `iio_info`、`iio_generic_buffer`、`libiio` 这些通用工具
都能直接操作你的设备——这是 IIO 相比「自己写 cdev + ioctl」最大的好处。

## 9. 与前几个工程的差异

| 维度 | led8 / at24c02 / w25q64 / pwm_servo / gpio_key | vadc |
| --- | --- | --- |
| 用户态 ABI | 自定义 `ioctl` + `read/write` | IIO 子系统：sysfs + `/dev/iio:deviceN` |
| 设备节点 | `/dev/<name>`（自己 `device_create`） | IIO 核心自动创建 `iio:deviceN` |
| 数据通道 | 自己实现 `read/write` | `read_raw` / `write_raw` + scan buffer |
| 采样触发 | 无（同步读写） | `iio_trigger`（hrtimer）+ triggered buffer |
| 框架 | cdev / platform / I2C / SPI / PWM / input | **IIO** |
| 需要硬件 | gpio_key/pwm_servo 需要，其余不需要 | **完全不需要** |

## 10. clangd 跳转

```bash
make compdb          # 重新生成 compile_commands.json（换机器 / 换 SDK 路径后必跑）
```

然后在 VSCode 里执行 `clangd: Restart language server`。
`.clangd` 里删掉了 clang 不认识的 gcc 专有选项，`compile_commands.json`
被 `.gitignore` 忽略（它是本机路径的产物）。
