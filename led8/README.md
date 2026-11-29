# led8 工程：纯 cdev + platform 字符设备驱动

## 1. 这个工程解决什么问题

`gpio3a1` 用的是 `miscdevice`，一行 `misc_register()` 就有 `/dev` 节点，
但注册细节全被框架包住了。`led8` 故意**不用 misc、不接任何总线**，
把 Linux 字符设备最主流的注册主干完整摊开：

```
led8_init()   class_create() + platform_driver_register()
led8_probe()  alloc_chrdev_region() -> cdev_init() -> cdev_add() -> device_create()
led8_remove() device_destroy() -> cdev_del() -> unregister_chrdev_region()
led8_exit()   platform_driver_unregister() + class_destroy()
```

硬件是**内核内存模拟**的 8 路 LED 亮度寄存器（每通道 1 字节，0~255），
所以没有板子也能编译、能验证 overlay、能讲清全部框架代码。
以后接 PCA9685 这类真实 I2C PWM 芯片，只改 `drivers/led8/led8.c` 里的
`led8_hw_commit()` / `led8_hw_read()` 两个函数，cdev/fops/ioctl 一行不动。

## 2. 目录结构

```
led8/
├── Makefile                     统一构建入口（逻辑与 gpio3a1 相同）
├── .gitignore / .clangd
├── include/
│   └── led8_uapi.h              ioctl 编号 + struct led8_state（驱动与 CLI 共用）
├── drivers/led8/
│   ├── led8.c                   驱动本体（逐行中文注释）
│   └── Kbuild                   obj-m := led8.o
├── dts/
│   ├── led8-overlay.dts         主方案：独立 dtbo，U-Boot 启动时合并
│   └── tspi-rk3566-led8.dts     备用：把节点直接编进整颗板级 dtb
├── apps/led8_cli/
│   └── led8_cli.c               命令行工具（pread/pwrite/ioctl 全覆盖）
├── scripts/
│   ├── verify_dtbo.sh           宿主机上用 fdtoverlay 验证 overlay
│   ├── install_to_board.sh      ssh 部署到板子
│   └── set_overlay.sh           板端登记 /boot/ubootEnv.txt
├── out/                         构建产物（git 忽略）
└── build/                       Kbuild 临时目录（构建结束自动删除）
```

## 3. 编译与验证

```bash
cd /build/work/led8

make            # out/led8.ko + out/led8.dtbo + out/led8_cli
make dtb        # 可选：out/tspi-rk3566-led8.dtb（整颗板级 dtb）
make verify     # 不需要板子：fdtoverlay 把 dtbo 合并进基准 dtb 并反编译检查
make clean
make help
```

`make verify` 会打印合并后的 `led8` 节点，并断言 `channels` / `default-brightness`
两个属性确实在；合并用的临时 dtb 用完即删。

## 4. 部署到板子

```bash
# 板子已启动、能 ssh 登录（默认 root@192.168.1.100，可用 BOARD= 覆盖）
BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
```

脚本做三件事：拷 `led8.ko`/`led8.dtbo`/`led8_cli` 到 `/root/led8/`；
把 dtbo 放进 `/boot/overlays/` 并在 `/boot/ubootEnv.txt` 里加 `overlays=led8.dtbo`；
把 CLI 装成 `/usr/bin/led8`。然后**重启**让 U-Boot 合并 overlay。

> 本 SDK 内核没开 `CONFIG_OF_OVERLAY`，所以 overlay 只能走 U-Boot 启动合并这条路，
> 不是内核 configfs 动态加载。

## 5. 板端验证清单

```bash
reboot
insmod /root/led8/led8.ko
dmesg | tail                  # "led8 led8: ready: major=... minor=..., 8 channels, /dev/led8"
cat /proc/devices | grep led8 # 看动态分配到的主设备号
ls -l /dev/led8               # 设备节点
ls /sys/class/led8/led8/      # 设备类目录

led8 info                     # 通道数
led8 dump                     # 读全部通道（一次 8 字节 pread）
led8 set 0 200                # 写 0 号通道（pwrite，偏移=通道号）
led8 get 0
led8 all 64                   # ioctl SET_ALL
led8 off / led8 full          # ioctl OFF / FULL
led8 demo                     # 流水灯（每 120ms 一帧）
cat /dev/led8 | od -An -tu1   # 直接看寄存器文件
rmmod led8                    # /dev/led8 消失、设备号归还
```

一个进程开着 `/dev/led8` 时 `rmmod` 会被拒绝（`fops.owner = THIS_MODULE`），
可以顺手验证模块引用计数。

## 6. 用户态接口（/dev/led8）

| 操作 | 语义 |
|---|---|
| `read(fd, buf, n)` | 从通道 `*ppos` 读 n 个通道；到底返回 0 |
| `write(fd, buf, n)` | 从通道 `*ppos` 写 n 个通道；越界返回 `-ENOSPC` |
| `lseek(fd, off, SEEK_SET/CUR/END)` | 偏移=通道号，钳到 `[0, channels]` |
| `ioctl(GET_CHANNELS, &int)` | 通道数 |
| `ioctl(GET_ALL, &struct led8_state)` | 读全部通道 |
| `ioctl(SET_ALL, &struct led8_state)` | 写全部通道 |
| `ioctl(OFF/FULL)` | 全灭 / 全亮 |

## 7. 设备树属性

```dts
led8 {
    compatible = "work,led8";    // 与驱动 of_match_table 匹配
    status = "okay";
    channels = <8>;              // 1..16，默认 8
    default-brightness = <0>;    // 上电亮度 0..255
};
```

不需要 `reg`（不在真实总线上）、不需要 `gpios`/`pinctrl`（不占物理引脚）。

## 8. 与 gpio3a1（misc 版本）的差异

| 项目 | miscdevice | led8（裸 cdev） |
|---|---|---|
| 主设备号 | 固定 10 | `alloc_chrdev_region` 动态分配 |
| 注册 | `misc_register` 一行 | region + cdev + device 三步 |
| `/dev` 节点 | 框架建 | `device_create()` 建 |
| `private_data` | 框架设成 `&miscdev` | `open()` 里自己设 |
| 偏移语义 | `no_llseek` | 偏移=通道号，自己实现 llseek |

## 9. 下一步（接真实外设）

1. 把 `led8_hw_commit()` 换成 `i2c_smbus_write_i2c_block_data()`；
2. 设备树节点改成 `&i2c2 { pwm@40 { reg = <0x40>; ... }; }`；
3. probe 改成 `i2c_driver`（注意 6.1 里 `i2c_driver.remove` 返回 void）；
4. CLI 不用改：`/dev/led8` 的接口保持不变。

## 10. 代码跳转（clangd / VSCode）

驱动里全是 `#include <linux/...>` 和 `container_of` 这类内核符号，
clangd 必须拿到「内核真实编译参数」才能解析，否则整片标红、Ctrl+点击无效。
所以工程需要一份 `compile_commands.json`：

```bash
cd /build/work/led8
make compdb        # 生成 compile_commands.json（已被 .gitignore 忽略）
```

原理（`scripts/gen_compile_commands.sh`）：用 `V=1` 编一次模块，
截获内核真正执行的 gcc 命令，把临时目录路径换回工程真实路径，
再补一条 CLI 的编译命令，一起写成 JSON。

- 文件里是绝对路径（`/build/sdk/...`），换机器或换 SDK 路径后重跑一次；
- VSCode 装 clangd 扩展，Remote-SSH 连容器后打开 `led8.c`，
  等左下角索引完成即可跳转；没生效就执行 `clangd: Restart language server`；
- `.clangd` 里的 `CompileFlags.Remove` 负责过滤 clang 不认识的 gcc 专有参数
  （`-mstack-protector-guard=sysreg`、`-fno-allow-store-data-races` 等），不要删。

---

