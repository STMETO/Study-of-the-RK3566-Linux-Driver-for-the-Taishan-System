# at24c02 工程：i2c_driver + 裸 cdev 字符设备驱动

## 1. 这个工程解决什么问题

led8 学的是 **platform** 框架：设备是自己"编"出来的，probe 的参数是
`platform_device`。at24c02 把"设备从哪来"换成一条真实的 **I2C 总线**：

```
设备树 eeprom@50 节点
     │  i2c 核心解析（i2c_register_adapter / of_i2c_register_devices）
     ▼
i2c_client（总线上的一颗从设备）
     │  按 compatible / i2c_device_id 匹配
     ▼
at24c02_probe(client, id)
     │
     ▼
alloc_chrdev_region → cdev_init → cdev_add → device_create  →  /dev/at24c02
```

也就是说：**字符设备那一半（cdev/fops/ioctl）一个字都没变，变的只是
"设备对象从 platform_device 换成了 i2c_client"**。把两份驱动摆在一起看，
就能理解 Linux 驱动"总线框架负责发现设备、字符设备框架负责暴露接口"的分层。

硬件是 **AT24C02**：I2C 地址 0x50、256 字节、页大小 8、写周期最大 5ms，
接在泰山派的 **i2c2**（`i2c@fe5b0000`，引脚 GPIO0_B5=SCL / GPIO0_B6=SDA）。
没有真实芯片也不要紧——内核自带 `i2c-stub`，可以凭空造一条假 I2C 总线
把整条链路跑通（见第 5 节）。

## 2. 目录结构

```
at24c02/
├── Makefile                     统一构建入口（逻辑与 gpio3a1 / led8 相同）
├── .gitignore / .clangd
├── include/
│   └── at24c02_uapi.h           ioctl 编号 + struct at24c02_info（驱动与 CLI 共用）
├── drivers/at24c02/
│   ├── at24c02.c                驱动本体（逐行中文注释）
│   └── Kbuild                   obj-m := at24c02.o
├── dts/
│   ├── at24c02-overlay.dts      主方案：&i2c2 下加 eeprom@50，U-Boot 启动时合并
│   └── tspi-rk3566-at24c02.dts  备用：把节点直接编进整颗板级 dtb
├── apps/at24c02_cli/
│   └── at24c02_cli.c            CLI：info/read/write/dump/erase/bench
├── scripts/
│   ├── verify_dtbo.sh           宿主机 fdtoverlay 验证 overlay
│   ├── install_to_board.sh      ssh 部署到板子
│   ├── set_overlay.sh           板端登记 /boot/ubootEnv.txt
│   ├── fake_i2c.sh              i2c-stub 无硬件测试
│   └── gen_compile_commands.sh  生成 clangd 编译数据库
├── out/                         构建产物（git 忽略）
└── build/                       Kbuild 临时目录（构建结束自动删除）
```

## 3. 编译与验证

```bash
cd /build/work/at24c02

make            # out/at24c02.ko + out/at24c02.dtbo + out/at24c02_cli
make stub       # 可选：out/i2c-stub.ko（板端无硬件测试用）
make dtb        # 可选：out/tspi-rk3566-at24c02.dtb（整颗板级 dtb）
make verify     # 不需要板子：合并 dtbo 进基准 dtb 并断言节点
make compdb     # 生成 compile_commands.json（clangd 跳转）
make clean
```

`make verify` 会断言三件事：`compatible = "work,at24c02"`、
`eeprom@50` 确实位于 `i2c@fe5b0000` 之下、`reg = <0x50>`，
并打印合并后的节点。

## 4. 部署到板子

```bash
BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
```

脚本拷 `at24c02.ko`（和可选的 `i2c-stub.ko`）、`at24c02.dtbo`、`at24c02_cli`
到板子 `/root/at24c02/`，把 dtbo 放进 `/boot/overlays/`，CLI 装成
`/usr/bin/at24c02`，并提示你执行 `set_overlay.sh` + 重启。

## 5. 板端验证：有芯片 / 没芯片两条路

### 有真实 EEPROM

```bash
reboot                                  # 让 U-Boot 合并 overlay
ls /proc/device-tree/i2c@fe5b0000/      # 应该能看到 eeprom@50
i2cdetect -y 2                          # i2c-tools：地址 0x50 有应答
insmod /root/at24c02/at24c02.ko
dmesg | tail                            # "device replied, byte[0] = ..."
at24c02 info
at24c02 write 0x10 41 42 43 44
at24c02 read  0x10 8
at24c02 bench                           # 整片写 + 回读校验 + 计时
```

### 没有芯片：i2c-stub 假总线

```bash
cd /root/at24c02
./fake_i2c.sh
```

它做四件事：`insmod i2c-stub.ko chip_addr=0x50` 造一条假总线 →
在找到的那条总线上 `new_device` 一个 0x50 设备 →
`insmod at24c02.ko` → 等 `/dev/at24c02` 出现并打印 dmesg。
之后 `at24c02 bench` 一样能跑（只是数据在内存里，掉电即失）。

> i2c-stub 不模拟 tWR 延时，所以 bench 会比真实芯片快很多，这是正常的。

## 6. 用户态接口（/dev/at24c02）

| 操作 | 语义 |
|---|---|
| `read(fd, buf, n)` | 从 EEPROM 地址 `*ppos` 读 n 字节；到底返回 0 |
| `write(fd, buf, n)` | 从地址 `*ppos` 写 n 字节；越界返回 `-ENOSPC` |
| `lseek(fd, off, SEEK_SET/CUR/END)` | 偏移=EEPROM 地址，钳到 `[0, size]` |
| `ioctl(GET_SIZE/GET_PAGE_SIZE/GET_ADDR, &int)` | 容量 / 页大小 / 从机地址 |
| `ioctl(GET_INFO, &struct at24c02_info)` | 一次拿回全部参数 |
| `ioctl(ERASE)` | 整片擦成 0xFF（32 页 × 5ms ≈ 160ms） |

## 7. 设备树属性

```dts
&i2c2 {
    status = "okay";
    #address-cells = <1>;
    #size-cells = <0>;
    clock-frequency = <100000>;

    at24c02: eeprom@50 {
        compatible = "work,at24c02";   // 与 of_match_table 匹配
        reg = <0x50>;                  // I2C 从机地址
        size = <256>;                  // 自定义属性：容量
        pagesize = <8>;                // 自定义属性：页大小
        status = "okay";
    };
};
```

`size` / `pagesize` 是驱动私有属性，由 `at24c02_probe()` 里的
`of_property_read_u32()` 解析；换 24C01（128 字节）只改 `size`，驱动不用重编。

## 8. 驱动里的四个关键点

1. **页写不能跨页**：AT24C02 一次页写越过页边界会"绕回"本页开头，
   所以 `at24c02_write_range()` 必须按 `page_size` 切分。
2. **每次写后等 tWR**：芯片内部擦写期间不响应 I2C，固定 `msleep(5)`。
3. **`i2c_driver.remove` 返回 void**（6.1），而 `platform_driver.remove` 返回 int——
   从 led8 迁移过来最容易踩的差异。
4. **两张匹配表**：`of_match_table` 走设备树；`i2c_device_id` 走
   `sysfs new_device`（`fake_i2c.sh` 就靠这条路径，不需要设备树节点）。

## 9. 与 led8 的差异

| 项目 | led8（platform） | at24c02（i2c） |
|---|---|---|
| 设备来源 | 自己注册 `platform_device` | 设备树节点 → i2c 核心 → `i2c_client` |
| probe 参数 | `platform_device *` | `i2c_client *` + `i2c_device_id *` |
| remove 返回值 | `int` | `void` |
| 匹配方式 | `of_match_table` | `of_match_table` + `i2c_device_id` |
| 访问硬件 | 直接读写内存寄存器 | `i2c_smbus_*`（真正的总线事务） |
| 字符设备部分 | 完全一样 | 完全一样 |

## 10. 代码跳转（clangd）

```bash
make compdb
```

生成的 `compile_commands.json` 里，驱动那条命令是从内核 `V=1` 编译日志里
截获的真实 gcc 命令行（含上百个 `-I`/`-D`），CLI 那条是普通 gcc 命令。
VSCode 里如果没生效，执行 `clangd: Restart language server`。

---

