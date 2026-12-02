#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# vblk_test.sh - 板端一键测试（buildroot 的 sh 是 busybox，注意别用 bashism）
#
# 覆盖：
#   1. insmod + 看 dmesg 里注册的主设备号/磁盘名
#   2. lsblk / sysfs 确认容量与块大小
#   3. dd 写 + sha256sum 校验（数据通路）
#   4. 驱动统计增长（自定义 sysfs stats）
#   5. mkfs.ext4 + mount + 读写（证明它是一块真"盘"，不只是能 dd）
#   6. 丢弃/清零路径（BLKDISCARD / BLKZEROOUT）
#   7. rmmod 清理
set -e

DEV=${DEV:-/dev/vblk0}
MOD=${MOD:-./vblk.ko}
MNT=/mnt/vblk_test

echo "== 1. 加载模块 =="
insmod "$MOD" || { echo "insmod 失败（可能已经加载）"; }
dmesg | tail -5

echo
echo "== 2. 确认磁盘 =="
lsblk -o NAME,SIZE,MAJ:MIN | grep -E 'vblk|NAME' || true
echo "--- /sys/block/vblk0/ ---"
ls /sys/block/vblk0/ | head -20
cat /sys/block/vblk0/size
cat /sys/block/vblk0/queue/logical_block_size

echo
echo "== 3. dd 写 + 读回校验 =="
dd if=/dev/urandom of=/tmp/vblk_src bs=1M count=4 2>/dev/null
dd if=/tmp/vblk_src of="$DEV" bs=1M count=4 conv=fsync 2>/dev/null
dd if="$DEV" of=/tmp/vblk_dst bs=1M count=4 2>/dev/null
if cmp -s /tmp/vblk_src /tmp/vblk_dst; then
	echo "[ok] dd 读写一致 sha256=$(sha256sum /tmp/vblk_src | cut -c1-16)..."
else
	echo "[FAIL] dd 读写不一致"
	exit 1
fi

echo
echo "== 4. 驱动统计 =="
cat /sys/block/vblk0/stats
cat /sys/block/vblk0/stat

echo
echo "== 5. mkfs.ext4 + mount（证明是块设备而不是字符设备）=="
mkfs.ext4 -F -q "$DEV"
mkdir -p "$MNT"
mount "$DEV" "$MNT"
echo "hello vblk" > "$MNT/hello.txt"
sync
umount "$MNT"
mount "$DEV" "$MNT"
cat "$MNT/hello.txt"
umount "$MNT"
echo "[ok] ext4 挂载/读写/重挂载都通过"

echo
echo "== 6. zeroout / discard =="
if command -v vblk >/dev/null 2>&1; then
	vblk zero 0 4096
	vblk trim 0 4096 || echo "(discard 不支持也算正常)"
else
	echo "(没有 /usr/bin/vblk，跳过)"
fi

echo
echo "== 7. 卸载模块 =="
umount "$MNT" 2>/dev/null || true
rmdir "$MNT" 2>/dev/null || true
rm -f /tmp/vblk_src /tmp/vblk_dst
rmmod vblk
dmesg | tail -3

echo
echo "vblk_test.sh 全部完成"
