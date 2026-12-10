# SPDX-License-Identifier: GPL-2.0
#
# vnet 工程顶层 Makefile
#
# 遵循 /build/work 全仓库统一构建规范：
#   1) 不污染 /build/sdk 内核源码树：驱动编译使用 build/ 下临时 staging 目录，
#      通过 M= 执行 out-of-tree 构建，完成后自动清理中间文件；
#   2) 最终产物全部收口到 out/ 目录（vnet.ko / vnet.dtbo / vnet_cli）；
#   3) 支持 make W=1 严格告警检查、make verify 离线验证 overlay、make compdb
#      生成 clangd 跳转数据库。

SDK ?= /build/sdk
KERNEL_DIR := $(SDK)/kernel
ARCH := arm64
CROSS_COMPILE := $(SDK)/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-
CC := $(CROSS_COMPILE)gcc
DTC ?= dtc
FDT_OVERLAY ?= fdtoverlay

OUT := out
BUILD_DIR := build

KO   := $(OUT)/vnet.ko
DTBO := $(OUT)/vnet.dtbo
DTB  := $(OUT)/tspi-rk3566-vnet.dtb
CLI  := $(OUT)/vnet_cli

BASE_DTB ?= $(KERNEL_DIR)/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb

# 设备树 C 预处理参数（支持 #include 与内核头文件宏）
DTS_CPPFLAGS := -E -nostdinc -undef -D__DTS__ -x assembler-with-cpp \
	-I$(KERNEL_DIR)/include \
	-I$(KERNEL_DIR)/arch/arm64/boot/dts/rockchip \
	-I$(KERNEL_DIR)/scripts/dtc/include-prefixes \
	-I$(KERNEL_DIR)/include/dt-bindings

.PHONY: all ko dtbo cli dtb compdb verify clean help

all: ko dtbo cli

# ---------------------------------------------------------------------------
# 1) 编译内核驱动模块 -> out/vnet.ko
# ---------------------------------------------------------------------------
ko: $(KO)

$(KO): drivers/vnet/vnet.c drivers/vnet/Kbuild
	@mkdir -p $(OUT) $(BUILD_DIR)
	@stage=$$(mktemp -d "$(CURDIR)/$(BUILD_DIR)/ko.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	cp drivers/vnet/vnet.c drivers/vnet/Kbuild "$$stage"/; \
	$(MAKE) -C $(KERNEL_DIR) M="$$stage" ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) $(if $(W),W=$(W),) modules; \
	cp "$$stage"/vnet.ko $(KO)
	@echo "  LD      $(KO)"

# ---------------------------------------------------------------------------
# 2) 编译设备树 overlay -> out/vnet.dtbo
# ---------------------------------------------------------------------------
dtbo: $(DTBO)

$(DTBO): dts/vnet-overlay.dts
	@mkdir -p $(OUT) $(BUILD_DIR)
	@stage=$$(mktemp -d "$(CURDIR)/$(BUILD_DIR)/dtbo.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(CC) $(DTS_CPPFLAGS) -I dts -o "$$stage/vnet.pre.dts" dts/vnet-overlay.dts; \
	$(DTC) -@ -I dts -O dtb -o $(DTBO) "$$stage/vnet.pre.dts"
	@echo "  DTC     $(DTBO)"

# ---------------------------------------------------------------------------
# 3) 编译整板 dtb（备用方案） -> out/tspi-rk3566-vnet.dtb
# ---------------------------------------------------------------------------
dtb: $(DTB)

$(DTB): dts/tspi-rk3566-vnet.dts
	@mkdir -p $(OUT) $(BUILD_DIR)
	@stage=$$(mktemp -d "$(CURDIR)/$(BUILD_DIR)/dtb.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(CC) $(DTS_CPPFLAGS) -I dts -o "$$stage/board.pre.dts" dts/tspi-rk3566-vnet.dts; \
	$(DTC) -@ -I dts -O dtb -o $(DTB) "$$stage/board.pre.dts"
	@echo "  DTC     $(DTB)"

# ---------------------------------------------------------------------------
# 4) 编译用户态管理工具（静态链接 arm64） -> out/vnet_cli
# ---------------------------------------------------------------------------
cli: $(CLI)

$(CLI): apps/vnet_cli/vnet_cli.c
	@mkdir -p $(OUT)
	$(CC) -O2 -Wall -Wextra -static -s -o $(CLI) apps/vnet_cli/vnet_cli.c
	@echo "  CC      $(CLI)"

# ---------------------------------------------------------------------------
# 5) 生成 clangd 跳转数据库 -> compile_commands.json
# ---------------------------------------------------------------------------
compdb:
	@scripts/gen_compile_commands.sh

# ---------------------------------------------------------------------------
# 6) 离线校验 overlay（fdtoverlay 合并基准 dtb 并断言节点属性）
# ---------------------------------------------------------------------------
verify: $(DTBO)
	@BASE_DTB="$(BASE_DTB)" DTBO="$(DTBO)" scripts/verify_dtbo.sh

clean:
	rm -rf $(OUT) $(BUILD_DIR)
	@echo "  CLEAN"

help:
	@echo "vnet 工程构建目标："
	@echo "  make          编译驱动 ko + overlay dtbo + 用户态 cli（默认）"
	@echo "  make W=1      开启内核严格告警检查编译（需先 clean）"
	@echo "  make ko       只编译驱动模块 -> $(KO)"
	@echo "  make dtbo     只编译 overlay -> $(DTBO)"
	@echo "  make dtb      只编译整板 dtb -> $(DTB)"
	@echo "  make cli      只编译用户态工具 -> $(CLI)"
	@echo "  make compdb   生成 clangd 跳转用的 compile_commands.json"
	@echo "  make verify   fdtoverlay 合并基准 dtb 并校验 vnet 节点"
	@echo "  make clean    删除 out/ 与 build/"
