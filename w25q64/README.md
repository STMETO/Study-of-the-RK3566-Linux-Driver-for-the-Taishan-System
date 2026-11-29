# w25q64 工程：spi_driver + 裸 cdev 字符设备驱动

## 1. 这个工程解决什么问题

前面三个工程一路走过来：GPIO（miscdevice）→ 虚拟 LED 调光板（platform + 裸 cdev）
→ EEPROM（i2c_driver + 裸 cdev）。这一版换到 **SPI 总线**，并且第一次用**真实外设**：
Winbond **W25Q64**（8MB SPI NOR Flash，JEDEC ID `0xEF4017`）。

| 工程 | 总线框架 | 字符设备 | 外设 |
|---|---|---|---|
| `led8` | platform | 裸 cdev | 无（内存模拟） |
| `at24c02` | i2c | 裸 cdev | AT24C02 |
| **`w25q64`** | **spi** | **裸 cdev** | **W25Q64** |

驱动里能看到 SPI 特有的东西：

- 一条 `spi_message` 可以挂多个 `spi_transfer`，**CS 在整条 message 期间一直是低电平**；
- NOR flash 的时序是"命令 + 3 字节地址 + 数据"，所以读操作要拆成两次 transfer
  （先发命令头，再收数据），两者之间 CS 不能抬起来；
- 每次编程/擦除前都要先发 `WREN`（0x06）把状态寄存器的 WEL 置 1，操作完再轮询 BUSY 位；
- NOR 只能把 1 写成 0，所以**擦除是独立操作**：驱动不做隐式擦除，"先擦后写"由应用层决定。

另外带了一个**假 SPI 控制器**（`harness/fake_spi_flash.c`）：它注册一个软件模拟的
`spi_controller`，背后是内存数组，能按 W25Q 时序应答 JEDEC/读/编程/擦除/读状态。
没有芯片也能在板子上把 `/dev/w25q64` 整条链路跑通。它和 `w25q64.ko` 是两个
**完全独立的模块**，真实硬件上不需要它。

## 2. 目录结构

```
w25q64/
├── Makefile                 统一入口：all / dtb / fake / compdb / verify / clean / help
├── .gitignore  .clangd      构建产物忽略 + clangd 参数修正
├── include/w25q64_uapi.h    驱动与 CLI 共用的 ioctl 定义
├── drivers/w25q64/
│   ├── w25q64.c             spi_driver + 裸 cdev 驱动
│   └── Kbuild               obj-m := w25q64.o
├── harness/
│   ├── fake_spi_flash.c     假 SPI 控制器 + 假 W25Q64（独立模块）
│   └── Kbuild               obj-m := fake-spi-flash.o
├── dts/
│   ├── w25q64-overlay.dts   overlay：spi3 下挂 flash@0，并 disable 板级 spidev
│   └── tspi-rk3566-w25q64.dts  备用：整颗板级 dts（#include 基准 dts 后追加）
├── apps/w25q64_cli/
│   ├── main.cpp             命令行主程序（C++17）
│   └── spi_flash.cpp/.hpp   设备操作的 RAII 封装
└── scripts/
    ├── verify_dtbo.sh       宿主机验证 overlay（fdtoverlay 合并后反编译断言）
    ├── gen_compile_commands.sh  生成 clangd 编译数据库
    ├── install_to_board.sh  打包 scp 到板子
    ├── set_overlay.sh       幂等写入 /boot/ubootEnv.txt 的 overlays=
    └── fake_spi.sh          板端一键加载假控制器 + 驱动
```

## 3. 编译与验证

```bash
cd /build/work/w25q64
make                 # out/w25q64.ko + out/w25q64.dtbo + out/w25q64_cli
make fake            # out/fake-spi-flash.ko（无硬件测试用）
make verify          # 不用板子：fdtoverlay 合并基准 dtb 并断言节点位置/属性
make dtb             # 可选：整颗板级 dtb（改 boot.img 时用）
make compdb          # 生成 compile_commands.json（clangd 跳转用）
```

`make verify` 会检查四件事：`compatible = "work,w25q64"`、`flash@0` 挂在
`spi@fe640000`（也就是 spi3）下、`reg = <0x00>`（CS0）、板级自带的 `spi_test@0`
已经被 `disabled`（否则 CS0 被 spidev 占着）。

## 4. 部署到板子

```bash
BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
```

它会把 `.ko` / `.dtbo` / `w25q64_cli`（以及可选的 `fake-spi-flash.ko`）传到板子
`/root/w25q64`，把 dtbo 放进 `/boot/overlays/`，把 CLI 装成 `/usr/bin/w25q64`。
然后开机 overlay 生效有两种办法：

```bash
/root/w25q64/set_overlay.sh      # 自动改 /boot/ubootEnv.txt 的 overlays=
sync && reboot
```

## 5. 板端验证：有芯片 / 没芯片两条路

### 有真实 W25Q64

接线（spi3 的 m1 复用，见 `rk3568-pinctrl.dtsi`）：

| 信号 | 引脚 |
|---|---|
| CLK | GPIO4_C2 |
| MOSI | GPIO4_C3 |
| MISO | GPIO4_C5 |
| CS0 | GPIO4_C6 |
| VCC | 3.3V |
| GND | GND |

```bash
insmod /root/w25q64/w25q64.ko
w25q64 info                 # 看到 JEDEC 0xEF4017 / 8MB / 4096 / 256 就对
w25q64 write 0x0 --text "hello w25q64"
w25q64 dump 0x0 64
w25q64 selftest --size 0x10000
```

### 没有芯片：假 SPI 控制器

```bash
/root/w25q64/fake_spi.sh           # 默认 8MB
/root/w25q64/fake_spi.sh 0x100000  # 也可以模拟 1MB
```

脚本会先 `insmod fake-spi-flash.ko`（多出一条 SPI 总线和一颗 `w25q64` 设备），
再 `insmod w25q64.ko`，等 `/dev/w25q64` 出现。之后上面的 CLI 命令照常能用。

卸载：

```bash
rmmod w25q64
rmmod fake-spi-flash
```

## 6. 用户态接口（/dev/w25q64）

`read()/write()` 的 `ppos` 就是 flash 内部地址，所以"顺序读"和"随机读"都只是
改一下文件偏移，不需要额外 ioctl。

| 操作 | 说明 |
|---|---|
| `read(fd, buf, n)` | 从 `*ppos` 读 n 字节；越界返回 0（EOF） |
| `write(fd, buf, n)` | 从 `*ppos` 编程 n 字节（**不擦除**，目标须为 0xFF）；越界 `-ENOSPC` |
| `lseek(fd, off, SEEK_SET/CUR/END)` | 钳在 `[0, size]` |
| `ioctl(GET_ID)` | JEDEC ID（`__u32`） |
| `ioctl(GET_SIZE)` | 容量字节数 |
| `ioctl(GET_SECTOR_SIZE)` | 4096 |
| `ioctl(GET_PAGE_SIZE)` | 256 |
| `ioctl(GET_STATUS)` | 状态寄存器 1（`__u8`） |
| `ioctl(GET_INFO)` | `struct w25q64_info` 一次取全 |
| `ioctl(ERASE_SECTOR, &addr)` | 擦 addr 所在 4KB 扇区（地址自动对齐） |
| `ioctl(ERASE_CHIP)` | 整片擦除 |

## 7. 设备树属性

```dts
&spi3 {
	#address-cells = <1>;
	#size-cells = <0>;

	spi_test@0 {
		reg = <0>;
		status = "disabled";   /* 让出 CS0，否则 spidev 会占着 */
	};

	flash@0 {
		compatible = "work,w25q64";
		reg = <0>;
		spi-max-frequency = <10000000>;
		status = "okay";
	};
};
```

`size` / `pagesize` 可选，覆盖驱动里根据 JEDEC 自动识别的值。

## 8. 驱动里的四个关键点

1. **CS 跨越多个 transfer**：读数据是一条 message + 两个 transfer，`spi_sync()` 保证
   整个 message 期间 CS 不抬起，这正是 NOR 读时序要求的。
2. **WREN → 编程 → 等 BUSY**：漏发 WREN 的话，真芯片不会写进去，假控制器也会拒绝写，
   两种环境都能暴露这个错误。
3. **驱动不隐式擦除**：`write()` 就是页编程；要覆盖已有数据必须由应用层先擦扇区。
   CLI 的 `write` 默认走"读-改-擦-写"，把整个扇区读出来、改掉目标字节、擦除、写回。
4. **DMA 安全**：`spi_sync()` 里缓冲区要交给 DMA 映射，栈上的数组不行，
   所以 `w25q64_sync()` 统一 kmalloc 拷贝一次，调用者可以放心用栈数组写命令。

## 9. 与 at24c02 的差异

| 对比项 | at24c02 | w25q64 |
|---|---|---|
| 总线框架 | `i2c_driver` | `spi_driver` |
| 匹配表 | `of_match_table` + `i2c_device_id` | `of_match_table` + `spi_device_id` |
| probe 参数 | `(client, id)` | `(spi, id)` |
| 传输方式 | `i2c_smbus_*` 单次事务 | 自己拼 `spi_transfer` / `spi_message` |
| 擦除 | 不需要（写即覆盖） | 必须单独擦扇区 |
| 写时序 | 按页切分 + tWR 延时 | WREN + 页编程 + 轮询 BUSY |
| 字符设备部分 | 完全一样 | 完全一样 |

## 10. 代码跳转（clangd）

```bash
make compdb
```

`compile_commands.json` 里有四条记录：驱动、假控制器（两条都是从内核 `V=1` 编译日志里
截获的真实命令），以及 `main.cpp`、`spi_flash.cpp`（普通 `g++ -std=c++17` 命令）。
VSCode 里如果没生效，执行 `clangd: Restart language server`。

---

