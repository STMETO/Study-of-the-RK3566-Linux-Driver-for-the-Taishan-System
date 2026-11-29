# pwm_servo 工程：pwm 子系统 consumer + 裸 cdev 字符设备驱动

## 1. 这个工程解决什么问题

前三个工程（`led8` / `at24c02` / `w25q64`）都是自己实现"怎么读写寄存器"：
要么纯内存模拟，要么自己拼 I2C/SPI 传输。`pwm_servo` 换一个角度——
**PWM 波形不自己算，交给内核的 pwm 子系统**，驱动只当 consumer：

```
probe()   devm_pwm_get(dev, "servo")   ->  拿到 pwm8 通道
          pwm_config(duty_ns, period_ns) -> 设置周期和高电平时间
          pwm_enable()                  ->  开始输出
```

这样能学到三件前三个工程没覆盖的东西：

1. **子系统 consumer 侧 API**：`pwm_get` / `pwm_config` / `pwm_enable` 背后的
   `pwm_apply_state` 状态机，以及"为什么驱动不该自己写寄存器"。
2. **频率与占空比是两维参数**：SG90 舵机要 50Hz + 0.5~2.5ms 脉宽；
   而示波器上看波形时又需要改频率（1kHz、200Hz 等）。驱动把这两件事拆开。
3. **设备树里"引用别的节点"**：`pwms = <&pwm8 0 20000000 0>` 这种 phandle 引用，
   和 I2C/SPI 的"父节点 + reg"写法完全不同。

真实外设是 **SG90 舵机**（9g 舵机，50Hz、0.5~2.5ms 对应 0~180 度）。
不接舵机时也能用：把示波器接在 GPIO3_B1 上，`pwm_servo set 1000 30%`
就能看到 1kHz、30% 占空比的方波——这也是调试 PWM 驱动最直接的方式。

## 2. 目录结构

```
pwm_servo/
├── Makefile                         统一构建入口（ko / dtbo / cli / dtb / verify / compdb）
├── .gitignore / .clangd
├── include/
│   └── pwm_servo_uapi.h             ioctl 编号 + struct pwm_servo_info（驱动与 CLI 共用）
├── drivers/pwm_servo/
│   ├── pwm_servo.c                  platform_driver + 裸 cdev
│   └── Kbuild                       obj-m := pwm_servo.o
├── dts/
│   ├── pwm_servo-overlay.dts        overlay：往根节点加 pwm-servo，用 &pwm8 绑定通道
│   └── tspi-rk3566-pwm-servo.dts    备用：整颗板级 dts（include 板级 dts 再追加节点）
├── apps/pwm_servo_cli/
│   └── pwm_servo_cli.c              命令行工具（C，静态链接）
├── scripts/
│   ├── verify_dtbo.sh               宿主机验证：fdtoverlay 合并 + 反编译断言
│   ├── gen_compile_commands.sh      生成 clangd 的 compile_commands.json
│   ├── set_overlay.sh               板端：把 dtbo 写进 /boot/ubootEnv.txt 的 overlays=
│   ├── install_to_board.sh          scp 到板子 + 装 /boot/overlays 与 /usr/bin
│   └── servo_demo.sh                板端一键演示（加载驱动 + 回中位 + 扫动）
├── out/                            构建产物（git 忽略）
└── build/                          Kbuild 临时目录（构建完自动删除）
```

## 3. 编译与验证

```bash
cd /build/work/pwm_servo
make                 # out/pwm_servo.ko + out/pwm_servo.dtbo + out/pwm_servo_cli
make dtb             # 可选：out/tspi-rk3566-pwm-servo.dtb（整颗板级 DTB）
make verify          # 不需要板子：fdtoverlay 合并 + dtc 反编译断言
make compdb          # 生成 compile_commands.json（clangd 跳转用）
make clean
```

`make verify` 会做 4 项断言：

1. 合并后的设备树里有 `compatible = "work,pwm-servo"`
2. `pwms` 引用了 pwm8 通道 0，周期是 `0x1312d00`（20000000ns = 50Hz）
3. `min-pulse-ns` / `max-pulse-ns` 是 500000 / 2500000
4. `pwm@fe6f0000`（pwm8 控制器本身）仍然是 `okay`

驱动编译时用 staging 目录（Kbuild 的输出目录必须跟源码目录绑在一起，
所以先把 `.c` + `Kbuild` + 公共头拷进 mktemp 目录，编完只把 `.ko` 搬出来）。

## 4. 部署到板子

```bash
BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
```

脚本会把 `pwm_servo.ko`、`pwm_servo.dtbo`、`pwm_servo_cli`、两个板端脚本
传到 `/root/pwm_servo`，并把 CLI 装到 `/usr/bin/pwm_servo`。

然后让 U-Boot 启动时叠加 overlay（二选一）：

```bash
/root/pwm_servo/set_overlay.sh      # 自动改 /boot/ubootEnv.txt，幂等
sync && reboot
```

或者 `make dtb` 后把 `tspi-rk3566-pwm-servo.dtb` 替换 `boot.img` 里的 dtb（备用方案）。

## 5. 板端验证：舵机 + 示波器

接线（SG90）：

| 舵机线 | 接到 |
|---|---|
| 棕 / 黑 | GND（和板子共地） |
| 红 | 外部 5V 电源正极（不要用板子的 3.3V，大电流舵机也别从板子 5V 取） |
| 橙 / 黄 | **GPIO3_B1**（pwm8 的 m0 复用脚，板级 dts 默认就是它） |

重启后：

```bash
insmod /root/pwm_servo/pwm_servo.ko
dmesg | tail                      # 应该看到 "pwm_servo: ... 50Hz, duty=1500000ns"
ls -l /dev/pwm_servo
pwm_servo info
pwm_servo set 50 7.5%             # 7.5% -> 1.5ms -> 舵机中位
pwm_servo sweep 0 180 5 20        # 0->180 度，5 度一步，20ms 一步
pwm_servo angle 0                 # 0 度
pwm_servo angle 180               # 180 度
```

示波器（探头接 GPIO3_B1，地夹 GND，不接舵机）：

```bash
pwm_servo set 1000 30%            # 1kHz，高电平 300us
pwm_servo set 200 50%             # 200Hz，高电平 2.5ms
pwm_servo set 50 7.5%             # 50Hz，高电平 1.5ms（舵机中位）
```

也可以直接读文本状态，或一次写"频率 占空比"：

```bash
cat /dev/pwm_servo                # freq=50Hz period=20000000ns duty=1500000ns ...
echo "1000 30%" > /dev/pwm_servo
```

卸载：`rmmod pwm_servo`（remove 里会先 `pwm_disable`，舵机信号停在高电平/低电平，
不会卡在某个角度抖动）。

## 6. 用户态接口（/dev/pwm_servo）

| ioctl | 方向 | 参数 | 说明 |
|---|---|---|---|
| `PWM_SERVO_IOC_GET_INFO` | `_IOR` | `struct pwm_servo_info` | 一次拿到频率/周期/占空比/脉宽范围/开关状态 |
| `PWM_SERVO_IOC_SET_FREQ` | `_IOW` | `__u32` Hz | 改频率，**按比例保留占空比百分比** |
| `PWM_SERVO_IOC_SET_DUTY_NS` | `_IOW` | `__u32` ns | 直接设高电平时间 |
| `PWM_SERVO_IOC_SET_DUTY_PERMILLE` | `_IOW` | `__u32` 千分比 | 750 = 75.0% |
| `PWM_SERVO_IOC_SET_ANGLE` | `_IOW` | `__s32` 度 | 0~180，按 min/max 脉宽线性换算 |
| `PWM_SERVO_IOC_ENABLE` | `_IO` | - | `pwm_enable()` |
| `PWM_SERVO_IOC_DISABLE` | `_IO` | - | `pwm_disable()` |

`read()` 输出一行文本状态（`*ppos > 0` 时返回 0 表示读完），
`write()` 接受 `"<频率> <占空比>"`，占空比支持 `ns/us/ms/%/deg` 后缀。

## 7. 设备树属性

```dts
pwm_servo: pwm-servo {
        compatible = "work,pwm-servo";
        pwms = <&pwm8 0 20000000 0>;   /* 控制器 通道 周期ns 极性 */
        pwm-names = "servo";
        min-pulse-ns = <500000>;       /* 0 度 */
        max-pulse-ns = <2500000>;      /* 180 度 */
        default-frequency-hz = <50>;
        status = "okay";
};
```

- `pwms` 是 4 个 cell：phandle、通道号（pwm8 只有 1 路，固定 0）、周期（ns）、极性（0=正常）。
- pwm8 默认复用 `pwm8m0_pins` = **GPIO3_B1**；`pwm8m1` 是 GPIO1_D5，要改引脚得在
  overlay 里覆盖 `pwm8` 的 `pinctrl-0`。
- **别选 pwm15**：板级 dts 里它被红外接收占着（`rockchip,remotectl-pwm`）。
- **pwm14 的 m1（GPIO4_C2）和 spi3 的 CLK 冲突**，w25q64 那个工程正用着，别混。

## 8. 驱动里的四个关键点

1. **用状态机 API，不用老接口**：`pwm_config()` / `pwm_enable()` 在 6.1 里都是
   `pwm.h` 的 inline 包装，内部走 `pwm_get_state()` + `pwm_apply_state()`。
   好处是极性、周期、占空比、使能一次原子提交，不会出现"先改周期再改占空比"
   的中间态毛刺。
2. **改频率保持百分比**：`SET_FREQ` 不直接把 duty 清掉，而是 `duty * new_period / old_period`，
   这样舵机停在 90 度时改频率，角度不会跳。
3. **占空比钳位**：`duty <= period - 1`。占空比 100% 会导致 PWM 输出常高，
   硬件上没意义，也容易让 `pwm_apply_state` 报 -EINVAL。
4. **驱动吃掉了 pwmchip**：因为 `devm_pwm_get()` 把 pwm8 独占走了，
   所以 `/sys/class/pwm/pwmchipN/export` 再 export 同一个通道会失败（EBUSY），
   这是正常现象——同一个 PWM 不能既给 sysfs 又给驱动用。

## 9. 与前几个工程的差异

| 维度 | w25q64（SPI） | pwm_servo（PWM） |
|---|---|---|
| 总线类型 | SPI 控制器 + 从设备 | 无总线，platform 设备 + pwm consumer |
| 注册方式 | `spi_register_driver()` | `platform_driver_register()` + `devm_pwm_get()` |
| 匹配表 | `of_match_table` + `spi_device_id` | 只要 `of_match_table`（没有 id 表） |
| 数据通路 | 自己拼 `spi_message` / DMA | 内核 pwm 驱动算波形，驱动只设参数 |
| 无硬件测试 | 假 SPI 控制器模块 | **没有**假后端：pwm 波形靠真实控制器，只能靠示波器/舵机验证 |
| 字符设备语义 | ppos = flash 地址 | ppos 只用于 read 的"读一次"语义 |

## 10. 代码跳转（clangd）

```bash
make compdb
```

`compile_commands.json` 里有两条记录：驱动（从内核 `V=1` 日志截获的真实命令）
和 `pwm_servo_cli.c`（普通 `gcc -O2 -Wall -Wextra`）。
VSCode 里如果没生效，执行 `clangd: Restart language server`。

---

