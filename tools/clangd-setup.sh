#!/bin/bash
# 一键（重）生成 clangd 用的编译数据库。可重复执行。
# 前提：内核已经编译过（.cmd 文件存在）。不需要重新编译，也不需要 bear。
set -euo pipefail
K=/build/sdk/kernel
TC=/build/sdk/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin
export ARCH=arm64 CROSS_COMPILE=$TC/aarch64-none-linux-gnu-

cd "$K"

if [ ! -f .config ]; then
  echo "内核还没配置过，先跑 lunch/编译" >&2
  exit 1
fi

echo "[1/2] 生成 compile_commands.json（读 .cmd，不编译）"
make -j12 compile_commands.json
python3 - <<'PY'
import json
d = json.load(open('/build/sdk/kernel/compile_commands.json'))
print('   entries:', len(d))
PY

echo "[2/2] 确认 .clangd 存在"
if [ ! -f .clangd ]; then
  cat > .clangd <<'EOF'
CompileFlags:
  Remove:
    - -fno-allow-store-data-races
    - -fconserve-stack
    - -femit-struct-debug-baseonly
    - -fno-var-tracking
    - -mstack-protector-guard*
    - -mabi=lp64
    - -Wa,*
    - -Wp,-MMD,*
    - -Werror
    - -Werror=*
EOF
fi
grep -q '^/.clangd$' .git/info/exclude 2>/dev/null || echo '/.clangd' >> .git/info/exclude
echo "done"
