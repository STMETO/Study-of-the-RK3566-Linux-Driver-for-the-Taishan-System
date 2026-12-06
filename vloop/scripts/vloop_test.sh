#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# vloop_test.sh - 板子上的一键自测
#
# 覆盖：
#   1) 加载 + 看 dmesg
#   2) info / stat / backing
#   3) 写读校验（含 page cache 回读写错）
#   4) 和 dd + sha256sum 对照
#   5) BLKZEROOUT / BLKDISCARD
#   6) truncate 扩容（vloop 特有）
#   7) mkfs.ext4 + mount + 文件读写 + umount
#   8) 卸载
#
# 用法：./vloop_test.sh [后端文件大小 MiB，默认 8]

set -e

SIZE_MB="${1:-8}"
IMG="/root/vloop_test.img"
MNT="/mnt/vloop_test"
DEV=""

log() { echo; echo "===== $* ====="; }

log "0. 清理旧状态"
umount "$MNT" 2>/dev/null || true
rmmod vloop 2>/dev/null || true
rm -f "$IMG"

log "1. insmod vloop.ko backing_file=$IMG size_mb=$SIZE_MB"
insmod vloop.ko backing_file="$IMG" size_mb="$SIZE_MB"
sleep 0.3
dmesg | tail -5

log "2. 找设备节点"
for i in 0 1 2 3; do
	if [ -b "/dev/vloop$i" ]; then
		DEV="/dev/vloop$i"
		break
	fi
done
[ -n "$DEV" ] || { echo "没找到 /dev/vloopN"; exit 1; }
echo "设备: $DEV"
lsblk -o NAME,SIZE,TYPE,MOUNTPOINT | grep -i vloop || true

log "3. info / stat / backing"
vloop -d "$DEV" info
vloop -d "$DEV" backing
vloop -d "$DEV" stat

log "4. 写读校验（1 MiB）"
vloop -d "$DEV" write 0 1M 7
vloop -d "$DEV" verify 0 1M 7

log "5. dd + sha256sum 对照（偏移 8K 处 512K）"
dd if=/dev/urandom of=/tmp/vloop_src.bin bs=512K count=1 status=none
dd if=/tmp/vloop_src.bin of="$DEV" bs=512 count=1024 seek=16 conv=fsync status=none
sync
dd if="$DEV" of=/tmp/vloop_dst.bin bs=512 count=1024 skip=16 status=none
s1="$(sha256sum /tmp/vloop_src.bin | cut -d' ' -f1)"
s2="$(sha256sum /tmp/vloop_dst.bin | cut -d' ' -f1)"
echo "src=$s1"
echo "dst=$s2"
[ "$s1" = "$s2" ] || { echo "dd 校验失败"; exit 1; }
rm -f /tmp/vloop_src.bin /tmp/vloop_dst.bin

log "6. zero / trim"
vloop -d "$DEV" zero 0 64K
vloop -d "$DEV" trim 0 64K

log "7. truncate 扩容（$SIZE_MB MiB -> $((SIZE_MB * 2)) MiB）"
vloop -d "$DEV" truncate "$((SIZE_MB * 2))M"
lsblk -o NAME,SIZE "$DEV" || true
backing_size="$(stat -c %s "$IMG")"
echo "后端文件大小: $backing_size"

log "8. mkfs.ext4 + mount + 读写"
[ -d "$MNT" ] || mkdir -p "$MNT"
mkfs.ext4 -F -q "$DEV"
mount "$DEV" "$MNT"
echo "hello from vloop" > "$MNT/hello.txt"
cat "$MNT/hello.txt"
sync
umount "$MNT"
echo "ext4 挂载读写 OK"

log "9. 卸载"
vloop -d "$DEV" stat
rmmod vloop
dmesg | tail -3
rm -f "$IMG"
echo
echo "===== vloop_test: all steps passed ====="
