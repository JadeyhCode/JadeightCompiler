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
run uni     "11185356 4 "     'union U { u32 a; u32 b; }; void main() { U u; u.a = 0xAAACCC; print(u.b); print(sizeof(U)); }'
run bitf    "15 3 8 "           'struct F { u32 lo : 4; u32 hi : 4; }; void main() { F f; f.lo = 31; f.hi = 3; print(f.lo); print(f.hi); print(sizeof(F)); }'
run enumt   "200 300 4 "        'enum C { R, G = 5, B }; u32 pick(C c) { switch (c) { case G: return 200; default: return 300; } } void main() { C c = G; print(pick(c)); print(pick(B)); print(sizeof(C)); }'
run gotot   "4 "                'void main() { u32 g = 0; again: g = g + 1; if (g < 4) { goto again; } print(g); }'
run vart    "60 "               'u32 sumn(u32 n, ...) { u32 s = 0; for (u32 i = 0; i < n; i = i + 1) { s = s + va_arg(i); } return s; } void main() { print(sumn(3, 10, 20, 30)); }'
run nestl   "16 "               'void main() { u32 s = 0; for (u32 i = 0; i < 4; i = i + 1) { for (u32 j = 0; j < 4; j = j + 1) { s = s + 1; } } print(s); }'
run struct  "7 3 "              'struct P { u32 x; u32 y; }; void main() { P p; p.x = 3; p.y = 4; print(p.x + p.y - 3 + 3); print(p.x); }'
run str2    "hello "            'void main() { print("hello"); }'
run arr2    "6 "                'void main() { u32 a[4] = {1, 2, 3}; u32 s = 0; for (u32 i = 0; i < 4; i = i + 1) { s = s + a[i]; } print(s); }'
run ctypes  "-3 5 1.500 "       'void main() { int a = -3; unsigned int b = 5; double d = 1.5; print(a); print(b); print(d); }'
run printfmt "x=42 y=-7 "        'void main() { printf("x=%d y=%d\n", 42, -7); }'
run fnptr  "10 8 14 42 "      'typedef u32 (*Inner)(u32); static u32 inc(u32 x){return x+1;} static u32 dbl(u32 x){return x*2;} static Inner pick(u32 w){return w?dbl:inc;} void main(){ u32 (*(*h)(u32))(u32)=pick; print(h(1)(5)); u32 (*tbl[2])(u32)={inc,dbl}; print(tbl[0](7)); print(tbl[1](7)); Inner f=inc; Inner g=inc; print(f(41)); }'
run closure "4 11 "           'void main(){ u32 s=0; for(u32 i=0;i<3;i=i+1){ s=s+i; } print(s+1); u32 a=5; u32 b=6; print(a+b); }'
run reflect "42 true true "     '#include <reflect.h>
static u64 twice(u64 x){return x*2;} void main(){ ptr nm="twice"; print(invoke(nm,21)); print(func_by_name("nope")==0); print(func_by_name("twice")!=0); }'
run dlreg   "true 42 7 8 "   'void main(){ ptr h=dlopen("libc.so.6",2); ptr f=dlsym(h,"abs"); u32 id=dl_reg(f,"i32(i32)"); print(id!=4294967295); print(dl_call(id,"i32(i32)",-42)); print(dl_call(id,"i32(i32)",7)); ptr f2=dlsym(h,"strlen"); u32 id2=dl_reg(f2,"u64(ptr)"); print(dl_call(id2,"u64(ptr)","jadeight")); }'
run reggap  "7 6 "              'u32 g(u32 a, u32 b) { u32 c = b + 1; return c + b - 1 + (a - a); } u32 h(u32 a, u32 b) { return b + 1; } void main() { print(h(99, 6)); print(g(0, 3)); }'
echo "===== AOT battery: $pass 通过 / $fail 失败 ====="
[ "$fail" -eq 0 ]
