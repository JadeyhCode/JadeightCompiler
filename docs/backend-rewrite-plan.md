# AOT 后端重写设计（层 1：类型化值模型）

日期：2026-12-13 · 分支 `backend-rewrite` · 基线 tag `pre-backend-rewrite-20261213-172410`

## 现状

`src/aot.cpp` 的 Emitter 用统一模型翻译字节码：
- `pushTyped(absOff, td, v)`：把值按 `td` 截断后**存成 i64** 写入帧槽或 `%regN`；
- `popTyped(absOff, td)`：从槽里读出后按 `td` 转回 IR 类型（截断/扩展）；
- 栈槽一律 i64 → LLVM 的 SROA/mem2reg 能提升，但**类型信息在槽边界丢失**：
  地址链变成 i64 往返（`ptrtoint`/`inttoptr`）、小整数每次都做 trunc/zext。

## 目标

值在每个栈槽处保持 IR 类型（i8/i16/i32/i64/f64/ptr），减少往返转换，让 LLVM 的
地址模式识别（SIB 缩放寻址）与循环优化生效。

## 迁移步骤（每步可独立验收、可独立回滚）

### S1. 槽类型表
- 新增 `std::map<long, uint8_t> slotTd_;`（帧偏移 → 最近一次写入的 IR 类型）。
- `pushTyped` 记录；`popTyped` 读取并按类型 load/store。
- 帧 alloca 仍按 i64 尺寸（8 字节槽），但同一槽的后续访问用记录的窄类型（align 1 保守）。
- 验收：测试基线全绿、五场景性能不回退（±5%）。

### S2. 动态类型不匹配的处理
- 一个槽被不同类型写入（如先 u32 后 u64）→ 用最后一次写入的类型（线性翻译下成立）。
- 跨基本块（JMP 目标）→ 保守清除该槽的类型（回到 i64）。
- 验收：同上 + AOT battery 28/28。

### S3. 寄存器（%regN）类型化
- `regN` 是 VM 寄存器，线程级、跨指令使用；类型化需要同样处理（`regTd_[r]`）。
- 验收：同上。

### S4. 地址模型
- 在 S1–S3 稳定的基础上，把 LEA/mode1 访问的地址从 i64 改为 ptr 类型的 SSA，
  目标是让 LLVM 生成 SIB 缩放寻址（C 的 `(%rsp,%rax,4)`）。
- 验收：迭代 fib ≤ 20ms（当前 24.8ms）且不回退其他场景；否则回滚 S4。

### S5. 循环规范化（可选，风险最高）
- 把栈式循环翻译为 phi 循环；仅在 S1–S4 全部达标后评估。

## 回滚点

每步完成后提交（`S1: …`、`S2: …`），任一步验收失败即 `git checkout <上一步提交> -- src/aot.cpp`。
基线分支 `backup/pre-backend-rewrite` 永远可回到重写前状态。

## 验收总则

- 测试：解释器 30/30、JIT 15/15、AOT 22、AOT battery 28/28、VM 43/43、C VM 30/30+37/37、差分 300/300。
- 性能：五场景不低于基线的 95%（fib 迭代 24.8ms、递归 18.3ms、arr 1.71ms、str 1.77ms、xorshift 2.83、LCG 1.73）。
- 任何一步不达标 → 回滚该步，不带着半成品前进。
