# SPDX-License-Identifier: GPL-2.0
#
# vloop 工程 Makefile
#
# 逻辑和前几个工程（vblk / rtc_sim / wdt_sim ...）完全一致：
#   1) 绝不污染内核源码树：每次编译都在 build/ 下临时建 staging 目录，
#      把 .c / Kbuild / 公共头拷进去，用 M= 做 out-of-tree 编译，结束就删。
#   2) 产物统一放 out/。
#   3) 所有路径都用 $(CURDIR) 绝对化 —— make -C 会切目录，相对路径会失效。
#
# 目标：
#   make            = 驱动 ko + 设备树 dtbo + 应用 cli
#   make dtb        = 整颗设备树（不依赖 U-Boot overlay 的备用方案）
#   make compdb     = 生成 clangd 用的 compile_commands.json
#   make verify     = 用 fdtoverlay 离线校验 overlay 合并结果
#   make clean      = 删 out/ 与 build/
#   make help       = 打印本帮助

SDK ?= /build/sdk
KERNEL_DIR := $(SDK)/kernel
ARCH := arm64
CROSS_COMPILE := $(SDK)/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-
CC := $(CROSS_COMPILE)gcc
DTC ?= dtc
FDT_OVERLAY ?= fdtoverlay

OUT := out
BUILD_DIR := build
INCLUDE_DIR := include

KO := $(OUT)/vloop.ko
DTBO := $(OUT)/vloop.dtbo
DTB := $(OUT)/tspi-rk3566-vloop.dtb
CLI := $(OUT)/vloop_cli

BASE_DTB ?= $(KERNEL_DIR)/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb

# 设备树预处理参数（dts 里能写 #include、宏、条件编译）
DTS_CPPFLAGS := -E -nostdinc -undef -D__DTS__ -x assembler-with-cpp \
	-I$(KERNEL_DIR)/include \
	-I$(KERNEL_DIR)/arch/arm64/boot/dts/rockchip \
	-I$(KERNEL_DIR)/scripts/dtc/include-prefixes \
	-I$(KERNEL_DIR)/include/dt-bindings

.PHONY: all ko dtbo cli dtb compdb verify clean help

all: ko dtbo cli

# ---------------------------------------------------------------------------
# 1) 驱动模块：staging 目录编译，避免内核树里留 .o/.cmd
# ---------------------------------------------------------------------------
ko: $(KO)

$(KO): drivers/vloop/vloop.c drivers/vloop/Kbuild $(INCLUDE_DIR)/vloop_uapi.h
	@mkdir -p $(OUT) $(BUILD_DIR)
	@stage=$$(mktemp -d "$(CURDIR)/$(BUILD_DIR)/ko.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	cp drivers/vloop/vloop.c drivers/vloop/Kbuild "$(CURDIR)/$(INCLUDE_DIR)/vloop_uapi.h" "$$stage"/; \
	$(MAKE) -C $(KERNEL_DIR) M="$$stage" ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) modules; \
	cp "$$stage"/vloop.ko $(KO)
	@echo "  LD      $(KO)"

# ---------------------------------------------------------------------------
# 2) overlay dtbo：gcc 预处理 + dtc 编译（-@ 生成 __symbols__/__fixups__）
# ---------------------------------------------------------------------------
dtbo: $(DTBO)

$(DTBO): dts/vloop-overlay.dts
	@mkdir -p $(OUT) $(BUILD_DIR)
	@stage=$$(mktemp -d "$(CURDIR)/$(BUILD_DIR)/dtbo.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(CC) $(DTS_CPPFLAGS) -I dts -o "$$stage/vloop.pre.dts" dts/vloop-overlay.dts; \
	$(DTC) -@ -I dts -O dtb -o $(DTBO) "$$stage/vloop.pre.dts"
	@echo "  DTC     $(DTBO)"

# ---------------------------------------------------------------------------
# 3) 整颗 dtb：备用方案（#include 板级 dts 后加节点）
# ---------------------------------------------------------------------------
dtb: $(DTB)

$(DTB): dts/tspi-rk3566-vloop.dts
	@mkdir -p $(OUT) $(BUILD_DIR)
	@stage=$$(mktemp -d "$(CURDIR)/$(BUILD_DIR)/dtb.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(CC) $(DTS_CPPFLAGS) -I dts -o "$$stage/board.pre.dts" dts/tspi-rk3566-vloop.dts; \
	$(DTC) -@ -I dts -O dtb -o $(DTB) "$$stage/board.pre.dts"
	@echo "  DTC     $(DTB)"

# ---------------------------------------------------------------------------
# 4) 用户态 CLI：静态链接，板子上不依赖 libc 版本
# ---------------------------------------------------------------------------
cli: $(CLI)

$(CLI): apps/vloop_cli/vloop_cli.c $(INCLUDE_DIR)/vloop_uapi.h
	@mkdir -p $(OUT)
	$(CC) -O2 -Wall -Wextra -static -s -I$(INCLUDE_DIR) -o $(CLI) apps/vloop_cli/vloop_cli.c
	@echo "  CC      $(CLI)"

# ---------------------------------------------------------------------------
# 5) clangd 跳转数据库（详细说明见 scripts/gen_compile_commands.sh）
# ---------------------------------------------------------------------------
compdb:
	@scripts/gen_compile_commands.sh

# ---------------------------------------------------------------------------
# 6) 离线校验 overlay
# ---------------------------------------------------------------------------
verify: $(DTBO)
	@BASE_DTB="$(BASE_DTB)" DTBO="$(DTBO)" scripts/verify_dtbo.sh

clean:
	rm -rf $(OUT) $(BUILD_DIR)
	@echo "  CLEAN"

help:
	@echo "vloop 工程构建目标："
	@echo "  make          编译驱动 ko + overlay dtbo + 用户态 cli（默认）"
	@echo "  make ko       只编译驱动模块 -> $(KO)"
	@echo "  make dtbo     只编译 overlay -> $(DTBO)"
	@echo "  make dtb      编译整颗设备树 -> $(DTB)（备用，需替换板上 dtb）"
	@echo "  make cli      只编译用户态工具 -> $(CLI)"
	@echo "  make compdb   生成 clangd 跳转用的 compile_commands.json"
	@echo "  make verify   fdtoverlay 合并基准 dtb 后校验节点/属性"
	@echo "  make clean    删除 out/ 与 build/"
	@echo ""
	@echo "环境变量："
	@echo "  SDK            SDK 根目录（默认 /build/sdk）"
	@echo "  BASE_DTB       校验用的基准 dtb（默认内核里的 tspi-rk3566-user-v10-linux.dtb）"
