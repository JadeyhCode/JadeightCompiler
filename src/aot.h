// aot.h — 提前编译（AOT）：把 v3 字节码模块翻译成 LLVM IR
//
// 与 JIT 的分工：
//   · JIT（Jadeight2ReWrite/jit.hpp）= 运行期现场编译，copy-and-patch，微秒级；
//   · AOT（本文件）= 编译期把整个模块变成原生代码，交给 llc -O3 优化并链接成独立可执行文件。
//
// 产物：一段文本 IR（.ll）。驱动再用 `llc-14 -O3 -filetype=obj` 出目标文件，
// 与 runtime/j8rt.c 链接成可执行文件。
#pragma once

#include <string>
#include <vector>

#include "isa.hpp"

namespace j8 {

// 数组槽区域：帧内偏移、字节数、元素宽度（用于类型化 GEP，让 LLVM 生成 SIB 缩放寻址）
struct AotArrayInfo {
    long offset = 0;
    long width = 0;
    int elemW = 0;
};

// 成功时把 IR 文本写入 ir；失败时把原因写入 err（含不支持的指令/偏移）。
// arrays: 每个函数的数组槽区域；这些区域单独 alloca，
// 避免动态下标写入与标量槽别名导致标量无法被提升到寄存器。
bool emitAotIR(const jadeight::ModuleImage& img,
               const std::vector<std::string>& externNames,
               const std::string& triple,
               std::string& ir,
               std::string& err,
               const std::vector<std::vector<AotArrayInfo>>* arrays = nullptr,
               const std::vector<std::pair<std::string, std::pair<std::string, std::vector<std::string>>>>*
                   externSigs = nullptr,
               int threads = 0);

} // namespace j8
