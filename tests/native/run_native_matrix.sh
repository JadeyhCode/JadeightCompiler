#!/usr/bin/env bash
# run_native_matrix.sh — 用 --native 逐个编译 tests/t*.j8 并与 .expected 比对
# 约定：存在 tests/$base.threads 时，编译期传 --threads N（等价 j8run 的 --threads）。
set -u
cd "$(dirname "$0")/../.."
J8C="${J8C:-build/j8c}"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
pass=0; fail=0
for f in tests/t*.j8; do
    b=$(basename "$f" .j8)
    exp="tests/$b.expected"
    [ -f "$exp" ] || continue
    args=(--native -o "$TMP/$b")
    [ -f "tests/$b.threads" ] && args+=(--threads "$(head -1 "tests/$b.threads")")
    if ! "$J8C" "$f" "${args[@]}" >/dev/null 2>&1; then
        echo "FAIL(compile) $b"; fail=$((fail+1)); continue
    fi
    out=$(timeout 15 "$TMP/$b" 2>&1); rc=$?
    if [ $rc -ne 0 ]; then echo "FAIL(run rc=$rc) $b"; fail=$((fail+1)); continue; fi
    if [ "$out" = "$(cat "$exp")" ]; then pass=$((pass+1)); else
        echo "FAIL(output) $b"; fail=$((fail+1))
    fi
done
echo "===== native 矩阵：$pass 通过 / $fail 失败 ====="
[ "$fail" -eq 0 ]
