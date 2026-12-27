#!/usr/bin/env bash
# run_native_diff.sh — 差分验证：--native 产物输出 vs j8run 解释器输出（逐字节）
# 覆盖 tests/t*.j8（有 .expected 的）；.threads 文件同时传给两边。
set -u
cd "$(dirname "$0")/../.."
J8C="${J8C:-build/j8c}"
J8RUN="${J8RUN:-build/j8run}"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
pass=0; fail=0
for f in tests/t*.j8; do
    b=$(basename "$f" .j8)
    exp="tests/$b.expected"
    [ -f "$exp" ] || continue
    nargs=(--native -o "$TMP/$b")
    jargs=()
    if [ -f "tests/$b.threads" ]; then
        n=$(head -1 "tests/$b.threads")
        nargs+=(--threads "$n")
        jargs+=(--threads "$n")
    fi
    "$J8C" "$f" "${nargs[@]}" >/dev/null 2>&1 || { echo "FAIL(native compile) $b"; fail=$((fail+1)); continue; }
    "$J8C" "$f" -o "$TMP/$b.bc" -O0 >/dev/null 2>&1 || { echo "FAIL(bc compile) $b"; fail=$((fail+1)); continue; }
    timeout 15 "$J8RUN" "$TMP/$b.bc" "${jargs[@]}" 2>/dev/null | tail -n +2 > "$TMP/$b.interp"
    timeout 15 "$TMP/$b" > "$TMP/$b.native" 2>&1
    rc=$?
    if [ $rc -ne 0 ]; then echo "FAIL(native run rc=$rc) $b"; fail=$((fail+1)); continue; fi
    if cmp -s "$TMP/$b.interp" "$TMP/$b.native"; then pass=$((pass+1)); else
        echo "FAIL(diff) $b"; fail=$((fail+1))
    fi
done
echo "===== native vs j8run 差分：$pass 通过 / $fail 失败 ====="
[ "$fail" -eq 0 ]
