# AOT 后端重写设计（层 1：类型化值模型）

日期：2026-12-13 · 分支 `backend-rewrite` · 基线 tag `pre-backend-rewrite-20261213-172410`

## 现状（已核实）

`src/aot.cpp` 的 `ld(td,off)`/`st(td,off,v)` **已经是按访问类型化的**（`load/store irTy(td)`，每条
指令按自己的 td 收发），所以「把槽从 i64 改成类型化」这一层实际上不存在——原设计文档 S1 的
前提有误，已修正。

真正的剩余差距只有两处：
1. **指针值的表示**：VM 把地址存成 i64（`ptrtoint`），地址运算在 i64 域做，访问时再 `inttoptr`；
   LLVM 因此看不到指针来源（84 轮的来源跟踪只覆盖了 mode1 访问，算术仍在 i64 域）。
2. **循环形状**：字节码的栈式循环靠 LLVM 的 mem2reg 恢复，形状不如 C 的规范循环，
   LLVM 的调度/向量化收益打折。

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

## S1' 细化：指针值表示（待实施）

### 改动点（`src/aot.cpp`）

1. **LEA**：`LEA 0, off`（mode0）当前发射 `%v = ptrtoint gep(off)` 后 `pushTyped(TD_PTR, %v)`。
   改为：把 ptr 存入一个 **ptr 槽**——新增 `std::map<std::string, std::string> ptrSlot_;`
   （位置 → ptr 类型 SSA），`st/ld` 对 ptr 槽发射 `store ptr`/`load ptr`，不再 ptrtoint。
2. **ADD/SUB**：当一侧来自 ptr 槽：发射 `%g = getelementptr i8, ptr, i64 off`（i8 或类型化），
   结果记录为 ptr（ptrSlot_），并保留现有 prov_/provArr_ 供 mode1 用。
3. **mode1 LOAD/STORE**：地址来自 ptr 槽 → 直接用它（去掉 inttoptr）。
4. **边界**：指针参与比较/截断/算术外的运算时，按需 `ptrtoint` 回 i64（保守回退）。
5. **复制/搬运**：MOV/PUSH_REG/POP_REG/STORE mode0 同步 ptrSlot_（与 prov_ 合并为一套）。

### 预期 IR 前后对比（fibit 的热点 store）

```llvm
; 前（当前）：
%p = getelementptr i8, ptr %frame, i64 324   ; 地址槽
%t = ptrtoint ptr %p39 to i64
store i64 %t, ptr %p
...
%a = inttoptr i64 %addr to ptr
store i32 %v, ptr %a
; 后（S1'）：
%a = getelementptr i8, ptr %arr0, i64 %off   ; 全程 ptr
store i32 %v, ptr %a
```

### 验收

- 测试基线全绿（30/30、15/15、22、28/28、43/43、30/30+37/37、300/300）。
- 五场景不低于基线 95%；迭代 fib 目标 ≤20ms。
- 失败即 `git checkout <上一提交> -- src/aot.cpp`，不带半成品。
