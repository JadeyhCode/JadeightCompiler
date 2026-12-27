# JadeightCompiler (j8c) — Jadeight 的 C 风格编译器

为 [JadeightAbstractionCode](../JadeightAbstractionCode)（Jadeight 汇编器/字节码层）封装的
**C 风格、面向协议 + ECS 的高级语言编译器**，输出 **ISA v3** 的 `.bc` 模块
（magic `"J3BC"`：函数目录 + 码流），由 [Jadeight2ReWrite](../Jadeight2ReWrite) 的虚拟机
（解释器或 `--jit`）通过宿主运行器 `j8run` 执行。支持循环展开、常量折叠/传播、DCE 等优化。

> ISA 的唯一事实源是 [`../Jadeight2ReWrite/isa.hpp`](../Jadeight2ReWrite/isa.hpp)（71 条合并式 opcode）。

## 构建

`j8run` 在构建时直接引用同级的虚拟机源码 `../Jadeight2ReWrite`，请先并排克隆依赖仓库：

```bash
git clone https://github.com/JadeyhCode/Jadeight2ReWrite.git
git clone https://github.com/JadeyhCode/JadeightCompiler.git
cd JadeightCompiler
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target j8c j8run
```

跑分基准（j8 解释器 / `--jit` 与 CPython、Node、Java、C 的实测对比）见
[j8bench](https://github.com/JadeyhCode/j8bench)。

产出：
- `build/j8c`    —— 编译器：`.j8` → `.bc`（v3 模块 `"J3BC"`；`-S` 可同时留下 `.jasm`）
- `build/j8run`  —— 宿主运行器：在 ISA v3 VM 上执行 `.bc`（复用 `../Jadeight2ReWrite/Jadeight2.cpp`）；
  `--jit` 走 copy-and-patch 模板 JIT，另有 `--threads N`（SPMD 多线程）

## 用法

```bash
j8c input.j8 [-o out.bc] [-S] [-O0|-O1|-O2] [--no-unroll] [--unroll-limit N]
             [--no-inline] [--ecs-capacity N] [--stack N]
             [-emit-externs manifest.txt] [-v] [--dump-ast]

# 纯编译器 / AOT 模式：直接产出本机可执行文件（不依赖 j8run）
j8c input.j8 --native -o prog            # 等价 --aot + --portable none
j8c input.j8 --native -c -o prog.o       # 只编译为目标文件，不链接
j8c input.j8 --native --emit-lib -o libprog  # 归档为静态库 libprog.a（配 runtime/j8rt.c 链接）
j8c input.j8 --native -target linux-arm64 -o prog   # 交叉目标：只出 prog.o（单目标仍用 -o 命名），不假装链接
j8c input.j8 --native --cpu x86-64-v3 -o prog       # 透传 llc -mcpu

j8run out.bc [--externs manifest.txt] [--lib lib.so] [--threads N] [--jit]
```

- `-S`：保留生成的 Jadeight 汇编文本（`out.jasm`）
- `-O0/-O1/-O2`：优化级别（默认 `-O2`）。`-O2` 启用常量折叠、常量传播、
  循环展开（全展开 + `#pragma unroll N` 部分展开）、DCE、强度削减
- `-emit-externs`：输出外部函数清单（`j8run --externs` 用 libffi 注册 C 函数）
- `--native`：纯编译器模式，直接产出独立原生可执行文件（LLVM IR → opt-14 → llc-14 → gcc 链接 `runtime/j8rt.c`），
  默认不写 `.bc`；`-c` 只出 `.o`，`-target TAG` 指定目标平台（`linux-x86_64` 本机可链接，交叉目标只出 `.o`），
  `--cpu CPU` 透传 `llc -mcpu`，`--threads N` 写入 SPMD 线程数（默认读运行期 `J8_THREADS`），
  `--emit-lib` 产出 `.a`（与 `runtime/j8rt.c` 手工链接）。产物只依赖
  libc/libm/libdl/libpthread（用到 `dl_reg`/`dl_call` 时才额外链接 `runtime/j8rt_ffi.c` + libffi），
  不需要 `j8run` 或 Jadeight VM。

## 语言特性

### 基础（C 风格）

```c
void main() {
    u32 x = 5;                 // u8/u16/u32/u64/i8/i16/i32/i64/f64/bool/char
    u64 big = 10000000000;
    print(x + 1);              // 输出逐行打印；u32 直接打印，u64/i64/f64 逐位打印
    print("hi");               // 字符串逐字符输出
    if (x > 3) { } else { }
    while (x < 10) { x = x + 1; }
    for (u32 i = 0; i < 5; i = i + 1) { }
    do { } while (false);
}
```

### 函数与递归

```c
u64 fib(u64 n) {
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}
```

### 协议（面向协议）

```c
protocol Shape {
    f64 area(this);
    f64 perimeter(this) { return 0.0; }   // 默认实现
}

struct Circle { f64 r; }
impl Shape for Circle {
    f64 area(this) { return 3.14159 * this->r * this->r; }
}

void main() {
    Circle c = {2.0};
    print(c.area());        // 静态派发
    Shape s = c;            // 存在类型盒（boxing + witness 表）
    print(s.area());        // 动态派发
}
```

泛型 + 协议约束：

```c
f64 total_area<T: Shape>(T a, T b) { return a.area() + b.area(); }
print(total_area<Circle>(c, c));
```

### ECS

```c
component Pos { i32 x; i32 y; }
component Vel { i32 vx; i32 vy; }
system Physics: Pos, Vel {
    fn update(ent e) {
        get<Pos>(e)->x += get<Vel>(e)->vx;
    }
}

void main() {
    ent a = spawn();
    add<Pos>(a, 1, 2);
    add<Vel>(a, 3, 4);
    get<Pos>(a)->x;         // 读组件字段
    has<Pos>(a);            // true
    remove<Vel>(a);
    run<Physics>();         // 迭代有 Pos+Vel 的实体
    despawn(a);  alive(a);  entity_count();
}
```

### 指针 / 数组 / 结构体

```c
struct Point { i32 x; i32 y; }
Point p = {3, 4};
Point* pp = &p;
pp->x = 42;  (*pp).y = 43;
u32 arr[4];  arr[0] = 11;  u32* ap = arr;  ap[1];
```

### 外部函数

```c
extern f64 sin(f64);
extern i32 puts(u8*);
```

### 标准库（内置头 + FFI 绑定）

`#include <jadure.h>` 与 `#include <tvg.h>` 由编译器内置注入，背后分别绑定
`../Jadure`（Jadure v2 图像编解码）与 `../TinyVG/c`（TinyVG C 渲染器）——
原生 C/C++ 实现编译进 `build/libj8std.so` / `build/libj8std.a`。
`j8c` 生成的 `.bc` 旁会写 `.externs` 侧车清单，`j8run` 自动读取并加载标准库；
`--aot` 在引用标准库符号时自动静态链接。详见 [stdlib/README.md](stdlib/README.md)。

```c
#include <tvg.h>
void main() {
    tvg_image img; img.pixels = 0; img.width = 0; img.height = 0;
    i32 rc = tvg_render(data, len, 0, 0, 1, &img);
    print(rc); print(img.width); print(img.height);
    tvg_image_free(&img);
}
```

### 循环展开

- `-O2` 对**常量迭代**循环（`for (u32 i = 0; i < N; i = i + 1)` 且 N ≤ 展开上限）自动全展开；
  循环变量在循环后仍被使用时自动跳过展开。
- `#pragma unroll N`（函数体内可用）做部分展开（余数 + N 因子主体）。

## 测试

```bash
./tests/run_tests.sh
```

对 `tests/*.j8` 分别在 `-O0`/`-O2` 下编译运行，输出与同名
`.expected` 逐行比对。当前 52 组用例（51 个 `t*.j8` + 1 个多文件用例）× `-O0`/`-O2`，加 index 工具 5 项，共 **109 通过 / 0 失败**（t10_atomic 为 --threads 4 多线程测试；t49–t61 覆盖标准库 FFI、函数指针、初始化、方言修复、多泛型参数、extern >8 实参、结构体返回值稳定副本、char switch 与 bool/u8 ternary）。

AOT / 纯编译模式回归（`--native` 产物不依赖 j8run）：

```bash
./tests/native/run_native_tests.sh     # 14 项：--native/-c/--emit-lib/-target/--cpu/--threads
./tests/native/run_native_matrix.sh    # 51 项：全部 tests/t*.j8 用 --native 编译运行
./tests/native/run_native_diff.sh      # 51 项：native 与 j8run 输出逐字节一致
./tests/native/run_cross_objects.sh    # 4 项：四目标（Linux/Win × x86-64/ARM64）.o 格式
./tests/aot_battery/run_battery.sh     # 33 项：AOT 组合回归
./tests/targets/run_targets_tests.sh   # 6 项：#targets/#portable
```

## 已知问题

- 默认优化级别为 `-O2`（`-O0` 作为可信基线）；当前回归在 `-O0`/`-O2` 两档均全绿。
- 整数字面量默认无符号：`0 - 7` 按 u32 回绕（`i32` 用 `-7` 字面量或显式类型）。
- 语句开头 `x * y;` 在 `x` 是已声明变量时按乘法表达式解析（未知名仍按类型名/指针声明消歧）。

（历史遗留：`__print_u64` 的「多余 0」现象根因已查明并修复——实为 `-O0` 下
`UnaryOp::Neg` 代码生成复用 R0 寄存器导致的 `i32 neg = -7` 计算出 0，并非
`__print_u64` 或 VM 边界问题；`tests/run_tests.sh` 已移除对应豁免，当前回归全绿。）
- 泛型函数支持多泛型参数与约束（`名<T, U>(...)`，t57）。

## 项目结构

```
src/          编译器源码（词法 → 语法 → 语义 → 优化 → 代码生成）
stdlib/       Jadeight 标准库 FFI 绑定实现（Jadure v2 / TinyVG C → libj8std）
runtime/      j8run 宿主运行器（复用 Jadeight2ReWrite 的 ISA v3 VM 全量实现）
tests/        回归测试（.j8 + .expected + run_tests.sh）
tools/        辅助工具（汇编转储、追踪解释器等）
```


## 文档

- 语言完整手册（词法/类型/语句/函数/协议/泛型/ECS/内建/已知坑）：
  [JadeightPoject/docs/07-语言参考.md](../JadeightPoject/docs/07-语言参考.md)
- j8c 使用指南（构建/用法/示例/测试/版本历史）：
  [JadeightPoject/docs/12-j8c使用指南.md](../JadeightPoject/docs/12-j8c使用指南.md)
- 全部生态文档汇总与阅读路径：**[JadeightPoject/docs/00-文档索引.md](../JadeightPoject/docs/00-文档索引.md)**
