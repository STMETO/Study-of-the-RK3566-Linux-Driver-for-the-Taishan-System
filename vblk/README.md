# vblk 工程：blk-mq + 虚拟 RAM 块设备驱动

> 学习路线上的第 11 个工程。前面 10 个都是字符设备（cdev / input / IIO /
> rtc / watchdog），这个工程第一次进入**块设备**世界。

## 1. 这个工程解决什么问题

块设备和字符设备最大的区别：**块设备不实现 read/write**。

```
字符设备：  app -> read()/write() -> fops.read/fops.write -> 硬件
块设备：    app -> read()/write()
                 -> 页缓存（page cache）
                 -> 通用块层（bio / request）
                 -> 驱动 queue_rq()（blk-mq）或 submit_bio()（bio-based）
                 -> 硬件
```

- 用户态 `read()/write()` 进的是**页缓存**，命中缓存根本不会进驱动。
- 驱动侧只实现"队列"：块层把 I/O 打包成 `struct request`（blk-mq）或
  `struct bio`（bio-based），驱动负责把数据搬进/搬出后端存储。
- 除了 READ/WRITE，块层还会下发 FLUSH / DISCARD / WRITE_ZEROES，
  驱动必须逐个处理，否则会被当成 I/O 错误。

本工程用 **blk-mq** 模型（eMMC / NVMe / virtio-blk 都是这个模型），
后端是 vmalloc 出来的一块内存，所以不需要任何硬件。

> 对照教材：`drivers/block/brd.c`（/dev/ram0）是 bio-based 的写法，
> 同一个功能两种模型，可以对着看。

板载的 eMMC（`/dev/mmcblk0`）是系统盘，**不要动**；本工程用
`register_blkdev(0, "vblk")` 动态申请主设备号，磁盘名 `vblk0`，
不会和现有设备冲突。

## 2. 目录结构

```
vblk/
├── Makefile                          # all / dtb / verify / compdb / clean
├── .clangd                           # clangd 参数过滤
├── .gitignore
├── include/
│   └── vblk_uapi.h                   # 共享 ABI：VBLK_IOC_GET_STATS、struct vblk_stats
├── drivers/vblk/
│   ├── vblk.c                        # 驱动本体（platform + blk-mq）
│   └── Kbuild                        # obj-m := vblk.o
├── dts/
│   ├── vblk-overlay.dts              # 只加节点，不依赖符号表
│   └── tspi-rk3566-vblk.dts          # 备用：整颗设备树
├── apps/vblk_cli/
│   └── vblk_cli.c                    # C 写的 CLI（标准块设备接口）
├── scripts/
│   ├── verify_dtbo.sh                # fdtoverlay + 7 项断言
│   ├── gen_compile_commands.sh       # 生成 clangd 编译数据库
│   ├── set_overlay.sh                # 写 /boot/ubootEnv.txt
│   ├── install_to_board.sh           # scp 到板子
│   └── vblk_test.sh                  # 板端一键测试
└── out/                              # 编译产物（被 .gitignore 忽略）
```

## 3. 编译与验证

```bash
cd /build/work/vblk

make            # out/vblk.ko + out/vblk.dtbo + out/vblk_cli
make dtb        # out/tspi-rk3566-vblk.dtb（整颗设备树，备用）
make verify     # fdtoverlay 合并 overlay + 7 项断言
make compdb     # 生成 compile_commands.json（clangd 跳转）
make clean
```

`make verify` 的 7 项断言：

| # | 断言 | 说明 |
|---|------|------|
| 1 | 节点名没有 `@地址` | 平台设备没有 reg |
| 2 | `compatible = "work,vblk"` | 和驱动 of_match 对上 |
| 3 | `status = "okay"` | 节点有效 |
| 4 | `size-mb = <0x10>` | 16 MiB |
| 5 | 没有 `reg` | 不是总线设备 |
| 6 | 没有 `pinctrl-0` | 不占引脚 |
| 7 | 没有 `interrupts` | 没有中断 |

## 4. 部署到板子

```bash
./scripts/install_to_board.sh            # 默认 root@192.168.1.100
```

板端：

```bash
/root/vblk/set_overlay.sh                # 让 U-Boot 加载 vblk.dtbo（一次）
reboot

ls /sys/firmware/devicetree/base/ | grep vblk
insmod /root/vblk/vblk.ko
```

## 5. 板端测试

```bash
/root/vblk/vblk_test.sh
```

脚本顺序：insmod -> lsblk -> dd 写读 + cmp -> 驱动统计 -> mkfs.ext4 挂载
读写 -> zeroout/discard -> rmmod。

常用命令：

```bash
lsblk -o NAME,SIZE,MAJ:MIN        # 看到 vblk0 16M
cat /sys/block/vblk0/stats        # 驱动自定义统计
dd if=/dev/urandom of=/dev/vblk0 bs=1M count=4 conv=fsync
dd if=/dev/vblk0 of=/tmp/x bs=1M count=4
mkfs.ext4 /dev/vblk0 && mount /dev/vblk0 /mnt && touch /mnt/a && umount /mnt
```

## 6. 接口表

### CLI 命令

| 命令 | 底层接口 | 说明 |
|------|----------|------|
| `info` | BLKGETSIZE64 / BLKSSZGET / BLKGETSIZE + VBLK_IOC_GET_STATS | 容量、块大小、统计 |
| `stat` | 读 `/sys/block/vblk0/{stat,stats}` | 块层统计 + 驱动统计 |
| `write <off> <len> [seed]` | pwrite | 写图案数据 |
| `read <off> <len>` | pread + hexdump | 读并显示 |
| `verify <off> <len>` | pwrite + pread + memcmp | 自校验 |
| `zero <off> <len>` | BLKZEROOUT | 触发 WRITE_ZEROES |
| `trim <off> <len>` | BLKDISCARD | 触发 DISCARD |
| `flush` | fsync + BLKFLSBUF | 清页缓存 |
| `bench [--size MiB] [--rand N]` | pwrite/pread | 顺序带宽 + 4K 随机读 IOPS |

### 驱动私有 ioctl

| 宏 | 方向 | 说明 |
|----|------|------|
| `VBLK_IOC_GET_STATS` | `_IOR('V', 0x01, struct vblk_stats)` | 读驱动统计 |

### sysfs

| 路径 | 来源 | 说明 |
|------|------|------|
| `/sys/block/vblk0/size` | 块层 | 512 字节扇区数 |
| `/sys/block/vblk0/stat` | 块层 | 读写完成次数/扇区数 |
| `/sys/block/vblk0/queue/*` | 块层 | 逻辑块大小、调度器等 |
| `/sys/block/vblk0/stats` | 驱动自定义 | reads/writes/bytes/discards/... |

## 7. 设备树属性

```dts
vblk: vblk {
    compatible = "work,vblk";
    size-mb = <16>;       /* 容量，默认 16 MiB，1..1024 */
    status = "okay";
};
```

没有 `reg` / `pinctrl` / `interrupts`，因为它不挂在任何总线上，也不占引脚。

## 8. 四个关键点

1. **blk-mq 的三件套**：`blk_mq_alloc_sq_tag_set()`（队列深度）→
   `blk_mq_alloc_disk()`（gendisk + request_queue）→ `add_disk()`。
   少一步后面都会崩。

2. **queue_rq 是唯一入口**：所有 I/O 都进 `queue_rq()`，
   必须 `blk_mq_start_request()` 开头、`blk_mq_end_request()` 结尾。

3. **按 req_op 分派**：READ/WRITE 之外还有 FLUSH/DISCARD/WRITE_ZEROES，
   不处理的就返回 `BLK_STS_NOTSUPP`，别当成读写硬搬。

4. **页缓存会骗人**：想验证数据真的落到驱动，读之前要 `BLKFLSBUF`
   （CLI 的 `flush` / `bench` 已经处理）。

## 9. 与前几个工程的差异

| 维度 | 字符设备（led8/w25q64/...） | vblk（块设备） |
|------|------------------------------|-----------------|
| 用户态入口 | open("/dev/xxx") + read/write/ioctl | open("/dev/vblk0") + 普通 read/write + 块 ioctl |
| 驱动入口 | fops.read / fops.write | `blk_mq_ops.queue_rq` |
| 设备号 | `alloc_chrdev_region` | `register_blkdev` + gendisk |
| 设备模型 | cdev + device_create | gendisk + `device_add_disk` |
| 缓存 | 无 | 页缓存 + 块层合并/排序 |
| 数据单位 | 字节 | 扇区（512B）/ request |
| 分区 | 无 | 可以（本工程 minors=1 不分） |

## 10. clangd 跳转

```bash
make compdb
clangd --check=drivers/vblk/vblk.c
clangd --check=apps/vblk_cli/vblk_cli.c
```

两条记录分别在 `/build/sdk/kernel` 和工程根目录下执行，输出
`All checks completed, 0 errors` 即正常。如果跳转失效，先确认
`compile_commands.json` 存在（它被 .gitignore 忽略，换机器/切换分支后要重建）。
