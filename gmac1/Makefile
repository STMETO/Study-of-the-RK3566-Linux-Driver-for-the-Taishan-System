# SPDX-License-Identifier: GPL-2.0
#
# gmac1 工程顶层 Makefile
#
# 遵循 /build/work 全仓库统一构建规范：
#   1) 驱动编译使用 build/ 下临时 staging 目录，把 gmac1.c / Kbuild / include/gmac1_regs.h
#      一起拷入做 out-of-tree 构建，不污染 /build/sdk 内核树；
#   2) 产物统一输出到 out/（gmac1.ko / gmac1.dtbo / gmac1_cli）；
#   3) 支持 make W=1 严格告警检查、make verify 离线校验 overlay、make compdb
#      生成 clangd 跳转数据库（支持跳转到 include/gmac1_regs.h 与内核源码）。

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

KO   := $(OUT)/gmac1.ko
DTBO := $(OUT)/gmac1.dtbo
DTB  := $(OUT)/tspi-rk3566-gmac1.dtb
CLI  := $(OUT)/gmac1_cli

BASE_DTB ?= $(KERNEL_DIR)/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb

DTS_CPPFLAGS := -E -nostdinc -undef -D__DTS__ -x assembler-with-cpp \
	-I$(KERNEL_DIR)/include \
	-I$(KERNEL_DIR)/arch/arm64/boot/dts/rockchip \
	-I$(KERNEL_DIR)/scripts/dtc/include-prefixes \
	-I$(KERNEL_DIR)/include/dt-bindings

.PHONY: all ko dtbo cli dtb compdb verify clean help

all: ko dtbo cli

# ---------------------------------------------------------------------------
# 1) 内核驱动模块 -> out/gmac1.ko
# ---------------------------------------------------------------------------
ko: $(KO)

$(KO): drivers/gmac1/gmac1.c drivers/gmac1/Kbuild $(INCLUDE_DIR)/gmac1_regs.h
	@mkdir -p $(OUT) $(BUILD_DIR)
	@stage=$$(mktemp -d "$(CURDIR)/$(BUILD_DIR)/ko.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	cp drivers/gmac1/gmac1.c drivers/gmac1/Kbuild $(INCLUDE_DIR)/gmac1_regs.h "$$stage"/; \
	$(MAKE) -C $(KERNEL_DIR) M="$$stage" ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) $(if $(W),W=$(W),) modules; \
	cp "$$stage"/gmac1.ko $(KO)
	@echo "  LD      $(KO)"

# ---------------------------------------------------------------------------
# 2) 设备树 overlay -> out/gmac1.dtbo
# ---------------------------------------------------------------------------
dtbo: $(DTBO)

$(DTBO): dts/gmac1-overlay.dts
	@mkdir -p $(OUT) $(BUILD_DIR)
	@stage=$$(mktemp -d "$(CURDIR)/$(BUILD_DIR)/dtbo.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(CC) $(DTS_CPPFLAGS) -I dts -o "$$stage/gmac1.pre.dts" dts/gmac1-overlay.dts; \
	$(DTC) -@ -I dts -O dtb -o $(DTBO) "$$stage/gmac1.pre.dts"
	@echo "  DTC     $(DTBO)"

# ---------------------------------------------------------------------------
# 3) 整板 dtb（备用对照） -> out/tspi-rk3566-gmac1.dtb
# ---------------------------------------------------------------------------
dtb: $(DTB)

$(DTB): dts/tspi-rk3566-gmac1.dts
	@mkdir -p $(OUT) $(BUILD_DIR)
	@stage=$$(mktemp -d "$(CURDIR)/$(BUILD_DIR)/dtb.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(CC) $(DTS_CPPFLAGS) -I dts -o "$$stage/board.pre.dts" dts/tspi-rk3566-gmac1.dts; \
	$(DTC) -@ -I dts -O dtb -o $(DTB) "$$stage/board.pre.dts"
	@echo "  DTC     $(DTB)"

# ---------------------------------------------------------------------------
# 4) 用户态诊断工具（静态链接 arm64） -> out/gmac1_cli
# ---------------------------------------------------------------------------
cli: $(CLI)

$(CLI): apps/gmac1_cli/gmac1_cli.c
	@mkdir -p $(OUT)
	$(CC) -O2 -Wall -Wextra -static -s -o $(CLI) apps/gmac1_cli/gmac1_cli.c
	@echo "  CC      $(CLI)"

# ---------------------------------------------------------------------------
# 5) 生成 clangd 跳转数据库 -> compile_commands.json
# ---------------------------------------------------------------------------
compdb:
	@scripts/gen_compile_commands.sh

# ---------------------------------------------------------------------------
# 6) 离线校验 overlay（fdtoverlay 合并基准 dtb 并断言真实 ethernet@fe010000 节点）
# ---------------------------------------------------------------------------
verify: $(DTBO)
	@BASE_DTB="$(BASE_DTB)" DTBO="$(DTBO)" scripts/verify_dtbo.sh

clean:
	rm -rf $(OUT) $(BUILD_DIR)
	@echo "  CLEAN"

help:
	@echo "gmac1 工程构建目标："
	@echo "  make          编译驱动 ko + overlay dtbo + 用户态 cli（默认）"
	@echo "  make W=1      开启内核严格告警检查编译（需先 clean）"
	@echo "  make ko       只编译驱动模块 -> $(KO)"
	@echo "  make dtbo     只编译 overlay -> $(DTBO)"
	@echo "  make dtb      只编译整板 dtb -> $(DTB)"
	@echo "  make cli      只编译用户态工具 -> $(CLI)"
	@echo "  make compdb   生成 clangd 跳转用的 compile_commands.json"
	@echo "  make verify   fdtoverlay 合并基准 dtb 并校验 ethernet@fe010000 节点"
	@echo "  make clean    删除 out/ 与 build/"
