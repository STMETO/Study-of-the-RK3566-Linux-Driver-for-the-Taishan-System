#!/bin/bash
# 一键推送 /build/work 下所有独立工程到同一个 GitHub 仓库
# 每个工程推到自己名字的分支（配置在各自仓库的 remote.origin.push 里）
set -u

URL_SHOWN=0
FAIL=0
COUNT=0

for d in /build/work/*/; do
    p=$(basename "$d")
    [ -d "$d/.git" ] || continue

    refspec=$(git -C "$d" config --get-all remote.origin.push 2>/dev/null | head -1)
    if [ -z "$refspec" ]; then
        echo "[skip] $p：没有配置 push refspec"
        continue
    fi

    branch=${refspec#*:}
    branch=${branch#refs/heads/}

    if [ "$URL_SHOWN" -eq 0 ]; then
        echo "远端: $(git -C "$d" remote get-url origin)"
        echo
        URL_SHOWN=1
    fi

    printf '%-12s -> %-12s ' "$p" "$branch"
    if out=$(git -C "$d" push 2>&1); then
        echo "OK"
    else
        echo "失败"
        echo "$out" | tail -6 | sed 's/^/    /'
        FAIL=1
    fi
    COUNT=$((COUNT + 1))
done

echo
if [ "$FAIL" -eq 0 ]; then
    echo "全部完成：$COUNT 个工程"
else
    echo "有工程推送失败（共 $COUNT 个），见上方错误"
fi
exit "$FAIL"
