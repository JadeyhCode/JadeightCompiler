#!/usr/bin/env bash
# 符号索引 / 重命名工具的回归测试（IDE 基础）
set -u
cd "$(dirname "$0")/../.."
ROOT="$(pwd)"
J8C="${BUILD_DIR:-$ROOT/build}/j8c"
J8RUN="${BUILD_DIR:-$ROOT/build}/j8run"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
pass=0; fail=0

printf 'static int triple(int x){ return x*3; }\ntypedef struct { int x; int y; } Vec2;\n' > "$TMP/lib.j8"
printf '#include <stdint.h>\nvoid main(){ Vec2 v; v.x=5; v.y=6; print(triple(v.x)); }\n' > "$TMP/app.j8"

# 1) dump-index：跨文件声明
if "$J8C" "$TMP/lib.j8" "$TMP/app.j8" --dump-index 2>/dev/null | grep -q "func triple"; then
    pass=$((pass+1)); else echo "FAIL index: dump-index 缺 triple"; fail=$((fail+1)); fi
if "$J8C" "$TMP/lib.j8" "$TMP/app.j8" --dump-index 2>/dev/null | grep -q "struct Vec2"; then
    pass=$((pass+1)); else echo "FAIL index: dump-index 缺 Vec2"; fail=$((fail+1)); fi

# 2) find-refs：定义 + 使用
n=$("$J8C" "$TMP/lib.j8" "$TMP/app.j8" --find-refs triple 2>/dev/null | grep -c '^ref ')
if [ "$n" = "2" ]; then pass=$((pass+1)); else echo "FAIL index: find-refs triple 期望 2 处，实际 $n"; fail=$((fail+1)); fi

# 3) rename 干跑不改文件
before=$(cat "$TMP/lib.j8")
"$J8C" "$TMP/lib.j8" "$TMP/app.j8" --rename triple triple_v >/dev/null 2>&1
if [ "$(cat "$TMP/lib.j8")" = "$before" ]; then pass=$((pass+1)); else echo "FAIL index: 干跑改动了文件"; fail=$((fail+1)); fi

# 4) rename 写回后仍能编译运行
"$J8C" "$TMP/lib.j8" "$TMP/app.j8" --rename triple triple_v --rename-write >/dev/null 2>&1
if "$J8C" "$TMP/lib.j8" "$TMP/app.j8" -o "$TMP/o.bc" -O0 2>/dev/null && \
   "$J8RUN" "$TMP/o.bc" 2>/dev/null | tail -n +2 | grep -qx 15; then
    pass=$((pass+1)); else echo "FAIL index: 重命名后编译运行不符"; fail=$((fail+1)); fi

echo "index: $pass 通过 / $fail 失败"
[ "$fail" = "0" ]
