#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# install_to_board.sh - 把驱动、overlay、CLI 传到板子上
#
# 用法：
#   BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
#
# 做的事：
#   1. scp gpio_key.ko / gpio_key.dtbo / gpio_key_cli 到板子的 /root/gpio_key
#   2. 把 dtbo 放进 /boot/overlays/
#   3. 把 CLI 装到 /usr/bin/gpio_key（方便直接敲）
#   4. 提示你改 /boot/ubootEnv.txt 并重启
set -euo pipefail

BOARD=${BOARD:-root@192.168.1.100}
DEST=${DEST:-/root/gpio_key}

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=$ROOT/out

KO=$OUT/gpio_key.ko
DTBO=$OUT/gpio_key.dtbo
CLI=$OUT/gpio_key_cli

die() {
	echo "install: $*" >&2
	exit 1
}

[ -f "$KO" ]   || die "找不到 $KO，先在宿主机上 make"
[ -f "$DTBO" ] || die "找不到 $DTBO，先在宿主机上 make"
[ -f "$CLI" ]  || die "找不到 $CLI，先在宿主机上 make"

echo "==> 目标板: $BOARD"
echo "==> 设备端目录: $DEST"

ssh "$BOARD" "mkdir -p '$DEST'"

echo "==> 拷贝文件"
scp -q "$KO" "$DTBO" "$CLI" "$BOARD:$DEST/"
scp -q "$ROOT/scripts/set_overlay.sh" "$ROOT/scripts/key_test.sh" "$BOARD:$DEST/"

echo "==> 板端安装"
ssh "$BOARD" "
	set -e
	mkdir -p /boot/overlays
	cp '$DEST/gpio_key.dtbo' /boot/overlays/
	cp '$DEST/gpio_key_cli' /usr/bin/gpio_key
	chmod +x /usr/bin/gpio_key '$DEST/set_overlay.sh' '$DEST/key_test.sh'
	echo '  /boot/overlays/gpio_key.dtbo 已就位'
	echo '  /usr/bin/gpio_key 已就位'
"

cat <<EOF

==> 接线（杜邦线自制按键）：
    GPIO3_A1（板子上标 GPIO3_A1 的排针）  ->  杜邦线 ->  GND
    按下 = 短接 GND（低电平），松开 = 内部上拉（高电平）。
    不要接 3.3V/5V，只碰 GND。

    可选自动化测试：
      pwm14（GPIO3_C4）  ->  GPIO3_A1
      用 sysfs 让 pwm14 输出方波，就等于"电子按键"自动连击。

==> 完成。接下来在板子上做：

  1) 让 U-Boot 启动时叠加 overlay：
       $DEST/set_overlay.sh            # 自动改 /boot/ubootEnv.txt
     改完 sync && reboot。

  2) 重启后确认设备树里有节点：
       ls /proc/device-tree/ | grep gpio-key
       cat /proc/device-tree/gpio-key/compatible

  3) 加载驱动并测试（一键脚本）：
       $DEST/key_test.sh

     或者手动：
       insmod $DEST/gpio_key.ko
       dmesg | tail
       gpio_key list                 # 找到 /dev/input/eventX
       gpio_key watch                # 按一下杜邦线，看 PRESS/RELEASE
       gpio_key stat                 # 看 sysfs 统计
       cat /sys/devices/platform/gpio-key/press_count

  4) 无接线自测（不接杜邦线也能看 input 链路）：
       rmmod gpio_key
       insmod $DEST/gpio_key.ko simulate_ms=500
       gpio_key watch --count 10

  卸载：
       rmmod gpio_key
EOF
