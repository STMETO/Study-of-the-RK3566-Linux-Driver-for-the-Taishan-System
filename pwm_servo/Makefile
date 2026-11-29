# SPDX-License-Identifier: GPL-2.0
#
# pwm_servo 工程统一构建入口（泰山派 RK3566）
#
# 最终产物统一写到 $(OUT)（默认 ./out）：
#   out/pwm_servo.ko                 内核模块
#   out/pwm_servo.dtbo               设备树 overlay
#   out/pwm_servo_cli                用户态命令行工具（C）
#   out/tspi-rk3566-pwm-servo.dtb    整颗板级 DTB（只在 make dtb 时生成）
#
# 和 w25q64 那套一样：Kbuild / cpp / dtc 的中间文件都放在 $(BUILD_DIR) 下的
# 临时目录，每个目标结束自动删除，源码目录里不会留下 .o、.cmd、.mod.c。

SDK ?= /build/sdk
KERNEL_DIR ?= $(SDK)/kernel
ARCH ?= arm64
CROSS_COMPILE ?= $(SDK)/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-

CC := $(CROSS_COMPILE)gcc
DTS_CPP ?= gcc
DTC ?= dtc
FDTOVERLAY ?= fdtoverlay

BASE_DTB ?= $(KERNEL_DIR)/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb

OUT ?= $(CURDIR)/out
BUILD_DIR ?= $(CURDIR)/build

DRIVER_DIR := $(CURDIR)/drivers/pwm_servo
INCLUDE_DIR := $(CURDIR)/include
DTS_DIR := $(CURDIR)/dts
APP_DIR := $(CURDIR)/apps/pwm_servo_cli

KO := $(OUT)/pwm_servo.ko
DTBO := $(OUT)/pwm_servo.dtbo
CLI := $(OUT)/pwm_servo_cli
DTB := $(OUT)/tspi-rk3566-pwm-servo.dtb

APP_SRCS := $(APP_DIR)/pwm_servo_cli.c
APP_HDRS := $(INCLUDE_DIR)/pwm_servo_uapi.h

# 设备树预处理：overlay 里用了 &pwm8 这种标签引用，dtc 需要先看到
# 内核 dtsi 里的定义，所以要把内核头文件和 dts 目录都加进搜索路径。
DTS_CPPFLAGS := -E -nostdinc -undef -D__DTS__ -x assembler-with-cpp \
	-I$(KERNEL_DIR)/include \
	-I$(KERNEL_DIR)/arch/arm64/boot/dts \
	-I$(KERNEL_DIR)/arch/arm64/boot/dts/rockchip

.PHONY: all dtb compdb verify clean help

all: $(KO) $(DTBO) $(CLI)
	@rmdir "$(BUILD_DIR)" 2>/dev/null || true

dtb: $(DTB)
	@rmdir "$(BUILD_DIR)" 2>/dev/null || true

# --- 内核模块 -----------------------------------------------------------------
# Kbuild 的规则是"输出目录跟源码目录绑定"，所以不能直接 M=$(DRIVER_DIR)。
# 做法：把 .c、Kbuild 和公共头文件一起拷进临时 staging 目录，在那里编译，
# 最后只把 .ko 搬到 out/。
$(KO): $(DRIVER_DIR)/pwm_servo.c $(DRIVER_DIR)/Kbuild $(INCLUDE_DIR)/pwm_servo_uapi.h
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/drv.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	cp "$(DRIVER_DIR)/pwm_servo.c" "$(DRIVER_DIR)/Kbuild" "$(INCLUDE_DIR)/pwm_servo_uapi.h" "$$stage/"; \
	$(MAKE) -C "$(KERNEL_DIR)" M="$$stage" ARCH="$(ARCH)" \
		CROSS_COMPILE="$(CROSS_COMPILE)" modules; \
	cp "$$stage/pwm_servo.ko" "$@"
	@echo "  KO    $@"

# --- 设备树 overlay -----------------------------------------------------------
$(DTBO): $(DTS_DIR)/pwm_servo-overlay.dts
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/dtbo.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(DTS_CPP) $(DTS_CPPFLAGS) -o "$$stage/pwm_servo-overlay.dts" "$<"; \
	$(DTC) -@ -I dts -O dtb -o "$$stage/pwm_servo.dtbo" "$$stage/pwm_servo-overlay.dts"; \
	cp "$$stage/pwm_servo.dtbo" "$@"
	@echo "  DTBO  $@"

# --- 整颗板级 DTB（备用方案，覆盖 boot.img 里的 dtb 时用） --------------------
$(DTB): $(DTS_DIR)/tspi-rk3566-pwm-servo.dts
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/dtb.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(DTS_CPP) $(DTS_CPPFLAGS) -o "$$stage/tspi-rk3566-pwm-servo.dts" "$<"; \
	$(DTC) -@ -I dts -O dtb -o "$$stage/tspi-rk3566-pwm-servo.dtb" "$$stage/tspi-rk3566-pwm-servo.dts"; \
	cp "$$stage/tspi-rk3566-pwm-servo.dtb" "$@"
	@echo "  DTB   $@"

# --- 用户态命令行工具（C） ----------------------------------------------------
# -I$(INCLUDE_DIR)：让 CLI 和驱动共用同一份 ioctl 定义
# -static：板子上不一定有对应的 libc.so.6，静态链接最省事
$(CLI): $(APP_SRCS) $(APP_HDRS)
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/app.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(CC) -O2 -Wall -Wextra -static -s -I"$(INCLUDE_DIR)" \
		-o "$$stage/pwm_servo_cli" $(APP_SRCS); \
	cp "$$stage/pwm_servo_cli" "$@"
	@echo "  CLI   $@"

# --- clangd 编译数据库 ---------------------------------------------------------
compdb:
	@$(CURDIR)/scripts/gen_compile_commands.sh
	@echo "  CDB   $(CURDIR)/compile_commands.json"

# --- 验证 / 清理 --------------------------------------------------------------
# 无需板子：把 out/pwm_servo.dtbo 用 fdtoverlay 合并进 SDK 编出来的基准 dtb，
# 再反编译检查 pwm-servo 节点、pwms 引用、脉宽参数是否都落到正确位置。
verify: $(DTBO)
	@BASE_DTB="$(BASE_DTB)" DTBO="$(DTBO)" $(CURDIR)/scripts/verify_dtbo.sh
	@rmdir "$(BUILD_DIR)" 2>/dev/null || true

clean:
	rm -rf -- "$(OUT)" "$(BUILD_DIR)"

help:
	@echo "Usage: make [target] [VAR=value]"
	@echo
	@echo "Targets:"
	@echo "  all      build out/pwm_servo.ko, out/pwm_servo.dtbo, out/pwm_servo_cli (default)"
	@echo "  dtb      build out/tspi-rk3566-pwm-servo.dtb (optional full board DTB)"
	@echo "  verify   apply out/pwm_servo.dtbo to the SDK base DTB with fdtoverlay"
	@echo "  compdb   generate compile_commands.json for clangd"
	@echo "  clean    remove out/ and build/"
	@echo
	@echo "Variables: SDK, KERNEL_DIR, ARCH, CROSS_COMPILE, OUT, BUILD_DIR, BASE_DTB"
