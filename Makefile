# SPDX-License-Identifier: GPL-2.0
#
# vblk 工程顶层 Makefile
#
# 和前面几个工程（led8 / at24c02 / w25q64 / pwm_servo / gpio_key / vadc /
# rtc_sim / wdt_sim）完全同构，只是产物名字不同：
#
#   make          -> out/vblk.ko + out/vblk.dtbo + out/vblk_cli
#   make dtb      -> out/tspi-rk3566-vblk.dtb（整颗设备树，备用）
#   make verify   -> 用 fdtoverlay 把 dtbo 合到基准 dtb 上做静态校验
#   make compdb   -> 生成 compile_commands.json（clangd 跳转用）
#   make clean    -> 清掉 out/ 与 build/
#
# 交叉工具链默认取 SDK 里的 gcc 10.3.1，可用环境变量覆盖：
#   make CROSS_COMPILE=/path/to/aarch64-none-linux-gnu-
#

SDK ?= /build/sdk
KERNEL_DIR ?= $(SDK)/kernel
ARCH ?= arm64
CROSS_COMPILE ?= $(SDK)/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-

CC := $(CROSS_COMPILE)gcc
DTC ?= dtc

OUT := out
BUILD_DIR := build
INCLUDE_DIR := include
DRIVER_DIR := drivers/vblk
DTS_DIR := dts
APP_DIR := apps/vblk_cli

KO := $(OUT)/vblk.ko
DTBO := $(OUT)/vblk.dtbo
CLI := $(OUT)/vblk_cli
DTB := $(OUT)/tspi-rk3566-vblk.dtb

BASE_DTB := $(KERNEL_DIR)/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb

# 设备树预处理参数：只做 #include/#define 展开，不引入 libc 头文件
DTS_CPPFLAGS := -E -nostdinc -undef -D__DTS__ -x assembler-with-cpp \
	-I$(KERNEL_DIR)/include \
	-I$(KERNEL_DIR)/arch/arm64/boot/dts \
	-I$(KERNEL_DIR)/arch/arm64/boot/dts/rockchip \
	-I$(DTS_DIR)

.PHONY: all dtb compdb verify clean help

all: $(KO) $(DTBO) $(CLI)

# ---------------------------------------------------------------------------
# 内核模块
# ---------------------------------------------------------------------------
$(KO): $(DRIVER_DIR)/vblk.c $(DRIVER_DIR)/Kbuild $(INCLUDE_DIR)/vblk_uapi.h | $(OUT) $(BUILD_DIR)
	@echo "  [KO]   $@"
	@stage=$$(mktemp -d "$(CURDIR)/$(BUILD_DIR)/ko.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	cp $(DRIVER_DIR)/vblk.c $(DRIVER_DIR)/Kbuild $(INCLUDE_DIR)/vblk_uapi.h "$$stage"/; \
	$(MAKE) -C $(KERNEL_DIR) M="$$stage" ARCH=$(ARCH) \
		CROSS_COMPILE=$(CROSS_COMPILE) modules; \
	cp "$$stage"/vblk.ko $@

# ---------------------------------------------------------------------------
# 设备树 overlay
# ---------------------------------------------------------------------------
$(DTBO): $(DTS_DIR)/vblk-overlay.dts | $(OUT) $(BUILD_DIR)
	@echo "  [DTBO] $@"
	@stage=$$(mktemp -d "$(BUILD_DIR)/dtbo.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(CC) $(DTS_CPPFLAGS) -o "$$stage/ov.dts" $<; \
	$(DTC) -@ -I dts -O dtb -o $@ "$$stage/ov.dts"

# ---------------------------------------------------------------------------
# 整颗设备树（备用路径：直接替换板级 dtb 时用）
# ---------------------------------------------------------------------------
dtb: $(DTB)

$(DTB): $(DTS_DIR)/tspi-rk3566-vblk.dts | $(OUT) $(BUILD_DIR)
	@echo "  [DTB]  $@"
	@stage=$$(mktemp -d "$(BUILD_DIR)/dtb.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(CC) $(DTS_CPPFLAGS) -o "$$stage/board.dts" $<; \
	$(DTC) -@ -I dts -O dtb -o $@ "$$stage/board.dts"

# ---------------------------------------------------------------------------
# 用户态 CLI
# ---------------------------------------------------------------------------
$(CLI): $(APP_DIR)/vblk_cli.c $(INCLUDE_DIR)/vblk_uapi.h | $(OUT) $(BUILD_DIR)
	@echo "  [CLI]  $@"
	@$(CC) -O2 -Wall -Wextra -static -s -I$(INCLUDE_DIR) -o $@ $(APP_DIR)/vblk_cli.c

# ---------------------------------------------------------------------------
# 静态校验 / 编译数据库 / 清理
# ---------------------------------------------------------------------------
verify: $(KO) $(DTBO)
	@BASE_DTB="$(BASE_DTB)" DTBO="$(DTBO)" ./scripts/verify_dtbo.sh

compdb:
	@./scripts/gen_compile_commands.sh

clean:
	@rm -rf $(OUT) $(BUILD_DIR)
	@echo "  [CLEAN]"

help:
	@echo "用法:"
	@echo "  make            编译 vblk.ko + vblk.dtbo + vblk_cli"
	@echo "  make dtb        编译整颗设备树 tspi-rk3566-vblk.dtb"
	@echo "  make verify     fdtoverlay 合并 overlay 并做静态断言"
	@echo "  make compdb     生成 compile_commands.json（clangd 跳转）"
	@echo "  make clean      清理 out/ 与 build/"
	@echo ""
	@echo "变量: SDK=$(SDK) KERNEL_DIR=$(KERNEL_DIR) ARCH=$(ARCH)"
	@echo "      CROSS_COMPILE=$(CROSS_COMPILE)"

$(OUT) $(BUILD_DIR):
	@mkdir -p $@
