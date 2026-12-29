// codegen.cpp — J8 代码生成实现
#include "codegen.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>

namespace j8 {

using namespace jadeight;

std::string_view CodeGen::Emitter::nameOf(uint8_t op) { return jadeight::opName(op); }

// ==================== opcode 选择 ====================
// VmNum 定义于 common.h

static VmNum vmNum(Type* t) {
    if (!t) return VmNum::U64;
    switch (t->kind) {
        case TypeKind::U8: case TypeKind::Bool: case TypeKind::Char: return VmNum::U8;
        case TypeKind::U16: return VmNum::U16;
        case TypeKind::U32: case TypeKind::Ent: return VmNum::U32;
        case TypeKind::U64: return VmNum::U64;
        case TypeKind::I8: return VmNum::I8;
        case TypeKind::I16: return VmNum::I16;
        case TypeKind::I32: return VmNum::I32;
        case TypeKind::I64: return VmNum::I64;
        case TypeKind::F64: return VmNum::F64;
        case TypeKind::Ptr: return VmNum::Ptr;
        default: return VmNum::U64;
    }
}
static int vmW(VmNum n) {
    switch (n) { case VmNum::U8: case VmNum::I8: return 1;
                 case VmNum::U16: case VmNum::I16: return 2;
                 case VmNum::U32: case VmNum::I32: return 4;
                 default: return 8; }
}

// 有符号整型复用同宽无符号 opcode（VM 的按位/移位/寄存器指令没有符号变体）
// ISA v3 把「宽度 + 符号 + 浮点 + 指针」合并成一个参数字节（TypeDesc），
// 所以 v2 里 kAdd/kMul/opCmpLT/... 这些"按类型选 opcode"的表全部塌缩成 tdOf()。
// 旧的 helper 名字保留为别名，调用点只多传一个 opcode：insT(OP_ADD, kAdd(n))。
static uint8_t tdOf(VmNum n) {
    switch (n) {
        case VmNum::U8: return TD_U8;
        case VmNum::I8: return TD_I8;
        case VmNum::U16: return TD_U16;
        case VmNum::I16: return TD_I16;
        case VmNum::U32: return TD_U32;
        case VmNum::I32: return TD_I32;
        case VmNum::U64: return TD_U64;
        case VmNum::I64: return TD_I64;
        case VmNum::F64: return TD_F64;
        case VmNum::Ptr: return TD_PTR;
        default: return TD_U64;
    }
}
static const auto kAdd = tdOf, kSub = tdOf, kShl = tdOf, kShr = tdOf, kShri = tdOf;
static const auto kAnd = tdOf, kOr = tdOf, kXor = tdOf, kNot = tdOf;
static const auto kRegMovi = tdOf, kRegPush = tdOf, kRegPop = tdOf, kRegLoad = tdOf, kRegStore = tdOf;
static const auto opMul = tdOf, opDiv = tdOf, opSqrt = tdOf, opLog = tdOf;
static const auto opCmpLT = tdOf, opCmpEQ = tdOf, opCmpGT = tdOf;

// ==================== 内部工具 ====================
std::string CodeGen::newLabel(const std::string& prefix) {
    return "L" + prefix + "_" + std::to_string(labelCount_++);
}

FuncInstance* CodeGen::helper(const std::string& name) {
    auto it = sema_->functions.find(name);
    if (it == sema_->functions.end()) return nullptr;
    auto it2 = it->second.instances.find(name);
    if (it2 != it->second.instances.end()) return it2->second;
    return sema_->getInstance(name, {});
}

void CodeGen::pushConst(int width, uint64_t value, const std::string& comment) {
    switch (width) {
        case 1: insT(OP_MOVI, kRegMovi(VmNum::U8), "R0, " + std::to_string(value), comment); insT(OP_PUSH_REG, kRegPush(VmNum::U8), "R0"); break;
        case 2: insT(OP_MOVI, kRegMovi(VmNum::U16), "R0, " + std::to_string(value)); insT(OP_PUSH_REG, kRegPush(VmNum::U16), "R0"); break;
        case 4: insT(OP_MOVI, kRegMovi(VmNum::U32), "R0, " + std::to_string(value)); insT(OP_PUSH_REG, kRegPush(VmNum::U32), "R0"); break;
        case 8: insT(OP_MOVI, kRegMovi(VmNum::U64), "R0, " + std::to_string(value)); insT(OP_PUSH_REG, kRegPush(VmNum::U64), "R0"); break;
        default: break;
    }
    em_.pushD(width);
}

void CodeGen::pushReg(int reg, int width) {
    switch (width) {
        case 1: insT(OP_PUSH_REG, kRegPush(VmNum::U8), "R" + std::to_string(reg)); break;
        case 2: insT(OP_PUSH_REG, kRegPush(VmNum::U16), "R" + std::to_string(reg)); break;
        case 4: insT(OP_PUSH_REG, kRegPush(VmNum::U32), "R" + std::to_string(reg)); break;
        case 8: insT(OP_PUSH_REG, kRegPush(VmNum::U64), "R" + std::to_string(reg)); break;
        default: break;
    }
    em_.pushD(width);
}

void CodeGen::popReg(int reg, int width) {
    switch (width) {
        case 1: insT(OP_POP_REG, kRegPop(VmNum::U8), "R" + std::to_string(reg)); break;
        case 2: insT(OP_POP_REG, kRegPop(VmNum::U16), "R" + std::to_string(reg)); break;
        case 4: insT(OP_POP_REG, kRegPop(VmNum::U32), "R" + std::to_string(reg)); break;
        case 8: insT(OP_POP_REG, kRegPop(VmNum::U64), "R" + std::to_string(reg)); break;
        default: break;
    }
    em_.popD(width);
}

void CodeGen::loadSlot(int reg, int width, int off) {
    switch (width) {
        case 1: insT(OP_LOAD, kRegLoad(VmNum::U8), "R" + std::to_string(reg) + ", 0, " + std::to_string(off)); break;
        case 2: insT(OP_LOAD, kRegLoad(VmNum::U16), "R" + std::to_string(reg) + ", 0, " + std::to_string(off)); break;
        case 4: insT(OP_LOAD, kRegLoad(VmNum::U32), "R" + std::to_string(reg) + ", 0, " + std::to_string(off)); break;
        case 8: insT(OP_LOAD, kRegLoad(VmNum::U64), "R" + std::to_string(reg) + ", 0, " + std::to_string(off)); break;
        default: break;
    }
}

void CodeGen::storeSlot(int reg, int width, int off) {
    switch (width) {
        case 1: insT(OP_STORE, kRegStore(VmNum::U8), "R" + std::to_string(reg) + ", 0, " + std::to_string(off)); break;
        case 2: insT(OP_STORE, kRegStore(VmNum::U16), "R" + std::to_string(reg) + ", 0, " + std::to_string(off)); break;
        case 4: insT(OP_STORE, kRegStore(VmNum::U32), "R" + std::to_string(reg) + ", 0, " + std::to_string(off)); break;
        case 8: insT(OP_STORE, kRegStore(VmNum::U64), "R" + std::to_string(reg) + ", 0, " + std::to_string(off)); break;
        default: break;
    }
}

void CodeGen::loadPtr(int reg, int width, int slot) {
    switch (width) {
        case 1: insT(OP_LOAD, kRegLoad(VmNum::U8), "R" + std::to_string(reg) + ", 1, " + std::to_string(slot)); break;
        case 2: insT(OP_LOAD, kRegLoad(VmNum::U16), "R" + std::to_string(reg) + ", 1, " + std::to_string(slot)); break;
        case 4: insT(OP_LOAD, kRegLoad(VmNum::U32), "R" + std::to_string(reg) + ", 1, " + std::to_string(slot)); break;
        case 8: insT(OP_LOAD, kRegLoad(VmNum::U64), "R" + std::to_string(reg) + ", 1, " + std::to_string(slot)); break;
        default: break;
    }
}

void CodeGen::storePtr(int reg, int width, int slot) {
    switch (width) {
        case 1: insT(OP_STORE, kRegStore(VmNum::U8), "R" + std::to_string(reg) + ", 1, " + std::to_string(slot)); break;
        case 2: insT(OP_STORE, kRegStore(VmNum::U16), "R" + std::to_string(reg) + ", 1, " + std::to_string(slot)); break;
        case 4: insT(OP_STORE, kRegStore(VmNum::U32), "R" + std::to_string(reg) + ", 1, " + std::to_string(slot)); break;
        case 8: insT(OP_STORE, kRegStore(VmNum::U64), "R" + std::to_string(reg) + ", 1, " + std::to_string(slot)); break;
        default: break;
    }
}

// 分支：flag(u8 在栈顶) != 0 → lTrue；== 0 → lFalse
void CodeGen::branchOnFlag(const std::string& lTrue, const std::string& lFalse) {
    // v3 的 BRANCH 自己弹 u8 条件：非 0 → lTrue，否则落空走 JMP lFalse。
    ins(OP_BRANCH, lTrue, "cond != 0");
    em_.popD(1);
    jumpTo(lFalse);
}

void CodeGen::jumpTo(const std::string& target) {
    // v3 只有标签跳转：标签由汇编器按「函数相对偏移」解析，编译期不再算绝对地址
    ins(OP_JMP, target);
}

// ==================== 生成流程 ====================
void CodeGen::measureAll() {
    codeSizes_.clear();
    labelPos_.clear();
    callEdges_.assign(sema_->instances.size(), {});
    counting_ = true;
    for (size_t i = 0; i < sema_->instances.size(); ++i) {
        FuncInstance* inst = sema_->instances[i];
        labelPos_.emplace_back();
        em_.reset(true, nullptr, &labelPos_.back());
        emitFunction(inst, static_cast<int>(i), true);
        codeSizes_.push_back(static_cast<int>(em_.pc));
        inst->maxExprDepth = em_.maxDepth;
    }
    counting_ = false;
}

// 按调用图剪掉不可达函数（helper 占 .bc 的大头：hello 3.6 KB 里 ~2.5 KB 是没用到的）
void CodeGen::pruneUnreachable() {
    if (sema_->usesReflection) return;   // 反射：函数可能被按名调用，不能剪
    if (anyIndirect_ || callEdges_.size() != sema_->instances.size()) return;
    const size_t n = sema_->instances.size();
    std::vector<bool> keep(n, false);
    std::vector<int> work;
    auto push = [&](int i) {
        if (i < 0 || static_cast<size_t>(i) >= n || keep[static_cast<size_t>(i)]) return;
        keep[static_cast<size_t>(i)] = true; work.push_back(i);
    };
    push(mainIndex_);
    // witness 入口可能被运行时动态派发 → 全部保留
    for (auto& w : sema_->witnesses)
        for (auto* fi : w.methodEntries) push(instanceIndex(fi));
    while (!work.empty()) {
        const int i = work.back(); work.pop_back();
        for (int c : callEdges_[static_cast<size_t>(i)]) push(c);
    }
    size_t kept = 0;
    for (bool k : keep) kept += k ? 1 : 0;
    if (kept == n) return;
    std::vector<FuncInstance*> next;
    next.reserve(kept);
    for (size_t i = 0; i < n; ++i) if (keep[i]) next.push_back(sema_->instances[i]);
    sema_->instances = std::move(next);
    mainIndex_ = -1;
    for (size_t i = 0; i < sema_->instances.size(); ++i)
        if (sema_->instances[i]->isMain) { mainIndex_ = static_cast<int>(i); break; }
    planStatics();
    layoutFnTable();   // 静态区重排后函数名表空间也要重算（否则 measure/emit 尺寸不一致）
    rebuildInstanceIndexCache();
    measureAll();   // 重新计数（大小/标签按新集合）
}

void CodeGen::planStatics() {
    staticOff_.clear();
    staticData_.clear();
    staticTotal_ = 0;
    // 全局变量：共享偏移（键 "G::name"），初值取常量
    for (auto& [gname, gslot] : sema_->globals) {
        const int off = staticTotal_;
        staticOff_["G::" + gname] = off;
        const int w = gslot.width > 0 ? gslot.width : 8;
        std::vector<uint8_t> bytes(static_cast<size_t>(w), 0);
        for (Decl* gd : sema_->globalDecls) {
            if (!gd || gd->name != gname || (!gd->init && gd->fieldInits.empty())) continue;
            if (!gd->fieldInits.empty()) {
                auto writeConst = [&](int at, int maxW, Expr* fi) {
                    uint64_t litv = 0;
                    bool have = false;
                    if (fi->constVal && fi->constVal->valid) { litv = fi->constVal->i; have = true; }
                    else if (fi->kind == ExprKind::IntLit) { litv = fi->intVal; have = true; }
                    else if (fi->kind == ExprKind::CharLit) { litv = fi->intVal; have = true; }
                    if (!have) return;
                    for (int b = 0; b < maxW && b < 8; ++b) {
                        const int pos = at + b;
                        if (pos >= 0 && pos < w)
                            bytes[static_cast<size_t>(pos)] = static_cast<uint8_t>((litv >> (b * 8)) & 0xFF);
                    }
                };
                if (gd->arraySize > 0) {
                    const int n = gd->arraySize;
                    const int ew = n > 0 ? w / n : 1;
                    int k2 = 0;
                    for (auto& fi : gd->fieldInits) {
                        if (k2 >= n) break;
                        writeConst(k2 * ew, ew, fi.get());
                        ++k2;
                    }
                } else {
                    Type* gdt = sema_->resolveType(gd->retTypeName);
                    if (gdt && gdt->isStruct() && sema_->structs.count(gdt->name)) {
                        bool tooMany = false;
                        auto plan = sema_->structInitPlan(sema_->structs.at(gdt->name), gd->fieldInits.size(), tooMany);
                        for (size_t i = 0; i < gd->fieldInits.size() && i < plan.size(); ++i)
                            writeConst(plan[i].offset, plan[i].width, gd->fieldInits[i].get());
                    }
                }
                break;
            }
            if (gd->init->kind == ExprKind::StrLit) {
                const std::string& txt = gd->init->name.empty() ? gd->init->strVal : gd->init->name;
                for (size_t k = 0; k < txt.size() && static_cast<int>(k) < w; ++k)
                    bytes[k] = static_cast<uint8_t>(txt[k]);
                break;
            }
            if (gd->init->constVal && gd->init->constVal->valid && !gd->init->constVal->isFloat) {
                const uint64_t v = gd->init->constVal->i;
                for (int b = 0; b < w && b < 8; ++b) bytes[static_cast<size_t>(b)] = static_cast<uint8_t>((v >> (b * 8)) & 0xFF);
            }
            break;
        }
        staticData_[off] = std::move(bytes);
        staticTotal_ += w;
    }
    std::function<void(Stmt*, FuncInstance*)> scanStatic = [&](Stmt* st, FuncInstance* inst) {
        if (!st) return;
        if (st->kind == StmtKind::VarDecl && st->varDecl && st->varDecl->isStatic) {
            VarDeclStmt* vd = st->varDecl.get();
            const std::string key = inst->key + "::" + vd->name;
            if (staticOff_.count(key)) return;
            int w = 8;
            auto it = inst->slots.find(vd->varId);
            if (it != inst->slots.end() && it->second.width > 0) w = it->second.width;
            const int off = staticTotal_;
            staticOff_[key] = off;
            std::vector<uint8_t> bytes(static_cast<size_t>(w), 0);
            if (vd->init && vd->init->constVal && vd->init->constVal->valid && !vd->init->constVal->isFloat) {
                const uint64_t v = vd->init->constVal->i;
                for (int b = 0; b < w && b < 8; ++b) bytes[static_cast<size_t>(b)] = static_cast<uint8_t>((v >> (b * 8)) & 0xFF);
            }
            staticData_[off] = std::move(bytes);
            staticTotal_ += w;
            return;
        }
        for (auto& b : st->body) scanStatic(b.get(), inst);
        scanStatic(st->single.get(), inst);
        scanStatic(st->catchBody.get(), inst);
        for (auto& c : st->cases) scanStatic(c.body.get(), inst);
        scanStatic(st->defaultBody.get(), inst);
    };
    for (auto* inst : sema_->instances) scanStatic(inst->compileBody, inst);
    if (std::getenv("J8_DEBUG_STATIC")) {
        std::fprintf(stderr, "[statics] total=%d keys:", staticTotal_);
        for (auto& kv : staticOff_) std::fprintf(stderr, " %s=%d", kv.first.c_str(), kv.second);
        std::fprintf(stderr, "\n");
    }
}

// 反射：函数名表。两步：先把表所需空间算进静态块（measure 之前必须确定），
// 再在 assignOffsets 之后把入口偏移填进去（入口偏移此时才已知）。
static std::vector<std::pair<std::string, uint32_t>> fnTableNames(Sema* sema) {
    std::vector<std::pair<std::string, uint32_t>> fns;
    for (auto* fi : sema->instances) {
        if (!fi || !fi->compileBody) continue;
        std::string nm = fi->fn ? fi->fn->name : fi->key;
        if (nm.empty()) nm = fi->key;
        fns.push_back({nm, 0});
    }
    return fns;
}

void CodeGen::layoutFnTable() {
    fntabOff_ = -1;
    auto fns = fnTableNames(sema_);
    if (fns.empty()) return;
    size_t nameBytes = 0;
    for (auto& kv : fns) nameBytes += kv.first.size() + 1;
    const size_t size = 4 + fns.size() * 8 + nameBytes;
    fntabOff_ = staticTotal_;
    staticData_[staticTotal_] = std::vector<uint8_t>(size, 0);
    staticTotal_ += static_cast<int>(size);
}

void CodeGen::fillFnTable() {
    if (fntabOff_ < 0) return;
    auto fns = fnTableNames(sema_);
    if (fns.empty()) return;
    size_t nameBytes = 0;
    for (auto& kv : fns) nameBytes += kv.first.size() + 1;
    const size_t headerBytes = 4 + fns.size() * 8;
    std::vector<uint8_t> bytes(headerBytes + nameBytes, 0);
    auto put32 = [&](size_t off, uint32_t v) {
        bytes[off] = static_cast<uint8_t>(v & 0xFF);
        bytes[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        bytes[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
        bytes[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
    };
    put32(0, static_cast<uint32_t>(fns.size()));
    size_t nameCursor = headerBytes;
    for (size_t i = 0; i < fns.size(); ++i) {
        put32(4 + i * 8, static_cast<uint32_t>(nameCursor));
        put32(4 + i * 8 + 4, static_cast<uint32_t>(i < codeOff_.size() ? codeOff_[i] : 0));
        std::memcpy(bytes.data() + nameCursor, fns[i].first.c_str(), fns[i].first.size() + 1);
        nameCursor += fns[i].first.size() + 1;
    }
    staticData_[fntabOff_] = std::move(bytes);
}

void CodeGen::layoutData() {
    dataCursor_ = 0;
    stringRelOff_.clear();
    // 字符串
    for (const std::string& s : strings_) {
        if (!stringRelOff_.count(s)) {
            stringRelOff_[s] = dataCursor_;
            dataCursor_ += static_cast<int>(s.size()) + 1;   // NUL 结尾
        }
    }
    // witness 表（每条目 4 字节）
    for (auto& w : sema_->witnesses) {
        w.dataOff = dataCursor_;
        dataCursor_ += static_cast<int>(w.methodEntries.size()) * 4;
    }
}

void CodeGen::assignOffsets() {
    int cur = 0;
    codeOff_.clear();
    for (size_t i = 0; i < sema_->instances.size(); ++i) {
        codeOff_.push_back(cur);
        cur += codeSizes_[i];
    }
    dataStart_ = cur;
}

void CodeGen::computeStackSizes() {
    // 调用图 DFS
    struct Frame { int64_t spCost; };
    std::vector<int64_t> spCost(sema_->instances.size(), 0);
    for (size_t i = 0; i < sema_->instances.size(); ++i) {
        FuncInstance* inst = sema_->instances[i];
        spCost[i] = inst->retBytes + inst->paramBytes + (inst->isMain ? 0 : 8) +
                    inst->localBytes + inst->maxExprDepth;
    }
    // 边：inst 内 resolved 调用（caller -> callee）。
    // 动态派发（协议 witness）不再给每个函数连到所有 witness 入口：旧实现
    // 44552 函数 × 数万入口 = 稠密边表，内存冲到 6GB 且 DFS 必然判递归。
    // 只要存在动态派发，就保守地按递归处理（用默认 1MB 栈）并跳过 DFS。
    bool hasDynDispatch = false;
    std::vector<std::vector<int>> edges(sema_->instances.size());
    for (size_t i = 0; i < sema_->instances.size(); ++i) {
        FuncInstance* inst = sema_->instances[i];
        std::function<void(Expr*)> walk = [&](Expr* e) {
            if (!e) return;
            if (e->resolved && e->resolved->isDynamicDispatch) hasDynDispatch = true;
            if (e->resolved && e->resolved->callee) {
                auto it = instanceIndexCache_.find(e->resolved->callee);
                if (it != instanceIndexCache_.end()) {
                    edges[i].push_back(it->second);
                }
            }
            walk(e->lhs.get()); walk(e->rhs.get()); walk(e->cond.get());
            walk(e->thenExpr.get()); walk(e->elseExpr.get());
            for (auto& a : e->args) walk(a.get());
        };
        if (inst->compileBody) {
            std::function<void(Stmt*)> walkS = [&](Stmt* s) {
                if (!s) return;
                walk(s->cond.get()); walk(s->init.get()); walk(s->step.get()); walk(s->expr.get());
                if (s->varDecl) walk(s->varDecl->init.get());
                if (s->forVar) walk(s->forVar->init.get());
                for (auto& b : s->body) walkS(b.get());
                if (s->single) walkS(s->single.get());
            };
            walkS(inst->compileBody);
        }
    }

    bool recursion = hasDynDispatch;
    int64_t maxSp = 0;
    int maxDepth = 0;
    std::vector<bool> visited(sema_->instances.size(), false);
    std::vector<bool> inStack(sema_->instances.size(), false);
    // 每个函数都连到所有 witness 入口，调用图是稠密 DAG：不记忆化时 DFS 会把
    // 每条路径重走一遍，路径数指数爆炸（全量工程卡死 25+ 分钟）。
    // 记录已用过的最大累计栈，只有更大的 acc 才继续展开。
    std::vector<int64_t> bestAcc(sema_->instances.size(), -1);
    std::vector<int> bestDepth(sema_->instances.size(), -1);
    std::function<void(int, int64_t, int)> dfs = [&](int i, int64_t acc, int depth) {
        if (inStack[i]) { recursion = true; return; }
        if (bestAcc[i] >= acc && bestDepth[i] >= depth) return;
        if (acc > bestAcc[i]) bestAcc[i] = acc;
        if (depth > bestDepth[i]) bestDepth[i] = depth;
        visited[i] = true;
        inStack[i] = true;
        acc += spCost[i];
        maxSp = std::max(maxSp, acc);
        maxDepth = std::max(maxDepth, depth + 1);
        for (int c : edges[i]) dfs(c, acc, depth + 1);
        inStack[i] = false;
    };
    if (!recursion) {
        if (mainIndex_ >= 0) dfs(mainIndex_, 0, 0);
        // 也检查未被 main 触达的实例链（如 helper）
        for (size_t i = 0; i < sema_->instances.size(); ++i) {
            if (!visited[i]) dfs(static_cast<int>(i), 0, 0);
        }
    }

    if (recursion) {
        // --stack 显式指定优先；否则用递归默认栈
        stackSize_ = opts_.stackSize > 0 ? opts_.stackSize : opts_.recursionStackSize;
        // 递归深度上限 ≈ stackSize/帧大小；作用域容量按栈大小放大，避免作用域栈越界
        scopeSize_ = static_cast<uint32_t>(std::max<int64_t>(64, stackSize_ / 8));
    } else {
        int64_t need = maxSp + 1024;
        stackSize_ = static_cast<uint32_t>(opts_.stackSize > 0 ? opts_.stackSize : std::max<int64_t>(need, 16384));
        scopeSize_ = static_cast<uint32_t>(std::max<int64_t>(std::max(maxDepth + 8, 8), stackSize_ / 8));
    }
}

void CodeGen::emitDataSection(std::string& asmText) {
    em_.reset(false, &asmText, nullptr);
    em_.comment("=== 数据段 ===");
    std::set<std::string> emitted; // 去重：与 layoutData 的偏移分配一致（按首次出现顺序）
    for (const auto& s : strings_) {
        if (emitted.count(s)) continue; // 重复字面量只发射一次
        emitted.insert(s);
        // 注释里不能出现换行（汇编器按行解析），把不可打印字符转义
        std::string disp;
        for (char c : s) {
            if (c == '\n') disp += "\\n";
            else if (c == '\t') disp += "\\t";
            else if (c == '\r') disp += "\\r";
            else disp += c;
        }
        em_.comment("string \"" + disp + "\"");
        for (unsigned char c : s) em_.dataByte(c);
        em_.dataByte(0);
    }
    for (auto& w : sema_->witnesses) {
        em_.comment("witness " + w.proto + "::" + w.type);
        for (auto* fi : w.methodEntries) {
            auto it = instanceIndexCache_.find(fi);
            int off = (it != instanceIndexCache_.end()) ? codeOff_[it->second] : 0;
            em_.dataByte(static_cast<uint8_t>(off & 0xFF));
            em_.dataByte(static_cast<uint8_t>((off >> 8) & 0xFF));
            em_.dataByte(static_cast<uint8_t>((off >> 16) & 0xFF));
            em_.dataByte(static_cast<uint8_t>((off >> 24) & 0xFF));
        }
    }
}

bool CodeGen::generate(std::string& asmText, std::vector<uint8_t>& outBytes,
                       uint32_t& argSize, uint32_t& retSize, uint32_t& entry) {
    // 收集字符串字面量（先遍历一次，保证字符串先于 witness 且按需去重）
    std::function<void(Expr*)> collectS = [&](Expr* e) {
        if (!e) return;
        if (e->kind == ExprKind::StrLit) strings_.push_back(e->strVal);
        collectS(e->lhs.get()); collectS(e->rhs.get()); collectS(e->cond.get());
        collectS(e->thenExpr.get()); collectS(e->elseExpr.get());
        for (auto& a : e->args) collectS(a.get());
    };
    std::function<void(Stmt*)> collectSt = [&](Stmt* s) {
        if (!s) return;
        collectS(s->cond.get()); collectS(s->init.get()); collectS(s->step.get()); collectS(s->expr.get());
        if (s->varDecl) collectS(s->varDecl->init.get());
        if (s->forVar) collectS(s->forVar->init.get());
        for (auto& b : s->body) collectSt(b.get());
        if (s->single) collectSt(s->single.get());
        // switch 的 case/default 体、try 的 catch 体等（此前漏掉：case 内 printf 合成的字符串未进数据段）
        for (auto& c : s->cases) collectSt(c.body.get());
        if (s->defaultBody) collectSt(s->defaultBody.get());
        if (s->catchBody) collectSt(s->catchBody.get());
    };
    for (auto* inst : sema_->instances) {
        if (inst->compileBody) collectSt(inst->compileBody);
    }

    // 找到 main
    for (size_t i = 0; i < sema_->instances.size(); ++i) {
        if (sema_->instances[i]->isMain) { mainIndex_ = static_cast<int>(i); break; }
    }
    if (mainIndex_ < 0) {
        Diag::error({0, 0}, "missing main function");
        return false;
    }

    planStatics();          // 静态区规划必须独立于 DCE（含 FUNC_ADDR 的程序会跳过剪枝）
    layoutFnTable();        // 函数名表空间必须在 measure 前确定
    planStructRetTemps();   // 为结构体返回值调用点分配调用者帧内稳定缓冲区
    rebuildInstanceIndexCache();
    measureAll();
    if (getenv("J8C_PROFILE")) fprintf(stderr, "[cg] measureAll done\n");
    pruneUnreachable();
    if (getenv("J8C_PROFILE")) fprintf(stderr, "[cg] prune done\n");
    if (getenv("J8_DEBUG_LABELS")) {
        for (size_t i = 0; i < labelPos_.size(); ++i) {
            fprintf(stderr, "[labels %zu] %zu entries, first=%s->%d\n", i, labelPos_[i].size(),
                    labelPos_[i].empty() ? "-" : labelPos_[i].begin()->first.c_str(),
                    labelPos_[i].empty() ? -1 : labelPos_[i].begin()->second);
        }
    }
    layoutData();
    assignOffsets();
    fillFnTable();
    if (getenv("J8C_PROFILE")) fprintf(stderr, "[cg] fillFnTable done\n");
    computeStackSizes();
    if (getenv("J8C_PROFILE")) fprintf(stderr, "[cg] stackSizes done\n");

    // emit 阶段（标签计数器重置，保证与 measure 趟的名字一致）
    labelCount_ = 0;
    labelPosEmit_.clear();
    for (size_t i = 0; i < sema_->instances.size(); ++i) labelPosEmit_.emplace_back();
    // -g：调试行记录按最终函数实例集合重建
    dbgLines_.assign(sema_->instances.size(), {});
    localDeclPc_.assign(sema_->instances.size(), {});
    asmText.clear();
    // ISA v3：每个函数用 .FUNC 划出来（汇编器据此产出函数目录），
    // .ENTRY 用绝对偏移，汇编器会换算成入口函数下标。
    // .ENTRY 必须用函数名：汇编器把「小于函数总数的数字」当函数下标，
    // 而 main 的字节偏移（5749）远小于函数总数（3.6 万），会被误当第 5749 个函数。
    asmText += ".ENTRY " + sema_->instances[static_cast<size_t>(mainIndex_)]->key + "\n";
    for (size_t i = 0; i < sema_->instances.size(); ++i) {
        FuncInstance* fi2 = sema_->instances[i];
        asmText += ".FUNC " + fi2->key + " " + std::to_string(fi2->paramBytes) + " " +
                   std::to_string(fi2->retBytes) + "\n";
        em_.reset(false, &asmText, &labelPosEmit_[i]);
        em_.dbgLines = opts_.debugInfo ? &dbgLines_[i] : nullptr;
        em_.clearLoc();
        emitFunction(fi2, static_cast<int>(i), false);
        em_.dbgLines = nullptr;
        if (getenv("J8_DEBUG_LABELS")) {
            fprintf(stderr, "  inst=%zu emit-labels=%zu\n", i, labelPosEmit_[i].size());
            for (auto& [n2, p2] : labelPos_[i]) fprintf(stderr, "    %s=%d\n", n2.c_str(), p2);
            int mism = 0;
            for (auto& [n, p] : labelPos_[i]) {
                auto it = labelPosEmit_[i].find(n);
                int pe = (it != labelPosEmit_[i].end()) ? it->second : -1;
                if (pe != p) {
                    if (mism < 5) fprintf(stderr, "  LABEL MISMATCH inst=%zu %s measure=%d emit=%d\n", i, n.c_str(), p, pe);
                    ++mism;
                }
            }
            if (mism) fprintf(stderr, "  inst=%zu: %d mismatches\n", i, mism);
        }
    }
    if (getenv("J8C_PROFILE")) fprintf(stderr, "[cg] emit functions done\n");
    // 数据段单独划一个"函数"，免得落进最后一个代码函数里（永不调用）
    asmText += ".FUNC __data 0 0\n";
    emitDataSection(asmText);

    // 汇编（纯字节码，无头部；函数目录从 asmblr.funcs 取）
    const bool prof = getenv("J8C_PROFILE") != nullptr;
    auto t0 = std::chrono::steady_clock::now();
    Assembler asmblr;
    asmblr.pureBinary = true;
    uint32_t as_, rs, en;
    if (!asmblr.assemble(asmText, outBytes, as_, rs, en)) {
        if (getenv("J8_DUMP_ASM")) {
            std::istringstream dbg(asmText);
            std::string ln;
            int k = 0;
            while (std::getline(dbg, ln) && k < 4000) { std::fprintf(stderr, "%5d| %s\n", ++k, ln.c_str()); }
        }
        Diag::error({0, 0}, "internal assembler failed: " + asmblr.error);
        return false;
    }
    if (prof) {
        auto t1 = std::chrono::steady_clock::now();
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        std::fprintf(stderr, "[j8c]   assemble    %6lld us\n", static_cast<long long>(us));
    }
    // 校验尺寸与预测一致（偏移正确性的强保证）
    int expect = dataStart_ + dataCursor_;
    if (static_cast<int>(outBytes.size()) != expect) {
        Diag::error({0, 0}, "internal: assembled size " + std::to_string(outBytes.size()) +
                            " != predicted " + std::to_string(expect));
        return false;
    }

    moduleFuncs = asmblr.funcs;
    // 数据段必须落在编译期算出的 dataStart_ 上（字符串/见证表地址全靠它）
    if (moduleFuncs.size() >= 2 && static_cast<int>(moduleFuncs.back().offset) != dataStart_) {
        Diag::error({0, 0}, "internal: data section offset " +
                            std::to_string(moduleFuncs.back().offset) + " != predicted " +
                            std::to_string(dataStart_));
        return false;
    }
    // 入口函数下标：entry 落在哪个函数的区间里
    if (getenv("J8C_PROFILE") && mainIndex_ >= 0 && static_cast<size_t>(mainIndex_) < moduleFuncs.size()) {
        fprintf(stderr, "[cg] entry en=%u codeOff=%d funcOff=%u mainIdx=%d nFuncs=%zu\n",
                (unsigned)en, codeOff_[mainIndex_], moduleFuncs[mainIndex_].offset, mainIndex_, moduleFuncs.size());
    }
    entryFuncIndex = 0;
    for (size_t i = 0; i < moduleFuncs.size(); ++i)
        if (en >= moduleFuncs[i].offset && en < moduleFuncs[i].offset + moduleFuncs[i].size) { entryFuncIndex = static_cast<uint32_t>(i); break; }
    argSize = 0;
    retSize = 0;
    entry = en;
    return true;
}

// ==================== 函数序言/尾声 ====================
void CodeGen::emitPrologue(FuncInstance* inst) {
    if (inst->isMain) {
        ins(OP_STACK_INIT, std::to_string(stackSize_) + " " + std::to_string(scopeSize_),
            "main: stack/scope init");
        // 先把本帧预留出来：初始化阶段的压栈（GET_ADDRS/world 循环）就落在局部槽之上，
        // 不会与局部槽共用同一段地址（否则 AOT 里 u64 压栈与 u32 局部槽会混宽）。
        ins(OP_STACK_ALLOC, std::to_string(inst->retBytes + inst->paramBytes + inst->localBytes),
            "frame: ret+params+locals");
        ins(OP_GET_ADDRS);
        insT(OP_POP_REG, kRegPop(VmNum::U64), "R11", "mgr");
        insT(OP_POP_REG, kRegPop(VmNum::U64), "R10", "&Thread");
        insT(OP_POP_REG, kRegPop(VmNum::U64), "R9", "sizeAddr");
        insT(OP_POP_REG, kRegPop(VmNum::U64), "R12", "bcBase -> R12");
    // static 局部：线程级静态区（t->statics，偏移见 kStaticsOff）+ 一次性初始化
        if (staticTotal_ > 0) {
            const int pslot = tempOffset(inst, 0);
            ins(OP_NEW_ARRAY, std::to_string(staticTotal_) + " " + std::to_string(pslot), "static block");
            // t->statics = block
            pushReg(10, 8);                                   // &Thread
            pushConst(8, 192);                                // kStaticsOff
            insT(OP_ADD, TD_PTR);
            popReg(0, 8);
            storeSlot(0, 8, tempOffset(inst, 1));
            loadSlot(0, 8, pslot);                            // block 指针
            storePtr(0, 8, tempOffset(inst, 1));
            // 初始值
            for (auto& [soff, bytes] : staticData_) {
                // 按 8/4/2/1 字节分块写入（pushConst 仅支持这些宽度；数组可能 >8 字节）
                int bpos = 0;
                while (bpos < static_cast<int>(bytes.size())) {
                    const int remain = static_cast<int>(bytes.size()) - bpos;
                    const int cw = remain >= 8 ? 8 : (remain >= 4 ? 4 : (remain >= 2 ? 2 : 1));
                    uint64_t v = 0;
                    for (int b = 0; b < cw; ++b) v |= static_cast<uint64_t>(bytes[static_cast<size_t>(bpos + b)]) << (b * 8);
                    pushStaticsBase(inst);                    // = 块指针（两级的第一级已含）
                    pushConst(8, static_cast<uint64_t>(soff + bpos));
                    insT(OP_ADD, TD_PTR);
                    popReg(0, 8);
                    storeSlot(0, 8, tempOffset(inst, 1));
                    pushConst(cw, v);
                    popReg(0, cw);
                    storePtr(0, cw, tempOffset(inst, 1));
                    bpos += cw;
                }
            }
        }
        // 反射全局：模块字节码基址 + 函数名表地址（静态块分配之后填）
    if (inst->isMain && inst->retType && !std::getenv("J8_NO_REFLGLOB")) {
        auto writeGlobal = [&](const std::string& gname, bool useReg12, int addOff) {
            auto so = staticOff_.find("G::" + gname);
            if (so == staticOff_.end()) return;
            // 目标槽地址
            pushStaticsBase(inst);
            pushConst(8, static_cast<uint64_t>(so->second));
            insT(OP_ADD, TD_PTR);
            popReg(0, 8);
            storeSlot(0, 8, tempOffset(inst, 3));
            if (useReg12) {
                pushReg(12, 8);
            } else {
                pushStaticsBase(inst);
                pushConst(8, static_cast<uint64_t>(addOff));
                insT(OP_ADD, TD_PTR);
            }
            popReg(0, 8);
            storePtr(0, 8, tempOffset(inst, 3));
        };
        writeGlobal("__j8_bcbase", true, 0);
        if (fntabOff_ >= 0) writeGlobal("__j8_fntab", false, fntabOff_);
    }
    // 全局函数指针初值：静态数据里无法编码运行期代码地址（bcBase+入口），改在 prologue 写
    if (inst->isMain) {
        for (Decl* gd : sema_->globalDecls) {
            if (!gd) continue;
            auto so = staticOff_.find("G::" + gd->name);
            if (so == staticOff_.end()) continue;
            auto storeFnAt = [&](Expr* fx, int relOff) {
                pushStaticsBase(inst);
                pushConst(8, static_cast<uint64_t>(so->second + relOff));
                insT(OP_ADD, TD_PTR);
                popReg(1, 8);
                const int tSlot = tempOffset(inst, 3);
                storeSlot(1, 8, tSlot);
                emitExpr(fx, inst);
                popReg(0, 8);
                storePtr(0, 8, tSlot);
            };
            if (std::getenv("J8_DBG_FNG")) std::fprintf(stderr, "[fnglob] %s init=%d\n", gd->name.c_str(), gd->init ? (int)gd->init->kind : -1);
            if (gd->init && gd->init->kind == ExprKind::FuncAddr) {
                storeFnAt(gd->init.get(), 0);
            }
            for (size_t i = 0; i < gd->fieldInits.size(); ++i) {
                if (!gd->fieldInits[i] || gd->fieldInits[i]->kind != ExprKind::FuncAddr) continue;
                storeFnAt(gd->fieldInits[i].get(), static_cast<int>(i) * 8);
            }
        }
    }
    em_.comment("初始化 ECS world");
        ins(OP_NEW_ARRAY, std::to_string(sema_->worldBytes) + " 0", "world heap");
        insT(OP_LOAD, kRegLoad(VmNum::U64), "R13, 0, 0", "worldPtr -> R13");
        // VM 的 NEW_ARRAY 不保证清零：把整个 world 堆零初始化
        // （count/cap/bitset 必须为 0；数据区一并清零无害）
        if (sema_->worldBytes > 0) {
            std::string wzTop = newLabel("wz_top");
            std::string wzBody = newLabel("wz_body");
            std::string wzEnd = newLabel("wz_end");
            // i 存 R2（branch/压栈会覆盖 R0/R1 与低地址栈槽）
            insT(OP_MOVI, kRegMovi(VmNum::U32), "R2, 0", "zero loop i = 0");
            label(wzTop);
            // i < worldBytes ?
            pushReg(2, 4);
            pushConst(4, static_cast<uint64_t>(sema_->worldBytes));
            insCmp(CMP_LT, TD_U32);
            branchOnFlag(wzBody, wzEnd);
            label(wzBody);
            // *(u8*)(world + i) = 0
            pushReg(13, 8);
            pushReg(2, 8);
            insT(OP_ADD, TD_PTR);
            popReg(1, 8);
            storeSlot(1, 8, tempOffset(inst, 1));
            insT(OP_MOVI, kRegMovi(VmNum::U8), "R3, 0");
            storePtr(3, 1, tempOffset(inst, 1));
            // i++
            pushReg(2, 4);
            pushConst(4, 1);
            insT(OP_ADD, TD_U32);
            popReg(2, 4);
            jumpTo(wzTop);
            label(wzEnd);
        }
    }
    // v3：CALL 把被调函数的帧基址设在「调用者 CALL 时的 sp」上，所以入口 sp = 帧基址 X。
    // 一帧要盖住 [ret 区][参数][本地]，总长 = retBytes + paramBytes + localBytes。
    if (!inst->isMain) {
        ins(OP_STACK_ALLOC, std::to_string(inst->retBytes + inst->paramBytes + inst->localBytes),
            "frame: ret+params+locals");
    }
        // 闭包体：env 指针在当前线程槽（Thread+200），取出后逐个装入捕获局部
    if (inst->fn && !inst->fn->closureCaps.empty()) {
        const int envSlot = tempOffset(inst, 5);
        pushReg(10, 8);
        pushConst(8, 200);
        insT(OP_ADD, TD_PTR);
        popReg(1, 8);
        storeSlot(1, 8, envSlot);          // envSlot 里放的是 &Thread.closureEnv
        for (auto& c : inst->fn->closureCaps) {
            VarSlot* lv = nullptr;
            for (auto& [sid, sl] : inst->slots)
                if (sl.name == "__cap_" + c.outerName) { lv = &sl; break; }
            if (!lv) continue;
            loadPtr(1, 8, envSlot);        // R1 = env
            pushReg(1, 8);
            pushConst(8, static_cast<uint64_t>(c.off));
            insT(OP_ADD, TD_PTR);
            popReg(1, 8);
            const int ptrSlot = tempOffset(inst, 4);
            storeSlot(1, 8, ptrSlot);
            loadPtr(0, c.width, ptrSlot);
            storeSlot(0, c.width, lv->offset);
        }
    }
}

void CodeGen::emitReturn(FuncInstance* inst) {
    // 返回值已在栈上（若非 void）
    if (inst->retBytes > 0) {
        if (inst->retType->isStruct()) {
            // 值 = 地址（8B）
            popReg(0, 8);
            storeSlot(0, 8, 0);
        } else if (inst->retType->kind == TypeKind::Exist) {
            // 盒 [data][vt]：vt 在上
            popReg(1, 8);
            storeSlot(1, 8, 8);
            popReg(0, 8);
            storeSlot(0, 8, 0);
        } else {
            int w = typeWidth(inst->retType);
            if (w <= 0) w = 8;
            popReg(0, w);
            storeSlot(0, w, 0);
        }
    }
    if (!inst->isMain) {
        ins(OP_RET, "", "return（帧栈还原 sp/scope）");
    } else {
        ins(OP_HALT, "", "program end");
    }
}

// ==================== 语句 ====================
void CodeGen::emitStmts(std::vector<StmtPtr>& body, FuncInstance* inst) {
    for (auto& s : body) emitStmt(s.get(), inst);
}

void CodeGen::emitStmt(Stmt* s, FuncInstance* inst) {
    if (!s) return;
    em_.beginStmt();
    em_.setLoc(s->loc);
    if (opts_.debugInfo && curFuncIdx_ >= 0 && static_cast<size_t>(curFuncIdx_) < localDeclPc_.size()) {
        int vid = -1;
        if (s->kind == StmtKind::VarDecl && s->varDecl) vid = s->varDecl->varId;
        else if (s->kind == StmtKind::For && s->forVar) vid = s->forVar->varId;
        if (vid >= 0 && !localDeclPc_[static_cast<size_t>(curFuncIdx_)].count(vid))
            localDeclPc_[static_cast<size_t>(curFuncIdx_)][vid] = em_.pc;
    }
    switch (s->kind) {
        case StmtKind::Block:
            emitStmts(s->body, inst);
            break;
        case StmtKind::Empty:
            break;
        case StmtKind::ExprStmt: {
            if (!s->expr) break;
            emitExpr(s->expr.get(), inst);
            // 丢弃结果值：如果上一条就是「压入该值」，直接把那两条都省掉
            Type* t = s->expr->type;
            if (t) {
                int w = t->isStruct() ? 8 : (t->kind == TypeKind::Exist ? 16 : typeWidth(t));
                if (w > 0 && !em_.dropLastPush(w)) {
                    ins(OP_STACK_MOVE, std::to_string(w), "drop expr value");
                    em_.popD(w);
                }
            }
            break;
        }
        case StmtKind::VarDecl: {
            VarDeclStmt* vd = s->varDecl.get();
            if (vd->isStatic) break;   // 静态局部：初始化在 main 序言，无运行期代码
            VarSlot* vs = nullptr;
            for (auto& [id, slot] : inst->slots) {
                if (slot.name == vd->name) { vs = &slot; break; }
            }
            if (!vs) break;
            int off = vs->offset;
            Type* t = vd->type;
            if (!vd->fieldInits.empty() && vd->arraySize > 0) {
                // 数组初始化列表：逐元素写入，其余清零
                Type* elem = (t->kind == TypeKind::Ptr) ? t->pointee : t;
                int ew = typeWidth(elem);
                if (ew <= 0) ew = 8;
                for (int i = 0; i < vd->arraySize; ++i) {
                    if (static_cast<size_t>(i) < vd->fieldInits.size()) {
                        emitExpr(vd->fieldInits[static_cast<size_t>(i)].get(), inst);
                        coerceOnStack(vd->fieldInits[static_cast<size_t>(i)]->type, elem, inst);
                        popReg(0, ew);
                        storeSlot(0, ew, off + i * ew);
                    } else {
                        pushConst(ew, 0);
                        popReg(0, ew);
                        storeSlot(0, ew, off + i * ew);
                    }
                }
            } else if (!vd->fieldInits.empty()) {
                Decl* sd = sema_->structs[t->name];
                bool tooMany = false;
                auto plan = sema_->structInitPlan(sd, vd->fieldInits.size(), tooMany);
                for (size_t i = 0; i < vd->fieldInits.size() && i < plan.size(); ++i) {
                    emitExpr(vd->fieldInits[i].get(), inst);
                    coerceOnStack(vd->fieldInits[i]->type, plan[i].type, inst);
                    int ew = plan[i].width > 0 ? plan[i].width : (typeWidth(plan[i].type) > 0 ? typeWidth(plan[i].type) : 8);
                    if (ew > 8) ew = 8;
                    popReg(0, ew);
                    storeSlot(0, ew, off + plan[i].offset);
                }
            } else if (vd->init) {
                emitExpr(vd->init.get(), inst);
                coerceOnStack(vd->init->type, t, inst);
                if (t->isStruct()) {
                    // 结构体拷贝：init 值为地址 → MEMCPY
                    popReg(1, 8);                       // src 地址
                    ins(OP_LEA, "0, " + std::to_string(off), "&dst");
                    popReg(0, 8);
                    storeSlot(0, 8, tempOffset(inst, 0));
                    storeSlot(1, 8, tempOffset(inst, 1));
                    ins(OP_MEMCPY, "1 " + std::to_string(tempOffset(inst, 0)) +
                                   " 1 " + std::to_string(tempOffset(inst, 1)) +
                                   " " + std::to_string(sema_->sizeOf(t)));
                } else if (t->kind == TypeKind::Exist) {
                    popReg(1, 8);  // vt
                    storeSlot(1, 8, off + 8);
                    popReg(0, 8);  // data
                    storeSlot(0, 8, off);
                } else {
                    int w = typeWidth(t);
                    if (w <= 0) w = 8;
                    popReg(0, w);
                    storeSlot(0, w, off);
                }
            }
            break;
        }
        case StmtKind::If: {
            std::string lThen = newLabel("then");
            std::string lElse = newLabel("else");
            std::string lEnd = newLabel("endif");
            emitBoolFlag(s->cond.get(), inst);
            if (!s->body.empty()) {
                branchOnFlag(lThen, lElse);
                label(lThen);
                if (s->single) emitStmt(s->single.get(), inst);
                jumpTo(lEnd);
                label(lElse);
                for (auto& b : s->body) emitStmt(b.get(), inst);
            } else {
                branchOnFlag(lThen, lEnd);
                label(lThen);
                if (s->single) emitStmt(s->single.get(), inst);
            }
            label(lEnd);
            break;
        }
        case StmtKind::Try: {
            // TRY_BEGIN 压处理器；正常走完 TRY_END 后跳过 catch；出错时 VM 展开到 lCatch
            std::string lCatch = newLabel("catch");
            std::string lEnd = newLabel("tryend");
            em_.ins(jadeight::OP_TRY_BEGIN, lCatch, "try");
            ++tryDepth_;
            if (s->single) emitStmt(s->single.get(), inst);
            --tryDepth_;
            em_.ins(jadeight::OP_TRY_END, "", "try 正常结束");
            jumpTo(lEnd);
            label(lCatch);
            if (s->catchBody) emitStmt(s->catchBody.get(), inst);
            label(lEnd);
            break;
        }
        case StmtKind::While: {
            std::string lTop = newLabel("while");
            std::string lBody = newLabel("wbody");
            std::string lEnd = newLabel("wend");
            loopStack_.emplace_back(lEnd, lTop);
            label(lTop);
            emitBoolFlag(s->cond.get(), inst);
            branchOnFlag(lBody, lEnd);
            label(lBody);
            if (s->single) emitStmt(s->single.get(), inst);
            jumpTo(lTop);
            label(lEnd);
            loopStack_.pop_back();
            break;
        }
        case StmtKind::DoWhile: {
            std::string lTop = newLabel("do");
            std::string lEnd = newLabel("dend");
            loopStack_.emplace_back(lEnd, lTop);
            label(lTop);
            if (s->single) emitStmt(s->single.get(), inst);
            emitBoolFlag(s->cond.get(), inst);
            branchOnFlag(lTop, lEnd);
            label(lEnd);
            loopStack_.pop_back();
            break;
        }
        case StmtKind::For: {
            if (s->forVar) {
                // 把 forVar 当作变量声明处理
                VarDeclStmt* vd = s->forVar.get();
                if (vd->init) {
                    emitExpr(vd->init.get(), inst);
                    coerceOnStack(vd->init->type, vd->type, inst);
                    VarSlot* vs = nullptr;
                    for (auto& [id, slot] : inst->slots) if (slot.name == vd->name) { vs = &slot; break; }
                    if (vs) {
                        int w = typeWidth(vd->type);
                        if (w <= 0) w = 8;
                        popReg(0, w);
                        storeSlot(0, w, vs->offset);
                    }
                }
            } else if (s->init) {
                emitExpr(s->init.get(), inst);
                int w = typeWidth(s->init->type);
                if (w > 0) { ins(OP_STACK_MOVE, std::to_string(w)); em_.popD(w); }
            }
            std::string lTop = newLabel("for");
            std::string lBody = newLabel("fbody");
            std::string lCont = newLabel("fcont");
            std::string lEnd = newLabel("fend");
            loopStack_.emplace_back(lEnd, lCont);
            label(lTop);
            if (s->cond) {
                emitBoolFlag(s->cond.get(), inst);
                branchOnFlag(lBody, lEnd);
            }
            label(lBody);
            if (s->single) emitStmt(s->single.get(), inst);
            label(lCont);
            if (s->step) {
                emitExpr(s->step.get(), inst);
                int w = typeWidth(s->step->type);
                if (w > 0) { ins(OP_STACK_MOVE, std::to_string(w)); em_.popD(w); }
            }
            jumpTo(lTop);
            label(lEnd);
            loopStack_.pop_back();
            break;
        }
        case StmtKind::Switch: {
            Type* ct = s->cond->type;
            int w = typeWidth(ct);
            if (w <= 0) w = 4;
            const std::string lEnd = newLabel("swend");
            const std::string lDef = s->defaultBody ? newLabel("swdef") : lEnd;
            emitExpr(s->cond.get(), inst);
            popReg(0, w);
            const int base = tempOffset(inst, 0);
            storeSlot(0, w, base);
            std::vector<std::string> labels;
            for (size_t i = 0; i < s->cases.size(); ++i) labels.push_back(newLabel("case"));
            for (size_t i = 0; i < s->cases.size(); ++i) {
                const std::string lNext = newLabel("chk");
                loadSlot(0, w, base);
                pushReg(0, w);
                pushConst(w, s->cases[i].value);
                insCmp(CMP_EQ, opCmpEQ(vmNum(ct)));
                branchOnFlag(labels[i], lNext);
                label(lNext);
            }
            jumpTo(lDef);
            const std::string contT = loopStack_.empty() ? lEnd : loopStack_.back().second;
            loopStack_.emplace_back(lEnd, contT);
            for (size_t i = 0; i < s->cases.size(); ++i) {
                label(labels[i]);
                emitStmt(s->cases[i].body.get(), inst);
            }
            if (s->defaultBody) {
                label(lDef);
                emitStmt(s->defaultBody.get(), inst);
            }
            // defaultBody 也必须在 loopStack_ 弹出之前生成，否则 switch default 里的
            // break 会跳穿到外层 while/for 的出口（TX_eval 只能读首个 token 即因此）。
            loopStack_.pop_back();
            label(lEnd);
            break;
        }
        case StmtKind::Label: {
            auto it = gotoLabels_.find(s->jumpLabel);
            if (it == gotoLabels_.end()) { Diag::error(s->loc, "unknown label '" + s->jumpLabel + "'"); break; }
            if (!definedLabels_.insert(s->jumpLabel).second) {
                Diag::error(s->loc, "duplicate label '" + s->jumpLabel + "'");
                break;
            }
            label(it->second);
            break;
        }
        case StmtKind::Goto: {
            auto it = gotoLabels_.find(s->jumpLabel);
            if (it == gotoLabels_.end()) { Diag::error(s->loc, "unknown label '" + s->jumpLabel + "'"); break; }
            jumpTo(it->second);
            break;
        }
        case StmtKind::Break: {
            if (!loopStack_.empty()) jumpTo(loopStack_.back().first);
            break;
        }
        case StmtKind::Continue: {
            if (!loopStack_.empty()) jumpTo(loopStack_.back().second);
            break;
        }
        case StmtKind::Return: {
            if (s->expr) {
                emitExpr(s->expr.get(), inst);
                // 按函数返回类型 coercion：否则字面量（如 return 0 的 u32）宽度与
                // emitReturn 的弹出宽度不符，栈不平衡会把返回地址弹错、打断调用方
                coerceOnStack(s->expr->type, inst->retType, inst);
            }
            emitReturn(inst);
            break;
        }
        default: break;
    }
}

// ==================== 表达式 ====================
// 占位：完整实现在 codegen2.cpp（见文件尾部的 include）
#include "codegen2.inc"

} // namespace j8

// ==================== 调试信息（-g） ====================
namespace j8 {
namespace {
static std::string jsonEsc(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    o += buf;
                } else o.push_back(static_cast<char>(c));
        }
    }
    return o;
}

// v2 调试信息：槽的聚合/数组元数据（isArray/arrayDim2/isStruct/elemType/count）
static std::string dbgVarMetaJson(const VarSlot* v, Sema* sema) {
    std::ostringstream m;
    m << ", \"isArray\": " << (v->isArray ? "true" : "false")
      << ", \"arrayDim2\": " << v->arrayDim2
      << ", \"isStruct\": " << ((v->type && v->type->isStruct()) ? "true" : "false");
    // 元素类型：数组槽 type 为 T*，元素取 pointee；非数组取 type 自身
    Type* et = v->type;
    if (et && et->kind == TypeKind::Ptr && et->pointee && v->isArray) et = et->pointee;
    m << ", \"elemType\": \"" << jsonEsc(et ? et->str() : "void") << "\"";
    int cnt = 0;
    if (v->isArray) {
        const int ew = et ? sema->sizeOf(et) : 0;
        if (ew > 0) cnt = v->width / ew;
    }
    m << ", \"count\": " << cnt;
    return m.str();
}
} // namespace

std::string CodeGen::debugInfoJson(const std::string& modulePath) const {
    std::ostringstream o;
    o << "{\n";
    o << "  \"version\": 2,\n";
    o << "  \"module\": \"" << jsonEsc(modulePath) << "\",\n";
    o << "  \"sources\": [";
    for (size_t i = 0; i < Diag::sourceFiles.size(); ++i) {
        if (i) o << ", ";
        o << "\"" << jsonEsc(Diag::sourceFiles[i]) << "\"";
    }
    o << "],\n";
    o << "  \"entryFunc\": " << entryFuncIndex << ",\n";

    // functions
    o << "  \"functions\": [\n";
    for (size_t i = 0; i < sema_->instances.size(); ++i) {
        FuncInstance* fi = sema_->instances[i];
        if (!fi) continue;
        const int pcStart = (i < moduleFuncs.size()) ? static_cast<int>(moduleFuncs[i].offset) : 0;
        const int pcEnd = (i < moduleFuncs.size()) ? static_cast<int>(moduleFuncs[i].offset + moduleFuncs[i].size) : 0;
        int fileId = fi->fn ? fi->fn->loc.fileId : -1;
        int line = fi->fn ? fi->fn->loc.line : 0;
        int endLine = line;
        if (i < dbgLines_.size()) for (const auto& r : dbgLines_[i]) if (r.line > endLine) endLine = r.line;
        // 友好函数名：impl 方法 <Proto>.<Type>.<method>；泛型实例保留 key 的 <...> 后缀
        std::string dispName;
        std::string fnKind = "function";
        if (fi->fn) {
            if (fi->fn->kind == DeclKind::Impl) {
                fnKind = "impl";
                // key = impl_<Proto>_<Type>_<method>
                std::string k = fi->key;
                if (k.compare(0, 5, "impl_") == 0) k = k.substr(5);
                const std::string prefix = fi->fn->protoName + "_" + fi->fn->typeName + "_";
                if (k.compare(0, prefix.size(), prefix) == 0) {
                    dispName = fi->fn->protoName + "." + fi->fn->typeName + "." + k.substr(prefix.size());
                } else {
                    dispName = k;
                }
            } else if (fi->fn->kind == DeclKind::System) {
                fnKind = "system";
            }
        }
        if (dispName.empty()) {
            if (fi->fn && !fi->fn->name.empty()) dispName = fi->fn->name;
            else dispName = fi->key;
            // 泛型实例：key 形如 name<T,U>，name 取 key 前缀保留后缀
            if (fi->fn && !fi->fn->name.empty() && fi->key != fi->fn->name) {
                const std::string pfx = fi->fn->name + "<";
                if (fi->key.compare(0, pfx.size(), pfx) == 0) dispName = fi->key;
            }
        }
        o << "    {\"index\": " << i
          << ", \"name\": \"" << jsonEsc(dispName) << "\""
          << ", \"kind\": \"" << fnKind << "\""
          << ", \"key\": \"" << jsonEsc(fi->key) << "\""
          << ", \"file\": " << fileId << ", \"line\": " << line << ", \"endLine\": " << endLine
          << ", \"pcStart\": " << pcStart << ", \"pcEnd\": " << pcEnd
          << ", \"retBytes\": " << fi->retBytes
          << ", \"paramBytes\": " << fi->paramBytes
          << ", \"localBytes\": " << fi->localBytes
          << ", \"params\": [";
        {
            std::vector<const VarSlot*> ps;
            for (auto& [id, vs] : fi->slots) if (vs.isParam) ps.push_back(&vs);
            std::sort(ps.begin(), ps.end(), [](const VarSlot* a, const VarSlot* b) { return a->offset < b->offset; });
            bool first = true;
            for (const VarSlot* vs : ps) {
                if (!first) o << ", ";
                first = false;
                o << "{\"name\": \"" << jsonEsc(vs->name) << "\", \"type\": \""
                  << jsonEsc(vs->type ? vs->type->str() : "void") << "\", \"offset\": " << vs->offset
                  << ", \"width\": " << vs->width << dbgVarMetaJson(vs, sema_) << "}";
            }
        }
        o << "], \"locals\": [";
        {
            std::vector<std::pair<int, const VarSlot*>> ls;
            for (auto& [id, vs] : fi->slots)
                if (!vs.isParam && !vs.isStatic) ls.emplace_back(id, &vs);
            std::sort(ls.begin(), ls.end(), [](auto& a, auto& b) { return a.first < b.first; });
            bool first = true;
            for (auto& [id, vs] : ls) {
                if (!first) o << ", ";
                first = false;
                int declPc = pcStart;
                if (i < localDeclPc_.size()) {
                    auto it = localDeclPc_[i].find(id);
                    if (it != localDeclPc_[i].end()) declPc = pcStart + it->second;
                }
                o << "{\"name\": \"" << jsonEsc(vs->name) << "\", \"type\": \""
                  << jsonEsc(vs->type ? vs->type->str() : "void") << "\", \"offset\": " << vs->offset
                  << ", \"width\": " << vs->width << dbgVarMetaJson(vs, sema_)
                  << ", \"scope\": " << vs->scopeId
                  << ", \"declPc\": " << declPc << ", \"static\": false}";
            }
        }
        o << "], \"staticLocals\": [";
        {
            bool first = true;
            for (auto& [id, vs] : fi->slots) {
                if (!vs.isStatic) continue;
                const std::string key = fi->key + "::" + vs.name;
                auto it = staticOff_.find(key);
                if (it == staticOff_.end()) continue;
                if (!first) o << ", ";
                first = false;
                o << "{\"name\": \"" << jsonEsc(vs.name) << "\", \"type\": \""
                  << jsonEsc(vs.type ? vs.type->str() : "void") << "\", \"width\": " << vs.width
                  << ", \"staticOffset\": " << it->second << dbgVarMetaJson(&vs, sema_) << "}";
            }
        }
        o << "]}";
        if (i + 1 < sema_->instances.size()) o << ",";
        o << "\n";
    }
    o << "  ],\n";

    // lines（模块绝对 pc，按 pc 升序）
    std::vector<std::pair<int, DbgLineRec>> all;
    for (size_t i = 0; i < dbgLines_.size(); ++i) {
        const int base = (i < moduleFuncs.size()) ? static_cast<int>(moduleFuncs[i].offset) : 0;
        for (const auto& r : dbgLines_[i]) all.emplace_back(base + r.relPc, r);
    }
    std::sort(all.begin(), all.end(), [](auto& a, auto& b) { return a.first < b.first; });
    o << "  \"lines\": [\n";
    for (size_t i = 0; i < all.size(); ++i) {
        const DbgLineRec& r = all[i].second;
        o << "    {\"pc\": " << all[i].first << ", \"file\": " << r.file
          << ", \"line\": " << r.line << ", \"col\": " << r.col << "}";
        if (i + 1 < all.size()) o << ",";
        o << "\n";
    }
    o << "  ],\n";

    // globals
    o << "  \"globals\": [";
    {
        bool first = true;
        std::vector<std::pair<std::string, const VarSlot*>> gs;
        for (auto& [n, vs] : sema_->globals) gs.emplace_back(n, &vs);
        std::sort(gs.begin(), gs.end(), [](auto& a, auto& b) {
            auto oa = 0, ob = 0;
            (void)oa; (void)ob;
            return a.first < b.first;
        });
        for (auto& [n, vs] : gs) {
            auto it = staticOff_.find("G::" + n);
            if (it == staticOff_.end()) continue;
            if (!first) o << ", ";
            first = false;
            o << "{\"name\": \"" << jsonEsc(n) << "\", \"type\": \""
              << jsonEsc(vs->type ? vs->type->str() : "void") << "\", \"offset\": " << it->second
              << ", \"width\": " << vs->width << dbgVarMetaJson(vs, sema_) << "}";
        }
    }
    o << "],\n";

    // types：struct / union / component 布局（v2）
    o << "  \"types\": [\n";
    {
        // 按名字排序保证输出稳定
        std::vector<std::pair<std::string, Decl*>> ts;
        for (auto& [n, d] : sema_->structs) if (d) ts.emplace_back(n, d);
        std::sort(ts.begin(), ts.end(), [](auto& a, auto& b) { return a.first < b.first; });
        bool first = true;
        for (auto& [n, d] : ts) {
            std::string kind = "struct";
            if (d->kind == DeclKind::Component) kind = "component";
            else if (d->isUnion) kind = "union";
            if (!first) o << ",\n";
            first = false;
            o << "    {\"name\": \"" << jsonEsc(d->name) << "\", \"kind\": \"" << kind
              << "\", \"size\": " << d->structSize << ", \"fields\": [";
            bool ffirst = true;
            for (auto& f : d->fields) {
                Type* ft = f.type ? f.type : sema_->resolveType(f.typeName);
                const int fw = f.type ? sema_->sizeOf(f.type) : sema_->sizeOf(ft);
                if (!ffirst) o << ", ";
                ffirst = false;
                o << "{\"name\": \"" << jsonEsc(f.name) << "\", \"type\": \""
                  << jsonEsc(ft ? ft->str() : "void") << "\", \"offset\": " << f.offset
                  << ", \"width\": " << fw << ", \"arraySize\": " << f.arraySize
                  << ", \"bitWidth\": " << f.bitWidth << "}";
            }
            o << "]}";
        }
    }
    o << "\n  ],\n";

    // enums：解析期收集的枚举常量组（v2）
    o << "  \"enums\": [";
    {
        bool first = true;
        if (sema_->program()) {
            for (const auto& e : sema_->program()->enums) {
                if (!first) o << ", ";
                first = false;
                o << "{\"name\": \"" << jsonEsc(e.name) << "\", \"values\": [";
                bool vfirst = true;
                for (const auto& [vn, vv] : e.values) {
                    if (!vfirst) o << ", ";
                    vfirst = false;
                    o << "{\"name\": \"" << jsonEsc(vn) << "\", \"value\": " << vv << "}";
                }
                o << "]}";
            }
        }
    }
    o << "]\n";
    o << "}\n";
    return o.str();
}
} // namespace j8
