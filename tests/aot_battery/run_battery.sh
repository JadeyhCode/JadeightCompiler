#!/bin/bash
# AOT 组合回归 battery：递归/字符串打印/循环/普通调用/extern 混排
# 用法: tests/aot_battery/run_battery.sh   （在 j8c 构建目录可用时运行）
set -u
J8C="${J8C:-$(dirname "$0")/../../build/j8c}"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
pass=0; fail=0
run() {
    local name="$1" expect="$2" src="$3"
    printf '#include <stdlib.h>\n#include <string.h>\n%s' "$src" > "$TMP/$name.j8"
    if ! "$J8C" "$TMP/$name.j8" -o "$TMP/$name" --aot -O2 >/dev/null 2>&1; then
        echo "FAIL(compile) $name"; fail=$((fail+1)); return
    fi
    local out rc
    out=$(timeout 10 "$TMP/$name" 2>&1); rc=$?
    if [ "$rc" -ne 0 ]; then echo "FAIL(crash rc=$rc) $name"; fail=$((fail+1)); return; fi
    if [ "$(echo "$out" | tr '\n' ' ')" = "$expect" ]; then pass=$((pass+1)); else
        echo "FAIL(output) $name got=[$(echo "$out" | tr '\n' ' ')] want=[$expect]"; fail=$((fail+1)); fi
}
run str1    "a "                'void main() { print("a"); }'
run str2    "x y "              'void f() { print("x"); } void main() { f(); print("y"); }'
run rec1    "5 "                'u32 g(u32 n) { if (n == 0) { return 0; } return g(n - 1) + 1; } void main() { print(g(5)); }'
run rec2    "5 z "              'u32 g(u32 n) { if (n == 0) { return 0; } return g(n - 1) + 1; } void main() { print(g(5)); print("z"); }'
run rec3    "z "                'u32 g(u32 n) { if (n == 0) { return 0; } return g(n - 1) + 1; } void main() { u32 r = g(5); print("z"); }'
run loop1   "q q q "            'void main() { for (u32 i = 0; i < 3; i = i + 1) { print("q"); } }'
run mall    "true m "           'void main() { ptr p = malloc(8); print(p != 0); print("m"); }'
run fr      "f "                'void main() { ptr p = malloc(8); free(p); print("f"); }'
run mcpy    "c "                'void main() { ptr p = malloc(16); memcpy(p, "hi", 3); print("c"); }'
run mix1    "s1 1 s2 s3 "       'void main() { print("s1"); u32 x = 1; print(x); print("s2"); print("s3"); }'
run call2   "3 t 7 "            'u32 add(u32 a, u32 b) { return a + b; } void main() { print(add(1, 2)); print("t"); print(add(3, 4)); }'
run loop2   "p1 loop loop p2 "  'void main() { print("p1"); for (u32 i = 0; i < 2; i = i + 1) { print("loop"); } print("p2"); }'
run abst    "42 "               'void main() { print(abs(-42)); }'
run strl    "5 "                'void main() { print(strlen("hello")); }'
run strcm   "0 "                'void main() { print(strcmp("a", "a")); }'
run atoit   "123 "              'void main() { print(atoi("123")); }'
run absstr  "5 hi "             'void main() { print(abs(-5)); print("hi"); }'
echo "===== AOT battery: $pass 通过 / $fail 失败 ====="
[ "$fail" -eq 0 ]
