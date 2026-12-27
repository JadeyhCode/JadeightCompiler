#!/usr/bin/env bash
# run_native_tests.sh — 纯编译器（AOT）模式回归测试
# 覆盖：--native 直出可执行、无 .bc 副产物、与 j8run 输出一致、-c 产 .o、
#       -target 交叉只出 .o、--cpu 透传、--native 覆盖 #portable bc。
set -u
cd "$(dirname "$0")/../.."
J8C=build/j8c
J8RUN=build/j8run
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
pass=0; fail=0
ck() { if eval "$2"; then pass=$((pass+1)); else echo "FAIL: $1"; fail=$((fail+1)); fi; }

cat > "$TMP/a.j8" <<'SRC'
u32 fib(u32 n) { if (n < 2) { return n; } return fib(n - 1) + fib(n - 2); }
void main() { print("native"); print(fib(10)); }
SRC

# 1) --native 直出可执行，且不产 .bc
"$J8C" "$TMP/a.j8" --native -o "$TMP/a" >/dev/null 2>&1
ck "native 可执行存在" "[ -x '$TMP/a' ]"
ck "native 不产 .bc" "[ ! -e '$TMP/a.bc' ]"
ck "native 输出正确" "[ \"\$(timeout 10 '$TMP/a' | tr '\n' ' ')\" = 'native 55 ' ]"
ck "native 不依赖 j8run/VM 库" "! ldd '$TMP/a' 2>/dev/null | grep -qi jadeight"

# 2) 与 j8run 输出逐字节一致
"$J8C" "$TMP/a.j8" -o "$TMP/a.bc" -O0 >/dev/null 2>&1
"$J8RUN" "$TMP/a.bc" | tail -n +2 > "$TMP/interp.out"
timeout 10 "$TMP/a" > "$TMP/native.out"
ck "native 与解释器输出一致" "cmp -s '$TMP/interp.out' '$TMP/native.out'"

# 3) -c 只出目标文件
"$J8C" "$TMP/a.j8" --native -c -o "$TMP/aobj" >/dev/null 2>&1
ck "-c 产 .o" "[ -s '$TMP/aobj.o' ]"
ck "-c 不产可执行" "[ ! -e '$TMP/aobj' ]"

# 4) -target 交叉：只出目标文件，不假装链接
"$J8C" "$TMP/a.j8" -target linux-arm64 -o "$TMP/arm" >/dev/null 2>&1
ck "-target 交叉产 .o" "[ -s '$TMP/arm.o' ]"
ck "-target 交叉不产可执行" "[ ! -e '$TMP/arm' ]"

# 5) --cpu 透传（-mcpu 可用即可编出可执行）
"$J8C" "$TMP/a.j8" --native --cpu x86-64-v2 -o "$TMP/acpu" >/dev/null 2>&1
ck "--cpu 可用" "[ -x '$TMP/acpu' ]"

# 5b) --emit-lib 归档静态库，且可用运行时手工链接
"$J8C" "$TMP/a.j8" --native --emit-lib -o "$TMP/alib" >/dev/null 2>&1
ck "--emit-lib 产 .a" "[ -s '$TMP/alib.a' ]"
ck "--emit-lib 不产可执行" "[ ! -e '$TMP/alib' ]"
gcc -O2 -o "$TMP/alib_bin" "$TMP/alib.a" runtime/j8rt.c -lm -ldl -pthread -lffi >/dev/null 2>&1
ck "静态库 + j8rt.c 可链接运行" "[ \"\$(timeout 10 '$TMP/alib_bin' | tr '\n' ' ')\" = 'native 55 ' ]"

# 6) --native 覆盖 #portable bc（纯编译器模式只产原生）
cat > "$TMP/b.j8" <<'SRC'
#portable bc
void main() { print(7); }
SRC
"$J8C" "$TMP/b.j8" --native -o "$TMP/b" >/dev/null 2>&1
ck "--native 覆盖 #portable bc" "[ -x '$TMP/b' ] && [ ! -e '$TMP/b.bc' ]"
ck "--native 覆盖后仍是可执行文件" "[ \"\$(timeout 10 '$TMP/b' 2>/dev/null)\" = '7' ]"

echo "===== native 模式测试：$pass 通过 / $fail 失败 ====="
[ "$fail" -eq 0 ]
