# vloop：文件后端的块设备（loop 风格）

vblk 把内存当盘，这个工程把**一个普通文件**当盘。

为什么要走这一步：

- 内存盘永远碰不到「块设备 I/O 要落到文件系统上」这件事；
- 一旦后端是文件，就会撞上页缓存、回写、块设备与文件系统相互嵌套（mkfs.ext4 跑在
  vloop 上，而 vloop 的读写又落到 rootfs 文件里）、打开/关闭顺序、短读短写、
  后备存储容量变化……这些是真实 loop 设备存在的原因，也是面试/实战里最容易出事的地方；
- 内核里对应的是 `drivers/block/loop.c`（几乎最复杂的块设备驱动之一），
  我们用 ~800 行把它的骨架复刻出来。

## 1. 和 loop / vblk 的关系

| | vblk | **vloop（本工程）** | loop（内核） |
|---|---|---|---|
| 后端 | vmalloc 内存 | 普通文件（`kernel_read/kernel_write`） | 普通文件 / 块设备 |
| 块层模型 | blk-mq | blk-mq | blk-mq |
| 完成方式 | `queue_rq` 里同步做完 | `queue_rq` 只排队，worker 里做 | worker 里做 |
| 容量 | 固定（模块参数） | 可 truncate 动态改 | `LOOP_SET_CAPACITY` |
| DISCARD | memset 0 | `fallocate(PUNCH_HOLE)`，失败退化清零 | 支持 |
| FLUSH | 无 | `vfs_fsync` | 支持 |
| 分区 | minors=1 | minors=1（下一版可加） | 支持 |

## 2. 目录结构

```
vloop/
├── Makefile                        # 和 vblk 同构：staging 编译，不污染内核树
├── .clangd / .gitignore            # clangd 过滤内核私有参数 / 忽略构建产物
├── README.md
├── include/
│   └── vloop_uapi.h                # 公共 ABI：ioctl + struct vloop_stats
├── drivers/vloop/
│   ├── vloop.c                     # 驱动主体（约 800 行，中文注释）
│   └── Kbuild
├── dts/
│   ├── vloop-overlay.dts           # 推荐：overlay，U-Boot 加载
│   └── tspi-rk3566-vloop.dts       # 备用：整颗 dts
├── apps/vloop_cli/
│   └── vloop_cli.c                 # C 写的测试工具
└── scripts/
    ├── verify_dtbo.sh              # 离线校验 overlay 合并结果（8 项断言）
    ├── gen_compile_commands.sh     # 生成 clangd 跳转数据库
    ├── set_overlay.sh              # 板端：把 dtbo 加进 ubootEnv overlays
    ├── install_to_board.sh         # 板端：scp 部署
    └── vloop_test.sh               # 板端：一键自测（写读/zero/trim/truncate/ext4）
```

## 3. 编译与验证

```bash
make                # 驱动 ko + overlay dtbo + CLI
make W=1            # 内核侧多一层警告（应 0 warning）
make verify         # fdtoverlay 合并基准 dtb，8 项断言
make dtb            # 备用：整颗设备树
make compdb         # 生成 compile_commands.json（clangd 跳转用）
make clean
```

`make verify` 的 8 项断言：

| # | 断言 | 说明 |
|---|---|---|
| 1 | 节点名 `vloop {` | 纯虚拟设备，不带 `@地址` |
| 2 | `compatible = "work,vloop"` | 与驱动 of_match 表一致 |
| 3 | `status = "okay"` | |
| 4 | `size-mb = <0x8>` | 后端文件不存在时的初始大小 |
| 5 | `backing-file = "/root/vloop.img"` | 后端文件路径，字符串属性 |
| 6 | 无 `reg` | 设备树里没有地址 |
| 7 | 无 `pinctrl-0` | 不占引脚 |
| 8 | 无 `interrupts` | 没有中断 |

## 4. 部署

```bash
BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
```

板上：

```bash
# 方式 A：直接模块参数加载（不需要 DT，最快）
insmod /root/vloop/vloop.ko backing_file=/root/vloop.img size_mb=8
lsblk
vloop info

# 方式 B：走设备树
/root/vloop/scripts/set_overlay.sh
reboot
```

## 5. 板端测试

```bash
/root/vloop/scripts/vloop_test.sh 8
```

它做八件事：insmod → 找 `/dev/vloopN` → `info/stat/backing` → 写读校验 →
`dd + sha256sum` 对照 → zero/trim → truncate 扩容 → `mkfs.ext4` + mount + 读写 → rmmod。

手动对照（和 loop 一样）：

```bash
vloop write 0 1M 7        # 写 1 MiB 图案
vloop verify 0 1M 7       # 读回比对
vloop truncate 32M        # 后端文件与块设备容量一起变成 32 MiB
vloop backing             # 看 /sys/block/vloop0/backing
vloop bench --size 8 --rand 2000
```

## 6. 接口

### 6.1 块层标准接口（CLI 用的就是这些）

| ioctl | 作用 | 驱动侧对应 |
|---|---|---|
| `BLKGETSIZE64` | 容量（字节） | `set_capacity` |
| `BLKSSZGET` | 逻辑块大小 | `blk_queue_logical_block_size` |
| `BLKZEROOUT` | 范围清零 | `REQ_OP_WRITE_ZEROES` |
| `BLKDISCARD` | 范围 discard | `REQ_OP_DISCARD` → `fallocate(PUNCH_HOLE)` |
| `BLKFLSBUF` | 刷块设备缓存 | 配合 `vfs_fsync` |

### 6.2 私有 ioctl

| ioctl | 方向 | 说明 |
|---|---|---|
| `VLOOP_IOC_GET_STATS` | `_IOR('L',0x01,struct vloop_stats)` | 读驱动统计 |
| `VLOOP_IOC_TRUNCATE` | `_IOW('L',0x02,__u64)` | 改后端文件大小并更新容量（≈ `LOOP_SET_CAPACITY`） |

### 6.3 sysfs

| 文件 | 说明 |
|---|---|
| `/sys/block/vloop0/backing` | 后端文件路径 |
| `/sys/block/vloop0/stats` | reads/writes/bytes/flushes/discards/zeroes |
| `/sys/block/vloop0/stat` | 块层自带统计（会被 mount/mkfs 触发） |

## 7. 设备树属性

| 属性 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `compatible` | string | - | 必须 `"work,vloop"` |
| `backing-file` | string | 无（可用模块参数） | 后端文件，不存在时按 `size-mb` 创建 |
| `size-mb` | u32 | 8 | 后端文件不存在/为空时的初始大小（MiB） |
| `status` | string | - | `"okay"` |

## 8. 四个关键点（最容易被问到）

1. **`queue_rq` 不能睡眠，所以必须异步**
   `kernel_read/kernel_write` 会睡眠，而 `queue_rq` 可能在中断/原子上下文。
   这个工程的做法：`queue_rq` 只 `blk_mq_start_request` + `queue_work`，
   真正的 I/O 在单线程 workqueue 里做，做完 `blk_mq_end_request`。
   单线程队列同时保证同一 `vloop0` 上的 I/O 顺序。

2. **每请求的私有数据用 tag_set 的 `cmd_size`（PDU）**
   `blk_mq_alloc_tag_set` 时给 `cmd_size = sizeof(struct vloop_cmd)`，
   `queue_rq` 里 `blk_mq_rq_to_pdu(rq)` 直接拿到挂在 request 尾巴上的结构体，
   省掉每 I/O 一次 `kmalloc`，也不占用 `rq->queuelist`。

3. **块设备嵌入文件系统是允许的，但要防"自己等自己"**
   vloop 的后端文件在 rootfs（ext4）上；如果 vloop0 上再跑 mkfs.ext4，
   就是"块设备 I/O → 文件 I/O"，实现上完全合法（loop 就这么用），
   但要注意：
   - 后端文件所在文件系统在 vloop I/O 完成前不能被卸载（`del_gendisk` 会等在途 I/O 结束）；
   - `remove` 的顺序必须是 `del_gendisk` → `destroy_workqueue` → `put_disk` → ...
     反过来会 UAF（worker 还在用 disk）。

4. **容量变化要通知块层**
   改文件大小后必须 `set_capacity_and_notify(disk, sectors)`，
   否则块层还按旧容量算 `pgoff`，会在边界上越界或读不到新区域。

## 9. 和 vblk 的差异表

| 点 | vblk | vloop |
|---|---|---|
| 后端 | vmalloc | 文件（`kernel_read/write`） |
| `queue_rq` | 同步完成 | 排队 + worker |
| 私有数据 | 无 | PDU（`cmd_size`） |
| FLUSH | 直接成功 | `vfs_fsync` |
| DISCARD | memset 0 | `fallocate(PUNCH_HOLE)`，失败退化清零 |
| 动态容量 | 无 | `VLOOP_IOC_TRUNCATE` + `set_capacity_and_notify` |
| sysfs | stats | stats + backing |
| 依赖文件系统 | 无 | 有（后端文件所在 fs） |

## 10. clangd 跳转

`#include "vloop_uapi.h"`、`VLOOP_IOC_*` 跳不动时：

```bash
make compdb          # 重新生成 compile_commands.json
```

然后 VSCode 命令面板执行 **clangd: Restart language server**。
根因见 `scripts/gen_compile_commands.sh` 头部注释：clangd 需要真实的 `-I` 和内核宏。
