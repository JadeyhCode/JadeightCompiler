#!/usr/bin/env bash
# jit_diff.sh — JIT 差分测试：同一份字节码分别用解释器与 JIT 跑，输出必须逐字节一致。
# 用法: tests/jit_diff.sh [模板|寄存器|循环级]   默认三个都跑。
set -u
cd "$(dirname "$0")/.."
BIN=build/j8run
J8C=build/j8c
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail=0; ok=0
modes=("$@"); [ ${#modes[@]} -eq 0 ] && modes=(模板 寄存器 循环级)
mode_env() {
    case "$1" in
        模板)   echo "" ;;
        寄存器) echo "JADEIGHT_REGJIT=1" ;;
        循环级) echo "JADEIGHT_REGJIT=1 JADEIGHT_LOOPALLOC=1" ;;
    esac
}
for src in tests/*.j8; do
    base=$(basename "$src" .j8); exp=tests/$base.expected
    [ -f "$exp" ] || continue
    for opt in 0 2; do
        "$J8C" "$src" -o "$TMP/x.bc" -O$opt 2>/dev/null || continue
        threads=(); [ -f tests/$base.threads ] && threads=(--threads "$(head -1 tests/$base.threads)")
        timeout 30 "$BIN" "$TMP/x.bc" "${threads[@]}" 2>/dev/null | tail -n +2 > "$TMP/interp"
        for m in "${modes[@]}"; do
            env $(mode_env "$m") timeout 30 "$BIN" "$TMP/x.bc" --jit "${threads[@]}" 2>/dev/null | tail -n +2 > "$TMP/jit"
            if diff -q "$TMP/interp" "$TMP/jit" >/dev/null && diff -q "$TMP/interp" "$exp" >/dev/null; then
                ok=$((ok+1))
            else
                echo "DIFF [$m] $base -O$opt"; fail=$((fail+1))
            fi
        done
    done
done
echo "JIT 差分: $ok 通过 / $fail 失败"
exit $((fail > 0))
