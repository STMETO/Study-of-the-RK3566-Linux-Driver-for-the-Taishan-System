#!/bin/bash
# 一条命令推送 main 与全部工程分支到 GitHub
# 用法: /build/work/tools/sync.sh
set -u
cd /build/work || exit 1

FAIL=0
COUNT=0
ERR=$(mktemp)

push_one() {
    local b="$1"
    printf '%-14s ' "$b"
    if git push -q origin "$b" 2>"$ERR"; then
        echo "OK"
    else
        echo "失败"
        tail -5 "$ERR" | sed 's/^/               /'
        FAIL=1
    fi
    COUNT=$((COUNT + 1))
}

echo "远端: $(git remote get-url origin)"
echo
push_one main
while IFS= read -r b; do
    [ "$b" = main ] && continue
    push_one "$b"
done < <(git for-each-ref --format='%(refname:short)' refs/heads)
rm -f "$ERR"

echo
if [ "$FAIL" -eq 0 ]; then
    echo "全部完成：$COUNT 条分支"
else
    echo "有分支推送失败（共 $COUNT 条）"
fi
exit "$FAIL"
