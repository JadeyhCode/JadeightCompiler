// aot.cpp — v3 字节码 → LLVM IR（提前编译）
//
// 翻译模型（与解释器逐条对应）：
//   · 每个字节码函数 → 一个原生函数 `void @j8f<idx>(ptr %in, ptr %out)`；
//     %in 指向调用者帧里的 [retSize+argSize) 区域，%out 是返回值落点。
//   · 函数自己 alloca 一块 [maxSp x i8] 的帧（align 1），入口把 %in 的
//     ret+参数 拷进来；RET 时把 ret 区拷回 %out。
//   · R0..R15 是 16 个 i64 alloca；LOAD/STORE/PUSH/POP 用字节偏移访问帧，
//     一律 align 1（与 VM 的逐字节读写等价，且允许非对齐偏移）。
//   · sp 是编译期常量：按 CFG 做数据流分析算出每条指令处的栈高度，
//     分支汇合处不一致就报错（生成的代码里它们是平衡的）。
//   · 代码段作为全局常量 @j8_code 嵌进产物，GET_ADDRS 取的是它的地址，
//     字符串字面量/数据段因此照常可用。
#include "aot.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace j8 {
namespace {

using namespace jadeight;

constexpr long kSlack = 32;  // 帧尾部余量，防止极端路径超出静态分析

struct State {
    long sp = 0;
    std::vector<long> scopes;
    bool operator==(const State& o) const { return sp == o.sp && scopes == o.scopes; }
};

const char* irTy(uint8_t td) {
    if (tdFloat(td)) return tdBytes(td) == 4 ? "float" : "double";
    switch (tdBytes(td)) {
        case 1: return "i8";
        case 2: return "i16";
        case 4: return "i32";
        default: return "i64";
    }
}

std::string hexEscape(const std::vector<uint8_t>& b) {
    std::string s;
    s.reserve(b.size() * 4);
    for (uint8_t c : b) {
        if (c >= 32 && c < 127 && c != '"' && c != '\\') {
            s.push_back(static_cast<char>(c));
        } else {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\%02X", c);
            s += buf;
        }
    }
    return s;
}

class Emitter {
public:
    Emitter(const ModuleImage& img, const std::vector<std::string>& ext, const std::string& triple,
            const std::vector<std::vector<AotArrayInfo>>* arrays,
            const std::vector<std::pair<std::string, std::pair<std::string, std::vector<std::string>>>>* extSigs,
            int threads)
        : img_(img), ext_(ext), triple_(triple), arrays_(arrays), extSigs_(extSigs), threads_(threads) {}

    bool run(std::string& out, std::string& err) {
        if (getenv("J8_AOT_DUMP")) {
            std::fprintf(stderr, "[aot] code %zu 字节, funcs=%zu, entry=%u\n", img_.code.size(), img_.funcs.size(), img_.entryFunc);
            for (size_t i = 0; i < 6 && i < img_.funcs.size(); ++i)
                std::fprintf(stderr, "[aot] fn%zu off=%u size=%u arg=%u ret=%u\n", i, img_.funcs[i].offset, img_.funcs[i].size, img_.funcs[i].argSize, img_.funcs[i].retSize);
            std::fprintf(stderr, "[aot] bytes[0..40]:");
            for (size_t i = 0; i < 40 && i < img_.code.size(); ++i) std::fprintf(stderr, " %02x", img_.code[i]);
            std::fprintf(stderr, "\n");
        }
        if (img_.funcs.empty()) { err = "模块没有函数"; return false; }
        for (auto& ff : img_.funcs) {
            for (uint32_t at = ff.offset; at < ff.offset + ff.size;) {
                const uint8_t* q = img_.code.data() + at;
                const uint32_t ln = instrLen(q);
                if (q[0] == OP_TRY_BEGIN) hasTry_ = true;
                if (ln == 0) break;
                at += ln;
            }
        }
        if (img_.entryFunc >= img_.funcs.size()) { err = "entryFunc 越界"; return false; }
        planRegAbi();
        planLiveIn();
        emitHeader();
        for (size_t i = 0; i < img_.funcs.size(); ++i) {
            if (!emitFunction(static_cast<uint16_t>(i))) { err = err_; return false; }
            if (!err_.empty()) { err = err_; return false; }
        }
        emitMain();
        out = ir_.str();
        return true;
    }

    static bool regAbiEnabled() { return !std::getenv("J8C_AOT_NO_REGABI"); }   // 标量函数寄存器 ABI（默认开）

    // 从 at 起向前扫（到基本块结束/标签），返回「在下次写之前会被读」的寄存器集合
    std::set<int> liveRegsAfter(uint32_t at) {
        std::set<int> need, written;
        for (uint32_t cur = at; cur < img_.code.size();) {
            if (targets_.count(cur)) break;   // 进入新块：保守停止
            const uint8_t* q = img_.code.data() + cur;
            const uint32_t len = instrLen(q);
            auto rd = [&](int r) { if (r >= 0 && r < 16 && !written.count(r)) need.insert(r); };
            auto wr = [&](int r) { if (r >= 0 && r < 16) written.insert(r); };
            switch (q[0]) {
                case OP_MOV: rd(q[2] & 0x0F); wr(q[1] & 0x0F); break;
                case OP_MOVI: case OP_LOAD: case OP_POP_REG: wr(q[2] & 0x0F); break;
                case OP_STORE: case OP_PUSH_REG: rd(q[2] & 0x0F); break;
                case OP_JMP: case OP_BRANCH: case OP_RET: case OP_HALT: return need;
                default: break;
            }
            cur += len;
        }
        return need;
    }

    // 每个函数「读之前未被写过」的寄存器集合（被调函数真正需要的线程级寄存器）
    void planLiveIn() {
        liveIn_.clear();
        for (size_t fi = 0; fi < img_.funcs.size(); ++fi) {
            const ModuleFunc& f = img_.funcs[fi];
            std::set<int> written, in;
            for (uint32_t at = f.offset; at < f.offset + f.size;) {
                const uint8_t* q = img_.code.data() + at;
                const uint32_t len = instrLen(q);
                auto rd = [&](int r) { if (r >= 0 && r < 16 && !written.count(r)) in.insert(r); };
                auto wr = [&](int r) { if (r >= 0 && r < 16) written.insert(r); };
                switch (q[0]) {
                    case OP_MOV: rd(q[2] & 0x0F); wr(q[1] & 0x0F); break;
                    case OP_MOVI: case OP_LOAD: case OP_POP_REG: wr(q[2] & 0x0F); break;
                    case OP_STORE: case OP_PUSH_REG: rd(q[2] & 0x0F); break;
                    default: break;
                }
                at += len;
            }
            liveIn_[static_cast<int>(fi)] = std::move(in);
        }
    }

    // 标量签名：ret/arg ≤ 8 字节、参数/返回区不被取地址 → 可以走寄存器 ABI
    void planRegAbi() {
        regAbi_.clear();
        // 被 FUNC_ADDR 取址的函数必须用帧 ABI（间接调用按 @j8fN 派发）
        for (auto& ff : img_.funcs) {
            for (uint32_t at = ff.offset; at < ff.offset + ff.size;) {
                const uint8_t* q = img_.code.data() + at;
                const uint32_t len = instrLen(q);
                if (q[0] == OP_FUNC_ADDR) addrTaken_.insert(static_cast<int>(rdLE16(q + 1)));
                if (len == 0) break;
                at += len;
            }
        }
        if (std::getenv("J8C_AOT_DBG_ADDR")) {
            std::fprintf(stderr, "[aot] addrTaken:");
            for (int i : addrTaken_) std::fprintf(stderr, " %d", i);
            std::fprintf(stderr, "\n");
        }
        for (size_t fi = 0; fi < img_.funcs.size(); ++fi) {
            const ModuleFunc& f = img_.funcs[fi];
            if (fi == img_.entryFunc) continue;   // 入口由运行时按帧 ABI 调用
            if (addrTaken_.count(static_cast<int>(fi))) continue;   // 取址函数：帧 ABI
            const long hdr = static_cast<long>(f.argSize) + f.retSize;
            if (f.argSize > 8 || f.retSize > 8 || f.argSize % 4 != 0) continue;
            bool ok = true;
            bool hasCall = false;   // 寄存器 ABI 只对「有调用的函数」有意义（省调用协议）
            for (uint32_t at = f.offset; at < f.offset + f.size;) {
                const uint8_t* q = img_.code.data() + at;
                const uint32_t len = instrLen(q);
                if (q[0] == OP_CALL) hasCall = true;
                if ((q[0] == OP_LOAD || q[0] == OP_STORE) && q[3] == 1 &&
                    static_cast<long>(rdLE32(q + 4)) < hdr) { ok = false; break; }
                if (q[0] == OP_LEA && static_cast<long>(rdLE32(q + 2)) < hdr) { ok = false; break; }
                at += len;
            }
            if (!hasCall) ok = false;
            if (ok) {
                regAbi_.insert(static_cast<int>(fi));
                auto& pw = paramW_[static_cast<int>(fi)];
                for (uint32_t at = f.offset; at < f.offset + f.size;) {
                    const uint8_t* q = img_.code.data() + at;
                    const uint32_t len = instrLen(q);
                    if ((q[0] == OP_LOAD || q[0] == OP_STORE) && q[3] == 0) {
                        const long off = static_cast<long>(rdLE32(q + 4));
                        if (off >= static_cast<long>(f.retSize) && off < hdr) pw[off] = tdBytes(q[1]);
                    }
                    at += len;
                }
            }
        }
        if (std::getenv("J8C_AOT_DBG_REGABI")) {
            std::fprintf(stderr, "[aot] regAbi:");
            for (int i : regAbi_) std::fprintf(stderr, " %d(arg=%u,ret=%u)", i, img_.funcs[i].argSize, img_.funcs[i].retSize);
            std::fprintf(stderr, "\n");
        }
    }

private:
    const ModuleImage& img_;
    const std::vector<std::string>& ext_;
    const std::string& triple_;
    std::ostringstream ir_;
    std::string err_;
    std::ostringstream fn_;
    std::map<uint32_t, uint32_t> offToLen_;   // 函数内偏移 → 指令长度
    std::map<uint32_t, State> state_;         // 函数内偏移 → 入口状态
    std::set<uint32_t> targets_;              // 需要打标签的偏移
    long frameBytes_ = 0;
    bool retFrameAddr_ = false;   // 本函数是否返回帧内地址（结构体返回）→ 帧必须堆分配
    std::map<long, std::string> slotPtr_;    // 帧偏移 → 独立 alloca（可被 LLVM 提升为寄存器）
    std::map<long, int> slotWidth_;          // 槽的访问宽度（字节；混用则为 0）
    std::set<int> usedRegs_;                 // 本函数实际用到的 VM 寄存器（裁剪 CALL/RET 同步）
    std::set<int> regDecls_;                 // 本函数体引用到的寄存器（要发 alloca）
    std::set<int> regAbi_;                   // 标量签名函数：寄存器传参 ABI（i64 @j8rN(i64)）
    std::set<int> addrTaken_;
    bool hasTry_ = false;                    // 模块含 TRY_BEGIN（整数除零需要抛异常）
    int div0N_ = 0;
    int threads_ = 0;                        // AOT SPMD 线程数（0=运行时读 J8_THREADS，默认 1）                // 被 FUNC_ADDR 取址（必须帧 ABI 以便间接派发）
    std::map<int, std::set<int>> liveIn_;    // 函数 → 进入时可能需要读的 VM 寄存器
    bool curRa_ = false;                     // 当前函数是否走寄存器 ABI
    std::map<int, std::map<long, int>> paramW_;   // 函数 → (参数偏移 → 宽度)
    std::set<long> bannedSlots_;
    uint16_t curFn_ = 0;
    const std::vector<std::vector<AotArrayInfo>>* arrays_ = nullptr;  // 每函数的数组区域
    std::map<long, int> arrElemW_;                                    // 区域起始偏移 → 元素宽度
    // extern 签名：名字 → (返回类型, 参数类型)
    const std::vector<std::pair<std::string, std::pair<std::string, std::vector<std::string>>>>* extSigs_ = nullptr;
    std::set<std::string> declaredExt_;
    std::vector<std::pair<long, long>> curArrays_;                            // 当前函数的数组区域
    std::map<long, int> arrayIdx_;                                            // 区域起始偏移 → alloca 下标
    // 指针来源：位置键（"s<off>"=帧槽 / "r<n>"=VM 寄存器）→ (基址指针 SSA, 偏移 i64 SSA)
    std::map<std::string, std::pair<std::string, std::string>> prov_;
    std::map<std::string, int> provArr_;   // 位置 → 数组下标（该处的指针指向数组基址）
    static std::string sloc(long off) { return "s" + std::to_string(off); }
    static std::string rloc(uint8_t r) { return "r" + std::to_string(r & 0x0F); }
    // 块边界：provenance 引用的 SSA 值可能定义在别的块里（非支配）→ 全部作废，回退 load+inttoptr
    void clearProv() { prov_.clear(); provArr_.clear(); }
    void clearRegProv() {
        for (auto it = provArr_.begin(); it != provArr_.end();) {
            if (!it->first.empty() && it->first[0] == 'r') it = provArr_.erase(it); else ++it;
        }
        for (auto it = prov_.begin(); it != prov_.end();) {
            if (!it->first.empty() && it->first[0] == 'r') it = prov_.erase(it); else ++it;
        }
    }

    void fail(const std::string& msg) { if (err_.empty()) err_ = msg; }
    long frameSize() const { return frameBytes_ + kSlack; }

    // ---------------- 基本发射 ----------------
    std::string gep(long off) {
        // 落在数组区域内的静态偏移：用该数组自己的 alloca（解除与标量槽的别名）
        for (auto& [aoff, aw] : curArrays_) {
            if (off >= aoff && off < aoff + aw) {
                fn_ << "  %p" << (gepN_++) << " = getelementptr i8, ptr %arr" << arrayIdx_[aoff]
                    << ", i64 " << (off - aoff) << "\n";
                return "%p" + std::to_string(gepN_ - 1);
            }
        }
        fn_ << "  %p" << (gepN_++) << " = getelementptr i8, ptr %frame, i64 " << off << "\n";
        return "%p" + std::to_string(gepN_ - 1);
    }
    int gepN_ = 0;
    int tmpN_ = 0;
    std::string tmp() { return "%t" + std::to_string(tmpN_++); }

    std::string ld(uint8_t td, long off) {
        const std::string ty = irTy(td);
        auto sp = slotPtr_.find(off);
        const std::string p = (sp != slotPtr_.end()) ? sp->second : gep(off);
        tmpN_++;
        const std::string v = "%v" + std::to_string(tmpN_);
        fn_ << "  " << v << " = load " << ty << ", ptr " << p << ", align 1\n";
        return v;
    }
    void st(uint8_t td, long off, const std::string& v) {
        auto sp = slotPtr_.find(off);
        const std::string p = (sp != slotPtr_.end()) ? sp->second : gep(off);
        fn_ << "  store " << irTy(td) << " " << v << ", ptr " << p << ", align 1\n";
    }
    std::string zextToI64(uint8_t td, const std::string& v) {
        const int w = tdBytes(td);
        if (tdFloat(td)) {
            if (w == 4) {
                const std::string i = tmp(); fn_ << "  " << i << " = bitcast float " << v << " to i32\n";
                const std::string z = tmp(); fn_ << "  " << z << " = zext i32 " << i << " to i64\n";
                return z;
            }
            const std::string i = tmp(); fn_ << "  " << i << " = bitcast double " << v << " to i64\n";
            return i;
        }
        if (w == 8) return v;
        const std::string z = tmp();
        fn_ << "  " << z << " = " << (tdSigned(td) ? "sext" : "zext") << " " << irTy(td) << " " << v
            << " to i64\n";
        return z;
    }
    std::string fromI64(uint8_t td, const std::string& v) {
        const int w = tdBytes(td);
        if (tdFloat(td)) {
            if (w == 4) {
                const std::string t = tmp(); fn_ << "  " << t << " = trunc i64 " << v << " to i32\n";
                const std::string f = tmp(); fn_ << "  " << f << " = bitcast i32 " << t << " to float\n";
                return f;
            }
            return tmpAssign("bitcast i64 " + v + " to double");
        }
        if (w == 8) return v;
        return tmpAssign("trunc i64 " + v + " to " + irTy(td));
    }
    std::string tmpAssign(const std::string& expr) {
        const std::string t = tmp();
        fn_ << "  " << t << " = " << expr << "\n";
        return t;
    }

    // 压栈：在 off 处按 td 存值
    void pushTyped(long absOff, uint8_t td, const std::string& v) {
        prov_.erase(sloc(absOff));
        provArr_.erase(sloc(absOff));
        st(td, absOff, v);
    }
    std::string popTyped(long absOff, uint8_t td) { return ld(td, absOff); }

    std::string reg(uint8_t r) { return "%reg" + std::to_string(r & 0x0F); }

    void emitHeader() {
        ir_ << "; AOT 产物 —— j8c 从 v3 字节码翻译到 LLVM IR，由 llc -O3 生成本地代码\n";
        ir_ << "target triple = \"" << triple_ << "\"\n\n";
        ir_ << "declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)\n";
    ir_ << "declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)\n";
        ir_ << "declare void @j8_print(i32, i64)\n";
        ir_ << "declare ptr @j8_alloc(i64)\n";
        ir_ << "declare void @j8_free(ptr)\n";
        ir_ << "declare void @j8_memcpy(i64, i64, i64)\n";
        ir_ << "declare ptr @j8_dlopen(ptr, i32)\n";
        ir_ << "declare ptr @j8_dlsym(ptr, ptr)\n";
        ir_ << "declare i32 @putchar(i32)\n";
        declaredExt_.insert("putchar");   // 已声明：通用 extern 分支不要重复声明
        ir_ << "declare void @abort()\n";
                ir_ << "declare double @sqrt(double)\n";
        ir_ << "declare double @log(double)\n\n";
        // 码流（数据段/字符串字面量都在里面）
            ir_ << "declare void @j8_keep(ptr)\n";
        ir_ << "@j8_regs = thread_local global [16 x i64] zeroinitializer\n";
        ir_ << "@j8_thread = thread_local global [4096 x i8] zeroinitializer\n";   // Thread 替身：静态区在偏移 192
        ir_ << "@j8_escape = thread_local global i64 0\n";                         // 帧地址逃逸点（阻止 DSE 消除帧内存储）
        ir_ << "declare void @j8_run(i32, ptr)\n";                  // SPMD 启动：N 个线程各跑入口函数
        ir_ << "declare ptr @j8_try_push()\n";
        ir_ << "declare void @j8_try_end()\n";
        ir_ << "declare void @j8_throw(ptr)\n";
        ir_ << "declare i32 @j8_dl_reg(ptr, ptr)\n";
        ir_ << "declare void @j8_dl_call(i32, ptr, ptr)\n";
        ir_ << "declare i32 @_setjmp(ptr)\n";
        ir_ << "@j8_code = private constant [" << img_.code.size() << " x i8] c\""
            << hexEscape(img_.code) << "\"\n\n";
    }

    // ---------------- 控制流 / 状态分析 ----------------
    long stackDelta(uint8_t op, const uint8_t* p, uint8_t& errTd) {
        errTd = 0;
        switch (op) {
            case OP_PUSH_REG: case OP_PUSH_IMM: return tdBytes(p[0]);
            case OP_POP_REG: return -tdBytes(p[0]);
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_REM:
                return -static_cast<long>(tdBytes(p[0]));
            case OP_NEG: case OP_NOT: case OP_SQRT: case OP_LOG: return 0;
            case OP_SHL: case OP_SHR: case OP_AND: case OP_OR: case OP_XOR:
                return -static_cast<long>(tdBytes(p[0]));
            case OP_CMP: return 1 - 2 * static_cast<long>(tdBytes(p[1]));
            case OP_CVT: return static_cast<long>(tdBytes(p[1])) - static_cast<long>(tdBytes(p[0]));
            case OP_COUT: return -static_cast<long>(tdBytes(p[0]));
            case OP_STACK_ALLOC: { uint64_t v = 0; std::memcpy(&v, p, 8); return static_cast<long>(v); }
            case OP_STACK_MOVE: return -static_cast<long>(rdLE32(p));
            case OP_LEA: return 8;
            case OP_GET_ADDRS: return 32;
            case OP_GET_SYSTEM: return 8;
            case OP_ATOMIC_CAS: return -7;   // 弹 u64 expected，压 u8 结果
            case OP_FUNC_ADDR: return 8;
            case OP_BRANCH: return -1;
            default: return 0;
        }
    }

    static uint32_t rdLE32(const uint8_t* p) {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    }
    static uint16_t rdLE16(const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }

    bool analyze(uint16_t fi) {
        const ModuleFunc& f = img_.funcs[fi];
        offToLen_.clear();
        state_.clear();
        targets_.clear();
        frameBytes_ = 0;
        retFrameAddr_ = false;
        // 1) 指令边界
        uint32_t at = f.offset;
        const uint32_t end = f.offset + f.size;
        while (at < end) {
            const uint32_t len = instrLen(img_.code.data() + at);
            if (len == 0 || at + len > end) {
                err_ = "函数 " + std::to_string(fi) + " 偏移 " + std::to_string(at - f.offset) + "：指令越界";
                return false;
            }
            offToLen_[at] = len;
            at += len;
        }
        // 2) 数据流：sp / 作用域栈
        std::vector<uint32_t> work = {f.offset};
        state_[f.offset] = State{0, {}};
        auto pushState = [&](uint32_t off, const State& s) -> bool {
            if (offToLen_.find(off) == offToLen_.end()) return true;  // 落到函数尾：结束
            auto it = state_.find(off);
            if (it == state_.end()) { state_[off] = s; work.push_back(off); return true; }
            // RET/HALT 处只关心 sp：作用域栈在运行期由帧还原，允许深度不同（t39 的 break 路径）
            if (it->second.sp == s.sp && img_.code[off] == OP_RET) return true;
            if (!(it->second == s)) {
                err_ = "函数 " + std::to_string(fi) + " 偏移 " + std::to_string(off - f.offset) +
                       "：控制流汇合处栈高度/作用域不一致（AOT 需要静态栈布局）";
                return false;
            }
            return true;
        };
        while (!work.empty()) {
            const uint32_t off = work.back();
            work.pop_back();
            const uint8_t* p = img_.code.data() + off;
            const uint8_t op = p[0];
            const uint32_t len = offToLen_[off];
            State s = state_[off];
            const uint32_t next = off + len;
            // 栈效果
            uint8_t unused = 0;
            if (op != OP_BRANCH) {
                s.sp += stackDelta(op, p + 1, unused);
            } else {
                s.sp -= 1;
            }
            if (s.sp > frameBytes_) frameBytes_ = s.sp;
            // 控制流
            bool term = false;
            if (op == OP_JMP) {
                const uint32_t t = f.offset + rdLE32(p + 1);
                targets_.insert(t);
                if (!pushState(t, s)) return false;
                term = true;
            } else if (op == OP_BRANCH) {
                const uint32_t t = f.offset + rdLE32(p + 1);
                targets_.insert(t);
                targets_.insert(next);
                if (!pushState(t, s)) return false;
                if (!pushState(next, s)) return false;
                term = true;
            } else if (op == OP_RET || op == OP_HALT || op == OP_TRAP) {
                term = true;
            } else if (op == OP_TRY_BEGIN) {
                const uint32_t t = f.offset + rdLE32(p + 1);
                targets_.insert(t);
                targets_.insert(next);
                if (!pushState(t, s)) return false;     // 展开点：sp/作用域回到 TRY_BEGIN 时
                if (!pushState(next, s)) return false;
                term = true;
            } else if (op == OP_TRY_END) {
                if (!pushState(next, s)) return false;
                term = true;
            } else if (op == OP_THROW) {
                term = true;                            // 目标已由 TRY_BEGIN 登记
            } else if (op == OP_CALL || op == OP_CALL_IND) {
                if (!pushState(next, s)) return false;
                term = true;
            } else if (op == OP_STACK_INIT || op == OP_SCOPE_PUSH) {
                if (op == OP_SCOPE_PUSH) s.scopes.push_back(s.sp);
                if (!pushState(next, s)) return false;
                term = true;
            } else if (op == OP_SCOPE_POP) {
                if (s.scopes.empty()) { err_ = "函数 " + std::to_string(fi) + "：SCOPE_POP 没有对应 SCOPE_PUSH"; return false; }
                s.sp = s.scopes.back();
                s.scopes.pop_back();
                if (s.sp > frameBytes_) frameBytes_ = s.sp;
                if (!pushState(next, s)) return false;
                term = true;
            } else if (op == OP_JMP_IND ||
                       op == OP_JIT_SUBMIT || op == OP_JIT_COMPILE || op == OP_CALL_NATIVE) {
                err_ = "函数 " + std::to_string(fi) + " 偏移 " + std::to_string(off - f.offset) +
                       "：指令 " + std::string(opName(op)) + " 暂不支持 AOT（现场编译/JIT 可用）";
                return false;
            } else {
                if (!pushState(next, s)) return false;
                term = true;
            }
            (void)term;
        }
        return true;
    }

    // 帧槽提升：sb==0、未被取地址、不是指针槽的固定偏移 → 独立 alloca，
    // 交给 LLVM 的 mem2reg/SROA 提升成寄存器（AOT 之前整块 [maxSp x i8] 提不动）
    void planSlots(uint16_t fi) {
        slotPtr_.clear();
        slotWidth_.clear();
        bannedSlots_.clear();
        const ModuleFunc& f = img_.funcs[fi];
        const uint32_t hdr = f.argSize + f.retSize;
        const long fb = frameBytes_;
        auto banRegion = [&](long x) { for (long o = x; o < fb; ++o) bannedSlots_.insert(o); };
        // 1) 取地址 / 指针槽 / MEMCPY / CALL 帧窗口 → 整段禁止提升
        for (uint32_t at = f.offset; at < f.offset + f.size;) {
            const uint8_t* p = img_.code.data() + at;
            const uint32_t len = instrLen(p);
            switch (p[0]) {
                case OP_LEA:
                    if (p[1] == 0) banRegion(rdLE32(p + 2));   // 地址被取走：对象大小未知，整段留在内存
                    break;
                case OP_DL_REG: {
                    // 签名串是运行时从帧里读取的字节数组：签名区必须留在真内存（不能提升成标量 alloca）
                    const long sbase = static_cast<long>(rdLE32(p + 5));
                    banRegion(sbase);
                    break;
                }
                case OP_LOAD: case OP_STORE:
                    if (p[3] == 1) bannedSlots_.insert(static_cast<long>(rdLE32(p + 4)));
                    break;
                case OP_MEMCPY:
                    bannedSlots_.insert(static_cast<long>(uint64_t(rdLE32(p + 2)) | (uint64_t(rdLE32(p + 6)) << 32)));
                    bannedSlots_.insert(static_cast<long>(uint64_t(rdLE32(p + 11)) | (uint64_t(rdLE32(p + 15)) << 32)));
                    banRegion(rdLE32(p + 2));
                    banRegion(rdLE32(p + 11));
                    break;
                case OP_CALL: {   // 帧 ABI 的调用窗口必须是真内存（%in/%out 是 gep(sp)）
                    {
                        const uint8_t* pc = img_.code.data() + at;
                        const uint16_t ci = rdLE16(pc + 1);
                        if (regAbiEnabled() && regAbi_.count(static_cast<int>(ci))) break;   // 寄存器 ABI：窗口可提升
                    }
                    const long sp = static_cast<long>(state_[at].sp);
                    const uint32_t idx = rdLE16(p + 1);
                    const long argB = (idx < img_.funcs.size()) ? static_cast<long>(img_.funcs[idx].argSize) : 64;
                    const long retB = (idx < img_.funcs.size()) ? static_cast<long>(img_.funcs[idx].retSize) : 64;
                    for (long o = sp; o < sp + argB + retB + 8; ++o) bannedSlots_.insert(o);
                    break;
                }
                default: break;
            }
            at += len;
        }
        // 检测「返回帧内地址」：RET 之前 4 条指令内有 LEA，且紧接着 STORE 到偏移 0
        {
            const uint32_t fend = f.offset + f.size;
            uint32_t q2 = f.offset;
            uint32_t prevOff[4] = {0, 0, 0, 0};
            int hist = 0;
            while (q2 < fend) {
                const uint8_t* ip = img_.code.data() + q2;
                const uint8_t op = ip[0];
                if (op == OP_RET && hist > 0) {
                    // 最近的历史里找 LEA 与 STORE 到 0 的组合
                    bool hasLea = false, hasSt0 = false;
                    for (int k = 0; k < hist && k < 4; ++k) {
                        const uint8_t* hp = img_.code.data() + prevOff[k];
                        if (hp[0] == OP_LEA) hasLea = true;
                        if (hp[0] == OP_STORE) {
                            // STORE td, r, off(u32) —— 模式 0 + 偏移 0
                            uint32_t so = 0;
                            std::memcpy(&so, hp + 3, 4);
                            if (so == 0) hasSt0 = true;
                        }
                    }
                    if (hasLea && hasSt0) retFrameAddr_ = true;
                }
                for (int k = 3; k > 0; --k) prevOff[k] = prevOff[k - 1];
                prevOff[0] = q2;
                if (hist < 4) ++hist;
                const uint32_t len2 = offToLen_.count(q2) ? offToLen_[q2] : instrLen(ip);
                q2 += len2;
            }
        }
        // 2) 候选：sb==0 的 LOAD/STORE + 每条指令的表达式栈偏移（sp 是静态的）
        auto add = [&](long off, int w = 0) {
            if (off < static_cast<long>(hdr) || bannedSlots_.count(off)) return;
            auto it = slotWidth_.find(off);
            if (it == slotWidth_.end()) slotWidth_[off] = w;
            else if (it->second != w) it->second = 0;
            slotPtr_[off] = "%slot" + std::to_string(off);
        };
        for (auto& kv : state_) {
            const long off = static_cast<long>(kv.first);
            const uint8_t* q = img_.code.data() + off;
            const uint8_t op = q[0];
            const long sp = static_cast<long>(kv.second.sp);
            auto wOf = [&](int i) { return static_cast<long>(tdBytes(q[i])); };
            // 函数帧的起始偏移（STACK_ALLOC 的字节数）：其下的栈访问来自初始化阶段，
            // 与局部槽共用同一段「数字地址」但在时间上不重叠，留在 %frame 里更安全。
            long localBytes = 0;
            for (auto& kv2 : state_) {
                const uint8_t* q2 = img_.code.data() + kv2.first;
                if (q2[0] == OP_STACK_ALLOC) {
                    localBytes = static_cast<long>(uint64_t(rdLE32(q2 + 1)) | (uint64_t(rdLE32(q2 + 5)) << 32));
                    break;
                }
            }
            if (op == OP_LOAD || op == OP_STORE) {
                const long sb = kv.second.scopes.empty() ? 0 : kv.second.scopes.back();
                if (q[3] == 0 && sb == 0) add(rdLE32(q + 4), tdBytes(q[1]));
                if (q[3] == 0 && sp >= localBytes) { add(sp, 0); }   // 帧分配之后的表达式栈
                continue;
            }
            switch (op) {
                case OP_PUSH_REG: case OP_PUSH_IMM: if (sp >= localBytes) add(sp, wOf(1)); break;
                case OP_POP_REG: if (sp >= localBytes) add(sp - wOf(1), wOf(1)); break;
                case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR:
                case OP_SHL: case OP_SHR: {
                    const long w = wOf(1);
                    if (sp >= localBytes) { add(sp - w, static_cast<int>(w)); add(sp - 2 * w, static_cast<int>(w)); }
                    break;
                }
                case OP_CMP: {
                    const long w = wOf(2);
                    if (sp >= localBytes) { add(sp - w, static_cast<int>(w)); add(sp - 2 * w, 1); }
                    break;
                }
                case OP_NEG: case OP_NOT: case OP_CVT: case OP_COUT:
                    if (sp >= localBytes) add(sp - wOf(1), wOf(1));
                    break;
                case OP_GET_ADDRS: if (sp >= localBytes) { add(sp, 8); add(sp + 8, 8); add(sp + 16, 8); add(sp + 24, 8); } break;
                case OP_GET_SYSTEM: if (sp >= localBytes) add(sp, 8); break;
                case OP_LEA: if (sp >= localBytes) add(sp, 8); break;
                case OP_BRANCH: if (sp >= localBytes) add(sp - 1, 1); break;
                default: break;
            }
        }
        if (std::getenv("J8_AOT_DEBUG_SLOTS")) {
            std::fprintf(stderr, "[slots] fn%u hdr=%u promoted=%zu banned=%zu:", unsigned(fi), hdr,
                         slotPtr_.size(), bannedSlots_.size());
            for (auto& kv : slotPtr_) std::fprintf(stderr, " %ld", kv.first);
            std::fprintf(stderr, " | banned:");
            for (long o : bannedSlots_) std::fprintf(stderr, " %ld", o);
            std::fprintf(stderr, " | state=%zu fbsite=%ld", state_.size(), fb);
            int pushes = 0;
            for (auto& kv : state_) if (img_.code[kv.first] == OP_PUSH_REG) ++pushes;
            std::fprintf(stderr, " pushes=%d\n", pushes);
        }
    }

    // ---------------- 函数发射 ----------------
    bool emitFunction(uint16_t fi) {
        curFn_ = fi;
        if (!analyze(fi)) return false;
        planSlots(fi);
        const ModuleFunc& f = img_.funcs[fi];
        fn_.str("");
        gepN_ = 0;
        tmpN_ = 0;
        // 本函数用到的 VM 寄存器（R9-R13 是运行时寄存器：bcBase/mgr/stack 等，总要同步）
        usedRegs_.clear();
        regDecls_.clear();
        // 函数体引用的寄存器（都发 alloca）；寄存器 ABI 函数只同步运行时寄存器
        const bool raNow = regAbi_.count(static_cast<int>(fi)) && regAbiEnabled() && fi != img_.entryFunc;
        for (uint32_t a2 = f.offset; a2 < f.offset + f.size;) {
            const uint8_t* q = img_.code.data() + a2;
            switch (q[0]) {
                case OP_MOV: regDecls_.insert(q[1] & 0x0F); regDecls_.insert(q[2] & 0x0F); break;
                case OP_MOVI: case OP_LOAD: case OP_STORE: case OP_PUSH_REG: case OP_POP_REG:
                    regDecls_.insert(q[2] & 0x0F); break;
                default: break;
            }
            const auto it2 = offToLen_.find(a2);
            if (it2 == offToLen_.end()) break;
            a2 += it2->second;
        }
        // VM 寄存器是线程级的：函数会跨调用用寄存器传值，所以「引用到的」都要同步
        for (int r : regDecls_) usedRegs_.insert(r);
        (void)raNow;
        regDecls_.insert(usedRegs_.begin(), usedRegs_.end());   // GEP/alloca 要覆盖同步集合
        const long frame = frameSize();
        const ModuleFunc& fh = img_.funcs[fi];
        const bool useRa = regAbi_.count(static_cast<int>(fi)) && regAbiEnabled();
        curRa_ = useRa;
        if (useRa)
            fn_ << "define i64 @j8r" << fi << (fh.argSize > 0 ? "(i64 %a0)" : "()") << " {\n";
        else
            fn_ << "define void @j8f" << fi << "(ptr %in, ptr %out) {\n";
        fn_ << "entry:\n";
        if (retFrameAddr_) {
            // 返回帧内地址（结构体返回）：帧必须堆分配，生命周期覆盖调用方的拷贝
            fn_ << "  %frame = call ptr @j8_alloc(i64 " << frame << ")\n";
        } else {
            fn_ << "  %frame = alloca [" << frame << " x i8], align 1\n";
        }
        // 帧地址逃逸屏障：只对「返回帧内地址」的函数加（否则会阻断 mem2reg 槽提升，性能显著退化）
        if (retFrameAddr_) {
            fn_ << "  %frEsc = ptrtoint ptr %frame to i64\n";
            fn_ << "  store volatile i64 %frEsc, ptr @j8_escape, align 1\n";
            fn_ << "  call void @j8_keep(ptr %frame)\n";   // 不透明逃逸：禁止 DSE/SROA 消除帧内存储
        }
        // 数组槽区域：独立 alloca（否则动态下标访问会与标量槽别名，标量无法进寄存器）
        curArrays_.clear();
        arrayIdx_.clear();
        if (arrays_ && fi < arrays_->size()) {
            int k = 0;
            for (auto& ai : (*arrays_)[fi]) {
                if (ai.width <= 0) continue;
                curArrays_.push_back({ai.offset, ai.width});
                arrElemW_[ai.offset] = ai.elemW;
                arrayIdx_[ai.offset] = k;
                fn_ << "  %arr" << k << " = alloca [" << ai.width << " x i8], align 16\n";
                ++k;
            }
        }
        for (auto& kv : slotPtr_) {
            const int w = slotWidth_.count(kv.first) ? slotWidth_[kv.first] : 0;
            if (w > 0) {
                const char* ty = (w == 1) ? "i8" : (w == 2) ? "i16" : (w == 4) ? "i32" : "i64";
                fn_ << "  " << kv.second << " = alloca " << ty << ", align " << w << "\n";
            } else {
                fn_ << "  " << kv.second << " = alloca i64, align 8\n";
            }
        }
        // 寄存器在 VM 里是**线程级**的（跨调用保留）：AOT 也用全局数组建模，
        // 否则被调函数看不到调用者的 R9–R13（字符串字面量靠 R12=bcBase）。
        fn_ << "  %regbase = getelementptr [16 x i64], ptr @j8_regs, i64 0\n";
        for (int r : regDecls_)
            fn_ << "  %gr" << r << " = getelementptr i64, ptr %regbase, i64 " << r << "\n";
        // 函数内寄存器 = 本地 alloca（mem2reg 提升成 SSA）；只有 CALL/RET 与全局文件同步
        for (int r : regDecls_) {
            fn_ << "  %reg" << r << " = alloca i64, align 8\n";
            if (usedRegs_.count(r)) {
                fn_ << "  %gin" << r << " = load i64, ptr %gr" << r << ", align 1\n";
                fn_ << "  store i64 %gin" << r << ", ptr %reg" << r << ", align 1\n";
            }
        }
        // 帧清零：VM 的线程栈是零初始化的；AOT 的 %frame 是栈上未初始化内存，
        // 满管线 -O3 会把未初始化读当 undef 传播（未定义行为），必须先确定化。
        if (std::getenv("J8C_AOT_ZERO")) fn_ << "  call void @llvm.memset.p0.i64(ptr %frame, i8 0, i64 " << frame << ", i1 false)\n";
        const uint32_t frameHdr = f.argSize + f.retSize;
        if (useRa) {
            if (f.argSize > 0) {
                if (f.argSize == 4) {
                    const std::string pt = tmp();
                    fn_ << "  " << pt << " = trunc i64 %a0 to i32\n";
                    const std::string pg = gep(f.retSize);
                    fn_ << "  store i32 " << pt << ", ptr " << pg << ", align 1\n";
                } else {
                    const std::string pg = gep(f.retSize);
                    fn_ << "  store i64 %a0, ptr " << pg << ", align 1\n";
                }
            }
        } else if (frameHdr > 0)
            fn_ << "  call void @llvm.memcpy.p0.p0.i64(ptr %frame, ptr %in, i64 " << frameHdr
                << ", i1 false)\n";
        fn_ << "  br label %L0\n";

        bool prevTerm = false;
        uint32_t at = f.offset;
        const uint32_t end = f.offset + f.size;
        while (at < end) {
            const uint32_t rel = at - f.offset;
            const uint32_t len = offToLen_[at];
            const bool needLabel = (rel == 0) || targets_.count(at) || prevTerm;
            if (needLabel) {
                // 上一次没有终结符却要开新块：补一条显式 fallthrough
                if (!prevTerm && rel != 0) fn_ << "  br label %L" << rel << "\n";
                fn_ << "L" << rel << ":\n";
                clearProv();   // 新基本块：跨块的指针来源作废，避免非支配使用
            }
            const State st = state_[at];
            fn_ << "  ; @" << rel << " " << opName(img_.code[at]) << " sp=" << st.sp << " sb=" << (st.scopes.empty()?0:st.scopes.back()) << "\n";
            prevTerm = emitInstr(at, len, st);
            at += len;
        }
        if (!prevTerm) fn_ << (curRa_ ? "  ret i64 0\n" : "  ret void\n");
        fn_ << "}\n\n";
        ir_ << fn_.str();
        return true;
    }

    // 返回 true 表示该指令以终结符结束（ret/br/unreachable）
    bool emitInstr(uint32_t at, uint32_t len, const State& stt) {
        const uint8_t* p = img_.code.data() + at;
        const uint8_t op = p[0];
        const long sb = stt.scopes.empty() ? 0 : stt.scopes.back();
        const long sp = stt.sp;
        switch (op) {
            case OP_LEA: case OP_ADD: case OP_SUB: case OP_MOV: case OP_MOVI:
            case OP_PUSH_REG: case OP_POP_REG: case OP_LOAD: case OP_STORE: break;
            default: clearRegProv(); break;   // 未知指令只清寄存器来源（栈槽由写操作自清）
        }
        (void)len;
        switch (op) {
            case OP_NOP: return false;
            case OP_HALT: fn_ << (curRa_ ? "  ret i64 0\n" : "  ret void\n"); return true;
            case OP_TRAP: fn_ << "  call void @abort()\n  unreachable\n"; return true;
            case OP_FUNC_ADDR: {
                const uint16_t idx = rdLE16(p + 1);
                const uint64_t eoff = idx < img_.funcs.size() ? img_.funcs[idx].entry : 0;
                const std::string cb = tmpAssign("ptrtoint ptr @j8_code to i64");
                const std::string v = tmp();
                fn_ << "  " << v << " = add i64 " << cb << ", " << eoff << "\n";
                pushTyped(sp, TD_U64, v);
                return false;
            }
            case OP_DL_REG: {
                const uint32_t fnOff = rdLE32(p + 1);
                const uint32_t sigOff = rdLE32(p + 5);
                const uint32_t outOff = rdLE32(p + 9);
                const std::string fnv = ld(TD_U64, sb + static_cast<long>(fnOff));
                const std::string fnptr = tmp();
                fn_ << "  " << fnptr << " = inttoptr i64 " << fnv << " to ptr\n";
                const std::string sigp = tmp();
                fn_ << "  " << sigp << " = getelementptr i8, ptr %frame, i64 " << (sb + static_cast<long>(sigOff)) << "\n";
                const std::string idx = tmp();
                fn_ << "  " << idx << " = call i32 @j8_dl_reg(ptr " << fnptr << ", ptr " << sigp << ")\n";
                const std::string idx64 = tmp();
                fn_ << "  " << idx64 << " = sext i32 " << idx << " to i64\n";
                st(TD_U64, sb + static_cast<long>(outOff), idx64);
                return false;
            }
            case OP_DL_CALL: {
                const uint32_t idxOff = rdLE32(p + 1);
                const uint32_t argOff = rdLE32(p + 5);
                const uint32_t retOff = rdLE32(p + 9);
                const std::string idxv = ld(TD_U32, sb + static_cast<long>(idxOff));
                const std::string ap = gep(sb + static_cast<long>(argOff));
                const std::string rp = gep(sb + static_cast<long>(retOff));
                fn_ << "  call void @j8_dl_call(i32 " << idxv << ", ptr " << ap << ", ptr " << rp << ")\n";
                return false;
            }
            case OP_CLOSURE_ENV_SLOT: {
                // VM: t.closureEnv = loadRaw(loadRaw(SLOT(off), 8), 8)
                // AOT: Thread 替身是 @j8_thread，closureEnv 在 Thread+200。
                const uint32_t off = rdLE32(p + 1);
                const std::string pv = ld(TD_U64, sb + static_cast<long>(off));
                const std::string ptr = tmp();
                fn_ << "  " << ptr << " = inttoptr i64 " << pv << " to ptr\n";
                const std::string ev = tmp();
                fn_ << "  " << ev << " = load i64, ptr " << ptr << ", align 1\n";
                const std::string tp = tmp();
                fn_ << "  " << tp << " = getelementptr i8, ptr @j8_thread, i64 200\n";
                fn_ << "  store i64 " << ev << ", ptr " << tp << ", align 1\n";
                return false;
            }
            case OP_CALL_IND: {
                const uint8_t reg = p[1] & 0x0F;
                const uint32_t argOff = rdLE32(p + 2);
                const uint32_t retOff = rdLE32(p + 6);
                const std::string tgt = tmp();
                fn_ << "  " << tgt << " = load i64, ptr %reg" << static_cast<int>(reg) << ", align 1\n";
                const std::string cb = tmpAssign("ptrtoint ptr @j8_code to i64");
                const std::string off = tmp();
                fn_ << "  " << off << " = sub i64 " << tgt << ", " << cb << "\n";
                long maxWin = 0;
                for (auto& ff : img_.funcs)
                    maxWin = std::max<long>(maxWin, static_cast<long>(argOff) + static_cast<long>(ff.argSize) + static_cast<long>(ff.retSize));
                auto syncWin = [&](bool toFrame) {
                    for (long o = sp; o < sp + maxWin; ++o) {
                        auto it = slotPtr_.find(o);
                        if (it == slotPtr_.end()) continue;
                        const std::string pp = gep(o);
                        const std::string vv = tmp();
                        if (toFrame) {
                            fn_ << "  " << vv << " = load i64, ptr " << it->second << ", align 1\n";
                            fn_ << "  store i64 " << vv << ", ptr " << pp << ", align 1\n";
                        } else {
                            fn_ << "  " << vv << " = load i64, ptr " << pp << ", align 1\n";
                            fn_ << "  store i64 " << vv << ", ptr " << it->second << ", align 1\n";
                        }
                    }
                };
                syncWin(true);
                if (!std::getenv("J8C_AOT_NOSYNC")) for (int r : usedRegs_) {
                    const std::string v = tmp();
                    fn_ << "  " << v << " = load i64, ptr %reg" << r << ", align 1\n";
                    fn_ << "  store i64 " << v << ", ptr %gr" << r << ", align 1\n";
                }
                const std::string in = gep(sp);
                const std::string out = gep(sp + static_cast<long>(retOff));
                const std::string bad = "Lcidbad" + std::to_string(at) + "x";
                const std::string done = "Lciddone" + std::to_string(at) + "x";
                std::vector<size_t> cands;
                for (size_t k = 0; k < img_.funcs.size(); ++k)
                    if (!(regAbi_.count(static_cast<int>(k)) && regAbiEnabled())) cands.push_back(k);
                fn_ << "  switch i64 " << off << ", label %" << bad << " [\n";
                for (size_t k : cands)
                    fn_ << "    i64 " << img_.funcs[k].entry << ", label %Lcid" << at << "_" << k << "\n";
                fn_ << "  ]\n";
                for (size_t k : cands) {
                    fn_ << "Lcid" << at << "_" << k << ":\n";
                    fn_ << "  call void @j8f" << k << "(ptr " << in << ", ptr " << out << ")\n";
                    fn_ << "  br label %" << done << "\n";
                }
                fn_ << bad << ":\n  call void @abort()\n  unreachable\n";
                fn_ << done << ":\n";
                clearProv();   // 派发汇合点：各分支写入的寄存器/槽来源不一致
                if (!std::getenv("J8C_AOT_NOSYNC")) for (int r : usedRegs_) {
                    const std::string v = tmp();
                    fn_ << "  " << v << " = load i64, ptr %gr" << r << ", align 1\n";
                    fn_ << "  store i64 " << v << ", ptr %reg" << r << ", align 1\n";
                }
                syncWin(false);
                return false;
            }
            case OP_JMP: {
                const uint32_t target = img_.funcs[curFn_].offset + rdLE32(p + 1);
                fn_ << "  br label %L" << (target - img_.funcs[curFn_].offset) << "\n";
                return true;
            }
            case OP_BRANCH: {
                const uint32_t target = img_.funcs[curFn_].offset + rdLE32(p + 1);
                const std::string c = ld(TD_U8, sp - 1);
                const std::string t = tmp();
                fn_ << "  " << t << " = icmp ne i8 " << c << ", 0\n";
                fn_ << "  br i1 " << t << ", label %L" << (target - img_.funcs[curFn_].offset)
                    << ", label %L" << (at + len - img_.funcs[curFn_].offset) << "\n";
                return true;
            }
            case OP_CALL: {
                const uint16_t idx = rdLE16(p + 1);
                const uint32_t argOff = rdLE32(p + 3);
                const uint32_t retOff = rdLE32(p + 7);
                if (idx >= img_.funcs.size()) { fail("CALL 目标越界"); fn_ << (curRa_ ? "  ret i64 0\n" : "  ret void\n"); return true; }
                if (regAbi_.count(static_cast<int>(idx)) && regAbiEnabled()) {
                    const ModuleFunc& callee = img_.funcs[idx];
                    std::string a0v = "0";
                    if (callee.argSize > 0) {
                        std::string acc;
                        int sh = 0;
                        for (auto& pw : paramW_[static_cast<int>(idx)]) {
                            const long rel = pw.first - static_cast<long>(callee.retSize);
                            if (rel < 0 || rel >= static_cast<long>(callee.argSize)) continue;
                            const uint8_t td = pw.second == 1 ? TD_U8 : pw.second == 2 ? TD_U16
                                                                   : pw.second == 4 ? TD_U32 : TD_U64;
                            const std::string v = ld(td, sp + static_cast<long>(argOff) + rel);
                            std::string z = v;
                            if (pw.second < 8) {
                                z = tmp();
                                fn_ << "  " << z << " = zext i" << (pw.second * 8) << " " << v << " to i64\n";
                            }
                            // 按参数在帧内的实际偏移移位：被调函数未读到的参数槽保持 0，
                            // 不能用「紧凑递增」的 sh，否则缺一个参数会让后面的参数整体错位。
                            sh = static_cast<int>(rel) * 8;
                            if (acc.empty()) {
                                if (sh == 0) acc = z;
                                else {
                                    const std::string shv = tmp();
                                    fn_ << "  " << shv << " = shl i64 " << z << ", " << sh << "\n";
                                    acc = shv;
                                }
                            } else {
                                const std::string shv = tmp();
                                fn_ << "  " << shv << " = shl i64 " << z << ", " << sh << "\n";
                                const std::string ov = tmp();
                                fn_ << "  " << ov << " = or i64 " << acc << ", " << shv << "\n";
                                acc = ov;
                            }
                        }
                        if (!acc.empty()) a0v = acc;
                    }
                    // 被调函数要从 @j8_regs 读线程级寄存器（R12/R13 等）→ 调用前只同步它真正会读的那几个
                    const std::set<int>& calleeIn = liveIn_[static_cast<int>(idx)];
                    // 调用后仍要用的寄存器（live-after）也必须在调用前同步：
                    // 否则调用后从 @j8_regs 重装会读到从未写入过的 0。
                    const std::set<int> afterSync = liveRegsAfter(at + len);
                    if (!std::getenv("J8C_AOT_NOSYNC")) for (int r : usedRegs_) {
                        if (!calleeIn.count(r) && !afterSync.count(r)) continue;
                        const std::string v = tmp();
                        fn_ << "  " << v << " = load i64, ptr %reg" << r << ", align 1\n";
                        fn_ << "  store i64 " << v << ", ptr %gr" << r << ", align 1\n";
                    }
                    const std::string rr = tmp();
                    fn_ << "  " << rr << " = call i64 @j8r" << idx << "(" << (callee.argSize > 0 ? ("i64 " + a0v) : "") << ")\n";
                    const std::set<int> after = liveRegsAfter(at + len);
                    if (!std::getenv("J8C_AOT_NOSYNC")) for (int r : usedRegs_) {
                        if (!after.count(r)) continue;
                        const std::string v = tmp();
                        fn_ << "  " << v << " = load i64, ptr %gr" << r << ", align 1\n";
                        fn_ << "  store i64 " << v << ", ptr %reg" << r << ", align 1\n";
                    }
                    if (callee.retSize == 4) {
                        const std::string tr = tmp();
                        fn_ << "  " << tr << " = trunc i64 " << rr << " to i32\n";
                        st(TD_U32, sp, tr);
                    } else if (callee.retSize == 8) {
                        st(TD_U64, sp, rr);
                    }
                    return false;
                }
                if (argOff != img_.funcs[idx].retSize)
                    fail("函数 " + std::to_string(curFn_) + " 偏移 " + std::to_string(at - img_.funcs[curFn_].offset) +
                         "：CALL 目标#" + std::to_string(idx) + " 的 argBase(" + std::to_string(argOff) +
                         ") 与被调函数 retSize(" + std::to_string(img_.funcs[idx].retSize) +
                         ") 不一致，AOT 帧拷贝无法对齐");
                // 窗口内的提升槽：调用前写回 %frame（被调函数要从 %in 连续拷贝帧头）
                const long win = static_cast<long>(argOff) + (idx < img_.funcs.size()
                    ? static_cast<long>(img_.funcs[idx].argSize) : 0) +
                    (idx < img_.funcs.size() ? static_cast<long>(img_.funcs[idx].retSize) : 0);
                auto syncWindow = [&](bool toFrame) {
                    for (long o = sp; o < sp + win; ++o) {
                        auto it = slotPtr_.find(o);
                        if (it == slotPtr_.end()) continue;
                        const std::string p = gep(o);
                        const std::string v = tmp();
                        if (toFrame) {
                            fn_ << "  " << v << " = load i64, ptr " << it->second << ", align 1\n";
                            fn_ << "  store i64 " << v << ", ptr " << p << ", align 1\n";
                        } else {
                            fn_ << "  " << v << " = load i64, ptr " << p << ", align 1\n";
                            fn_ << "  store i64 " << v << ", ptr " << it->second << ", align 1\n";
                        }
                    }
                };
                syncWindow(true);
                const std::string in = gep(sp);
                const std::string out = gep(sp + static_cast<long>(retOff));
                (void)argOff;
                // 调用前把本地寄存器写回全局（被调函数要看到 R9/R12 等），调用后按 caller-saved 重新装载
                if (!std::getenv("J8C_AOT_NOSYNC")) for (int r : usedRegs_) {
                    const std::string v = tmp();
                    fn_ << "  " << v << " = load i64, ptr %reg" << r << ", align 1\n";
                    fn_ << "  store i64 " << v << ", ptr %gr" << r << ", align 1\n";
                }
                fn_ << "  call void @j8f" << idx << "(ptr " << in << ", ptr " << out << ")\n";
                syncWindow(false);
                if (!std::getenv("J8C_AOT_NOSYNC")) for (int r : usedRegs_) {
                    const std::string v = tmp();
                    fn_ << "  " << v << " = load i64, ptr %gr" << r << ", align 1\n";
                    fn_ << "  store i64 " << v << ", ptr %reg" << r << ", align 1\n";
                }
                return false;
            }
            case OP_RET: {
                if (curRa_) {
                    const ModuleFunc& fr = img_.funcs[curFn_];
                    if (fr.retSize == 4) {
                        const std::string rv = ld(TD_U32, 0);
                        const std::string z = tmp();
                        fn_ << "  " << z << " = zext i32 " << rv << " to i64\n";
                        fn_ << "  ret i64 " << z << "\n";
                    } else if (fr.retSize == 8) {
                        const std::string rv = ld(TD_U64, 0);
                        fn_ << "  ret i64 " << rv << "\n";
                    } else {
                        fn_ << "  ret i64 0\n";
                    }
                    return true;
                }
                if (!std::getenv("J8C_AOT_NOSYNC")) for (int r : usedRegs_) {
                    const std::string v = tmp();
                    fn_ << "  " << v << " = load i64, ptr %reg" << r << ", align 1\n";
                    fn_ << "  store i64 " << v << ", ptr %gr" << r << ", align 1\n";
                }
                const ModuleFunc& f = img_.funcs[curFn_];
                if (f.retSize > 0)
                    fn_ << "  call void @llvm.memcpy.p0.p0.i64(ptr %out, ptr %frame, i64 " << f.retSize
                        << ", i1 false)\n";
                fn_ << "  ret void\n";
                return true;
            }
            case OP_ATOMIC_LOAD: case OP_ATOMIC_STORE: case OP_ATOMIC_XCHG:
            case OP_ATOMIC_CAS: case OP_ATOMIC_ADD: {
                const uint8_t td = p[1], r = p[2] & 0x0F, mode = p[3];
                const uint32_t off = rdLE32(p + 4);
                const long base = sb + static_cast<long>(off);
                const int w = tdBytes(td);
                if (w != 4 && w != 8) { fail("原子指令仅支持 4/8 字节宽度"); return true; }
                auto slotAddr = [&](long o) -> std::string {
                    auto it = slotPtr_.find(o);
                    return (it != slotPtr_.end()) ? it->second : gep(o);
                };
                std::string addr;
                if (mode == 0) {
                    addr = slotAddr(base);
                } else {
                    const std::string pv = ld(TD_U64, base);
                    addr = tmp();
                    fn_ << "  " << addr << " = inttoptr i64 " << pv << " to ptr\n";
                }
                const std::string ty = (w == 4) ? "i32" : "i64";
                const std::string al = std::to_string(w);
                const std::string rv = tmp();
                fn_ << "  " << rv << " = load i64, ptr " << reg(r) << ", align 1\n";
                auto narrow = [&](const std::string& v) -> std::string {
                    if (w == 8) return v;
                    const std::string t = tmp();
                    fn_ << "  " << t << " = trunc i64 " << v << " to i32\n";
                    return t;
                };
                auto widen = [&](const std::string& v) -> std::string {
                    if (w == 8) return v;
                    const std::string z = tmp();
                    fn_ << "  " << z << " = zext i32 " << v << " to i64\n";
                    return z;
                };
                if (op == OP_ATOMIC_LOAD) {
                    const std::string v = tmp();
                    fn_ << "  " << v << " = load atomic " << ty << ", ptr " << addr << " seq_cst, align " << al << "\n";
                    fn_ << "  store i64 " << widen(v) << ", ptr " << reg(r) << ", align 1\n";
                    prov_.erase(rloc(r)); provArr_.erase(rloc(r));
                    return false;
                }
                if (op == OP_ATOMIC_STORE) {
                    fn_ << "  store atomic " << ty << " " << narrow(rv) << ", ptr " << addr << " seq_cst, align " << al << "\n";
                    return false;
                }
                if (op == OP_ATOMIC_XCHG || op == OP_ATOMIC_ADD) {
                    const std::string oldv = tmp();
                    fn_ << "  " << oldv << " = atomicrmw " << (op == OP_ATOMIC_XCHG ? "xchg" : "add")
                        << " ptr " << addr << ", " << ty << " " << narrow(rv) << " seq_cst\n";
                    fn_ << "  store i64 " << widen(oldv) << ", ptr " << reg(r) << ", align 1\n";
                    prov_.erase(rloc(r)); provArr_.erase(rloc(r));
                    return false;
                }
                // CAS：弹 expected(u64) → cmpxchg → reg[r]=旧值，压 u8 成功标志
                const long expOff = sp - 8;
                const std::string expv = ld(TD_U64, expOff);
                const std::string pair = tmp();
                fn_ << "  " << pair << " = cmpxchg ptr " << addr << ", " << ty << " " << narrow(expv)
                    << ", " << ty << " " << narrow(rv) << " seq_cst seq_cst\n";
                const std::string oldv = tmp(), okv = tmp();
                fn_ << "  " << oldv << " = extractvalue { " << ty << ", i1 } " << pair << ", 0\n";
                fn_ << "  " << okv << " = extractvalue { " << ty << ", i1 } " << pair << ", 1\n";
                fn_ << "  store i64 " << widen(oldv) << ", ptr " << reg(r) << ", align 1\n";
                const std::string ok8 = tmp();
                fn_ << "  " << ok8 << " = zext i1 " << okv << " to i8\n";
                st(TD_U8, expOff, ok8);
                prov_.erase(rloc(r)); provArr_.erase(rloc(r));
                prov_.erase(sloc(expOff)); provArr_.erase(sloc(expOff));
                return false;
            }
            case OP_TRY_BEGIN: {
                const uint32_t rel = rdLE32(p + 1);
                const std::string slot = tmp();
                fn_ << "  " << slot << " = call ptr @j8_try_push()\n";
                const std::string rv = tmp();
                fn_ << "  " << rv << " = call i32 @_setjmp(ptr " << slot << ")\n";
                const std::string cond = tmp();
                fn_ << "  " << cond << " = icmp ne i32 " << rv << ", 0\n";
                const uint32_t nextRel = at + len - img_.funcs[curFn_].offset;
                fn_ << "  br i1 " << cond << ", label %L" << rel << ", label %L" << nextRel << "\n";
                return true;
            }
            case OP_TRY_END:
                fn_ << "  call void @j8_try_end()\n";
                return false;
            case OP_THROW: {
                const uint32_t msgRel = img_.funcs[curFn_].offset + rdLE32(p + 1);
                const std::string mp = tmp();
                fn_ << "  " << mp << " = getelementptr i8, ptr @j8_code, i64 " << msgRel << "\n";
                fn_ << "  call void @j8_throw(ptr " << mp << ")\n";
                fn_ << "  unreachable\n";
                return true;
            }
            case OP_STACK_INIT: case OP_STACK_ALLOC: case OP_STACK_MOVE:
            case OP_SCOPE_PUSH: case OP_SCOPE_POP:
                return false;
            case OP_MOVI: {
                const uint8_t td = p[1], r = p[2];
                const int w = tdBytes(td);
                uint64_t v = 0;
                std::memcpy(&v, p + 3, static_cast<size_t>(w));
                if (!tdFloat(td) && !tdPtr(td) && tdSigned(td) && w < 8) {
                    const uint64_t mask = (w == 8) ? ~0ull : ((1ull << (w * 8)) - 1);
                    const uint64_t sign = 1ull << (w * 8 - 1);
                    if (v & sign) v |= ~mask;
                }
                fn_ << "  store i64 " << v << ", ptr " << reg(r) << ", align 1\n";
                prov_.erase(rloc(r));
                provArr_.erase(rloc(r));
                return false;
            }
            case OP_MOV: {
                const std::string v = tmp();
                fn_ << "  " << v << " = load i64, ptr " << reg(p[1]) << ", align 1\n";
                fn_ << "  store i64 " << v << ", ptr " << reg(p[2]) << ", align 1\n";
                auto it = prov_.find(rloc(p[1]));   // MOV dst, src
                if (it != prov_.end()) prov_[rloc(p[2])] = it->second; else prov_.erase(rloc(p[2]));
                auto ia = provArr_.find(rloc(p[1]));
                if (ia != provArr_.end()) provArr_[rloc(p[2])] = ia->second; else provArr_.erase(rloc(p[2]));
                return false;
            }
            case OP_PUSH_REG: {
                const uint8_t td = p[1], r = p[2];
                const std::string v = tmp();
                fn_ << "  " << v << " = load i64, ptr " << reg(r) << ", align 1\n";
                pushTyped(sp, td, fromI64(td, v));
                auto it = prov_.find(rloc(r));
                if (it != prov_.end()) prov_[sloc(sp)] = it->second;
                auto ia = provArr_.find(rloc(r));
                if (ia != provArr_.end()) provArr_[sloc(sp)] = ia->second;
                return false;
            }
            case OP_POP_REG: {
                const uint8_t td = p[1], r = p[2];
                const long src = sp - tdBytes(td);
                const std::string v = popTyped(src, td);
                const std::string iv = zextToI64(td, v);
                fn_ << "  store i64 " << iv << ", ptr " << reg(r) << ", align 1\n";
                auto it = prov_.find(sloc(src));
                if (it != prov_.end()) prov_[rloc(r)] = it->second; else prov_.erase(rloc(r));
                auto ia = provArr_.find(sloc(src));
                if (ia != provArr_.end()) provArr_[rloc(r)] = ia->second; else provArr_.erase(rloc(r));
                prov_.erase(sloc(src));
                provArr_.erase(sloc(src));
                return false;
            }
            case OP_PUSH_IMM: {
                const uint8_t td = p[1];
                const int w = tdBytes(td);
                uint64_t v = 0;
                std::memcpy(&v, p + 2, static_cast<size_t>(w));
                if (!tdFloat(td) && !tdPtr(td) && tdSigned(td) && w < 8) {
                    const uint64_t mask = (1ull << (w * 8)) - 1;
                    const uint64_t sign = 1ull << (w * 8 - 1);
                    if (v & sign) v |= ~mask;
                }
                pushTyped(sp, td, fromI64(td, std::to_string(v)));
                return false;
            }
            case OP_LOAD: case OP_STORE: {
                const uint8_t td = p[1], r = p[2], mode = p[3];
                const uint32_t off = rdLE32(p + 4);
                const long base = sb + static_cast<long>(off);
                auto slotIt = slotPtr_.find(base);
                const std::string addr = (mode == 0 && slotIt != slotPtr_.end()) ? slotIt->second : gep(base);
                std::string dst = addr;
                if (mode == 1) {
                    auto pit = prov_.find(sloc(base));
                    if (pit != prov_.end()) {
                        // 来源已知：优先类型化 GEP（元素下标），让 LLVM 用 SIB 缩放寻址
                        int ew = 0;
                        auto pa = provArr_.find(sloc(base));
                        if (pa != provArr_.end()) {
                            for (auto& [aoff, aw] : curArrays_) {
                                if (arrayIdx_[aoff] == pa->second) {
                                    auto ewIt = arrElemW_.find(aoff);
                                    if (ewIt != arrElemW_.end()) ew = ewIt->second;
                                    break;
                                }
                            }
                        }
                        if (ew == 2 || ew == 4 || ew == 8) {
                            const std::string idx = tmp();
                            const int sh = (ew == 2) ? 1 : (ew == 4) ? 2 : 3;
                            fn_ << "  " << idx << " = lshr i64 " << pit->second.second << ", " << sh << "\n";
                            dst = tmp();
                            fn_ << "  " << dst << " = getelementptr i" << (ew * 8) << ", ptr %arr"
                                << pa->second << ", i64 " << idx << "\n";
                        } else {
                            dst = tmp();
                            fn_ << "  " << dst << " = getelementptr i8, ptr " << pit->second.first
                                << ", i64 " << pit->second.second << "\n";
                        }
                    } else {
                        const std::string ptrv = tmp();
                        fn_ << "  " << ptrv << " = load i64, ptr " << addr << ", align 1\n";
                        dst = tmp();
                        fn_ << "  " << dst << " = inttoptr i64 " << ptrv << " to ptr\n";
                    }
                } else if (op == OP_STORE) {
                    auto it = prov_.find(rloc(r));
                    if (it != prov_.end()) prov_[sloc(base)] = it->second; else prov_.erase(sloc(base));
                    auto ia = provArr_.find(rloc(r));
                    if (ia != provArr_.end()) provArr_[sloc(base)] = ia->second; else provArr_.erase(sloc(base));
                } else {
                    auto it = prov_.find(sloc(base));
                    if (it != prov_.end()) prov_[rloc(r)] = it->second; else prov_.erase(rloc(r));
                    auto ia = provArr_.find(sloc(base));
                    if (ia != provArr_.end()) provArr_[rloc(r)] = ia->second; else provArr_.erase(rloc(r));
                }
                if (op == OP_LOAD) {
                    const std::string v = tmp();
                    fn_ << "  " << v << " = load " << irTy(td) << ", ptr " << dst << ", align 1\n";
                    const std::string iv = zextToI64(td, v);
                    fn_ << "  store i64 " << iv << ", ptr " << reg(r) << ", align 1\n";
                } else {
                    const std::string rv = tmp();
                    fn_ << "  " << rv << " = load i64, ptr " << reg(r) << ", align 1\n";
                    const std::string sv = fromI64(td, rv);
                    fn_ << "  store " << irTy(td) << " " << sv << ", ptr " << dst << ", align 1\n";
                }
                return false;
            }
            case OP_LEA: {
                const uint8_t mode = p[1];
                const uint32_t off = rdLE32(p + 2);
                const std::string addr = gep(sb + static_cast<long>(off));
                if (mode == 1) {
                    const std::string v = tmp();
                    fn_ << "  " << v << " = load i64, ptr " << addr << ", align 1\n";
                    pushTyped(sp, TD_PTR, v);
                } else {
                    const std::string v = tmp();
                    fn_ << "  " << v << " = ptrtoint ptr " << addr << " to i64\n";
                    pushTyped(sp, TD_PTR, fromI64(TD_PTR, v));
                    prov_[sloc(sp)] = {addr, "0"};
                    for (auto& [aoff, aw] : curArrays_) {
                        if (sb + static_cast<long>(off) == aoff) { provArr_[sloc(sp)] = arrayIdx_[aoff]; break; }
                    }
                }
                return false;
            }
            case OP_NEW_HEAP: {
                const uint32_t off = rdLE32(p + 1);
                uint64_t size = 0;
                std::memcpy(&size, p + 5, 8);
                const std::string ptr = tmp();
                fn_ << "  " << ptr << " = call ptr @j8_alloc(i64 " << size << ")\n";
                const std::string iv = tmp();
                fn_ << "  " << iv << " = ptrtoint ptr " << ptr << " to i64\n";
                st(TD_PTR, sb + static_cast<long>(off), iv);
                prov_.erase(sloc(sb + static_cast<long>(off)));
                provArr_.erase(sloc(sb + static_cast<long>(off)));
                return false;
            }
            case OP_NEW_ARRAY: {
                uint64_t size = 0;
                std::memcpy(&size, p + 1, 8);
                const uint32_t off = rdLE32(p + 9);
                const std::string ptr = tmp();
                fn_ << "  " << ptr << " = call ptr @j8_alloc(i64 " << size << ")\n";
                const std::string iv = tmp();
                fn_ << "  " << iv << " = ptrtoint ptr " << ptr << " to i64\n";
                st(TD_PTR, sb + static_cast<long>(off), iv);
                prov_.erase(sloc(sb + static_cast<long>(off)));
                provArr_.erase(sloc(sb + static_cast<long>(off)));
                return false;
            }
            case OP_DEL_HEAP: case OP_FREE_ARRAY: {
                const uint32_t off = rdLE32(p + 1);
                const std::string v = ld(TD_PTR, sb + static_cast<long>(off));
                const std::string ptr = tmp();
                fn_ << "  " << ptr << " = inttoptr i64 " << v << " to ptr\n";
                fn_ << "  call void @j8_free(ptr " << ptr << ")\n";
                return false;
            }
            case OP_MEMCPY: {
                const uint8_t dm = p[1];
                uint64_t dOff = 0, sOff = 0, n = 0;
                const uint8_t sm = p[10];
                std::memcpy(&dOff, p + 2, 8);
                std::memcpy(&sOff, p + 11, 8);
                std::memcpy(&n, p + 19, 8);
                auto addrOf = [&](uint8_t mode, uint64_t off) -> std::string {
                    const std::string a = gep(sb + static_cast<long>(off));
                    if (mode == 0) {
                        const std::string v = tmp();
                        fn_ << "  " << v << " = ptrtoint ptr " << a << " to i64\n";
                        return v;
                    }
                    const std::string v = tmp();
                    fn_ << "  " << v << " = load i64, ptr " << a << ", align 1\n";
                    return v;
                };
                const std::string d = addrOf(dm, dOff);
                const std::string s2 = addrOf(sm, sOff);
                fn_ << "  call void @j8_memcpy(i64 " << d << ", i64 " << s2 << ", i64 " << n << ")\n";
                return false;
            }
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_REM:
            case OP_SHL: case OP_SHR: case OP_AND: case OP_OR: case OP_XOR: {
                const uint8_t td = p[1];
                const int w = tdBytes(td);
                const std::string a = popTyped(sp - 2 * w, td);   // 先压的 = 左操作数
                const std::string b = popTyped(sp - w, td);       // 后压的 = 右操作数
                std::string r;
                if (tdFloat(td)) {
                    const char* opn = nullptr;
                    switch (op) {
                        case OP_ADD: opn = "fadd"; break;
                        case OP_SUB: opn = "fsub"; break;
                        case OP_MUL: opn = "fmul"; break;
                        case OP_DIV: opn = "fdiv"; break;
                        default: fail("浮点不支持该位运算指令"); return false;
                    }
                    r = tmp();
                    fn_ << "  " << r << " = " << opn << " " << irTy(td) << " " << a << ", " << b << "\n";
                } else {
                    const bool sgn = tdSigned(td);
                    std::string opn;
                    if (op == OP_ADD) opn = "add";
                    else if (op == OP_SUB) opn = "sub";
                    else if (op == OP_MUL) opn = "mul";
                    else if (op == OP_DIV) opn = sgn ? "sdiv" : "udiv";
                    else if (op == OP_REM) opn = sgn ? "srem" : "urem";
                    else if (op == OP_AND) opn = "and";
                    else if (op == OP_OR) opn = "or";
                    else if (op == OP_XOR) opn = "xor";
                    else if (op == OP_SHL) {
                        const std::string m = tmp();
                        fn_ << "  " << m << " = and " << irTy(td) << " " << b << ", " << (w * 8 - 1) << "\n";
                        r = tmp();
                        fn_ << "  " << r << " = shl " << irTy(td) << " " << a << ", " << m << "\n";
                        pushTyped(sp - 2 * w, td, r);
                        return false;
                    } else if (op == OP_SHR) {
                        const std::string m = tmp();
                        fn_ << "  " << m << " = and " << irTy(td) << " " << b << ", " << (w * 8 - 1) << "\n";
                        r = tmp();
                        fn_ << "  " << r << " = " << (sgn ? "ashr" : "lshr") << " " << irTy(td) << " "
                            << a << ", " << m << "\n";
                        pushTyped(sp - 2 * w, td, r);
                        return false;
                    }
                    if ((op == OP_DIV || op == OP_REM) && hasTry_) {
                        // VM 语义：整数除/模 0 抛异常；无 try 时不插检查以免拖慢热循环
                        const std::string z = tmp();
                        fn_ << "  " << z << " = icmp eq " << irTy(td) << " " << b << ", 0\n";
                        const std::string bad = "Ldiv0_" + std::to_string(div0N_++) + "x";
                        const std::string ok = "Ldivok_" + std::to_string(div0N_ - 1) + "x";
                        fn_ << "  br i1 " << z << ", label %" << bad << ", label %" << ok << "\n";
                        fn_ << bad << ":\n  call void @j8_throw(ptr null)\n  unreachable\n";
                        fn_ << ok << ":\n";
                    }
                    r = tmp();
                    fn_ << "  " << r << " = " << opn << " " << irTy(td) << " " << a << ", " << b << "\n";
                }
                // 指针来源传播（先取操作数来源，pushTyped 会清目标槽）
                if (!tdFloat(td) && (op == OP_ADD || op == OP_SUB)) {
                    auto pa = prov_.find(sloc(sp - 2 * w));
                    auto pb = prov_.find(sloc(sp - w));
                    const bool aP = pa != prov_.end(), bP = pb != prov_.end();
                    std::string base, oa, ob;
                    if (aP) { base = pa->second.first; oa = pa->second.second; }
                    if (bP) { base = pb->second.first; ob = pb->second.second; }
                    pushTyped(sp - 2 * w, td, r);
                    auto to64 = [&](const std::string& v) -> std::string {
                        if (w == 8) return v;
                        const std::string z = tmp();
                        fn_ << "  " << z << " = " << (tdSigned(td) ? "sext " : "zext ") << irTy(td) << " " << v << " to i64\n";
                        return z;
                    };
                    if (aP && !bP) {
                        const std::string no = tmp();
                        const std::string b64 = to64(b);
                        fn_ << "  " << no << " = " << (op == OP_ADD ? "add" : "sub") << " i64 " << oa << ", " << b64 << "\n";
                        prov_[sloc(sp - 2 * w)] = {base, no};
                        auto pi = provArr_.find(sloc(sp - 2 * w));
                        if (pi != provArr_.end()) provArr_[sloc(sp - 2 * w)] = pi->second;
                    } else if (bP && !aP && op == OP_ADD) {
                        const std::string no = tmp();
                        const std::string a64 = to64(a);
                        fn_ << "  " << no << " = add i64 " << a64 << ", " << ob << "\n";
                        prov_[sloc(sp - 2 * w)] = {base, no};
                        auto pi = provArr_.find(sloc(sp - w));
                        if (pi != provArr_.end()) provArr_[sloc(sp - 2 * w)] = pi->second;
                    }
                    return false;
                }
                pushTyped(sp - 2 * w, td, r);
                return false;
            }
            case OP_NEG: {
                const uint8_t td = p[1];
                const int w = tdBytes(td);
                const std::string a = popTyped(sp - w, td);
                std::string r;
                if (tdFloat(td)) {
                    r = tmp();
                    fn_ << "  " << r << " = fneg " << irTy(td) << " " << a << "\n";
                } else {
                    r = tmp();
                    fn_ << "  " << r << " = sub " << irTy(td) << " 0, " << a << "\n";
                }
                pushTyped(sp - w, td, r);   // 一元：只弹了一个操作数
                return false;
            }
            case OP_NOT: {
                const uint8_t td = p[1];
                const int w = tdBytes(td);
                const std::string a = popTyped(sp - w, td);
                const std::string r = tmp();
                fn_ << "  " << r << " = xor " << irTy(td) << " " << a << ", " << (w == 8 ? (long long)-1 : ((1ll << (w * 8)) - 1)) << "\n";
                pushTyped(sp - w, td, r);   // 一元：只弹了一个操作数
                return false;
            }
            case OP_CMP: {
                const uint8_t sub = p[1], td = p[2];
                const int w = tdBytes(td);
                const std::string a = popTyped(sp - 2 * w, td);   // 先压的 = 左操作数
                const std::string b = popTyped(sp - w, td);       // 后压的 = 右操作数
                std::string c;
                if (tdFloat(td)) {
                    const char* opn = sub == CMP_LT ? "olt" : sub == CMP_LE ? "ole" : sub == CMP_EQ ? "oeq"
                                   : sub == CMP_NE ? "one" : sub == CMP_GT ? "ogt" : "oge";
                    const std::string tmpc = tmp();
                    fn_ << "  " << tmpc << " = fcmp " << opn << " " << irTy(td) << " " << a << ", " << b << "\n";
                    const std::string z = tmp();
                    fn_ << "  " << z << " = zext i1 " << tmpc << " to i8\n";
                    c = z;
                } else {
                    const bool sgn = tdSigned(td);
                    const char* opn = sub == CMP_LT ? (sgn ? "slt" : "ult")
                                   : sub == CMP_LE ? (sgn ? "sle" : "ule")
                                   : sub == CMP_EQ ? "eq"
                                   : sub == CMP_NE ? "ne"
                                   : sub == CMP_GT ? (sgn ? "sgt" : "ugt")
                                   : (sgn ? "sge" : "uge");
                    const std::string tmpc = tmp();
                    fn_ << "  " << tmpc << " = icmp " << opn << " " << irTy(td) << " " << a << ", " << b << "\n";
                    const std::string z = tmp();
                    fn_ << "  " << z << " = zext i1 " << tmpc << " to i8\n";
                    c = z;
                }
                st(TD_U8, sp - 2 * w, c);
                return false;
            }
            case OP_CVT: {
                const uint8_t src = p[1], dst = p[2];
                const int sw = tdBytes(src);
                const std::string v = popTyped(sp - sw, src);
                std::string r;
                if (!tdFloat(src) && !tdFloat(dst)) {
                    // 先按源符号性扩到 i64，再截到目标宽度
                    r = fromI64(dst, zextToI64(src, v));
                } else if (!tdFloat(src) && tdFloat(dst)) {
                    r = tmp();
                    fn_ << "  " << r << " = " << (tdSigned(src) ? "sitofp" : "uitofp") << " " << irTy(src)
                        << " " << v << " to " << irTy(dst) << "\n";
                } else if (tdFloat(src) && !tdFloat(dst)) {
                    r = tmp();
                    fn_ << "  " << r << " = " << (tdSigned(dst) ? "fptosi" : "fptoui") << " " << irTy(src)
                        << " " << v << " to " << irTy(dst) << "\n";
                } else if (tdBytes(dst) > tdBytes(src)) {
                    r = tmp();
                    fn_ << "  " << r << " = fpext " << irTy(src) << " " << v << " to " << irTy(dst) << "\n";
                } else if (tdBytes(dst) < tdBytes(src)) {
                    r = tmp();
                    fn_ << "  " << r << " = fptrunc " << irTy(src) << " " << v << " to " << irTy(dst) << "\n";
                } else {
                    r = v;   // f32→f32（同宽浮点）：原样
                }
                pushTyped(sp - sw, dst, r);
                return false;
            }
            case OP_SQRT: case OP_LOG: {
                const uint8_t td = p[1];
                const int w = tdBytes(td);
                const std::string v = popTyped(sp - w, td);
                std::string d = v;
                if (tdBytes(td) == 4) d = tmpAssign("fpext float " + v + " to double");
                const std::string r = tmp();
                fn_ << "  " << r << " = call double @" << (op == OP_SQRT ? "sqrt" : "log") << "(double " << d << ")\n";
                pushTyped(sp - w, TD_F64, r);
                return false;
            }
            case OP_COUT: {
                const uint8_t td = p[1];
                const int w = tdBytes(td);
                const std::string v = popTyped(sp - w, td);
                const std::string iv = zextToI64(td, v);
                fn_ << "  call void @j8_print(i32 " << unsigned(td) << ", i64 " << iv << ")\n";
                return false;
            }
            case OP_GET_SYSTEM: {
                pushTyped(sp, TD_U64, std::to_string(65537));
                return false;
            }
            case OP_GET_ADDRS: {
                // 与 VM L_GET_ADDRS 的压栈顺序一致：base, &sizeField, &Thread, mgr
                const std::string base = tmpAssign("ptrtoint ptr @j8_code to i64");
                const std::string thr = tmpAssign("ptrtoint ptr @j8_thread to i64");
                pushTyped(sp, TD_U64, base);
                pushTyped(sp + 8, TD_U64, std::to_string(0));
                pushTyped(sp + 16, TD_U64, thr);
                pushTyped(sp + 24, TD_U64, std::to_string(0));
                return false;
            }
            case OP_EXTERN_CALL: {
                const uint8_t idx = p[1];
                const uint32_t argOff = rdLE32(p + 2);
                const uint32_t retOff = rdLE32(p + 6);
                const long ab = sb + static_cast<long>(argOff);
                const long rb = sb + static_cast<long>(retOff);
                const std::string name = idx < ext_.size() ? ext_[idx] : "";
                if (name == "malloc") {
                    const std::string sz = ld(TD_U64, ab);
                    const std::string ptr = tmp();
                    fn_ << "  " << ptr << " = call ptr @j8_alloc(i64 " << sz << ")\n";
                    const std::string iv = tmp();
                    fn_ << "  " << iv << " = ptrtoint ptr " << ptr << " to i64\n";
                    st(TD_PTR, rb, iv);
                } else if (name == "free") {
                    const std::string pv = ld(TD_PTR, ab);
                    const std::string ptr = tmp();
                    fn_ << "  " << ptr << " = inttoptr i64 " << pv << " to ptr\n";
                    fn_ << "  call void @j8_free(ptr " << ptr << ")\n";
                } else if (name == "memcpy") {
                    const std::string d = ld(TD_PTR, ab);
                    const std::string s2 = ld(TD_PTR, ab + 8);
                    const std::string n = ld(TD_U64, ab + 16);
                    fn_ << "  call void @j8_memcpy(i64 " << d << ", i64 " << s2 << ", i64 " << n << ")\n";
                } else if (name == "dlopen") {
                    const std::string pv = ld(TD_PTR, ab);
                    const std::string fl = ld(TD_U32, ab + 8);
                    const std::string ptr = tmp();
                    fn_ << "  " << ptr << " = inttoptr i64 " << pv << " to ptr\n";
                    const std::string r = tmp();
                    fn_ << "  " << r << " = call ptr @j8_dlopen(ptr " << ptr << ", i32 " << fl << ")\n";
                    const std::string iv = tmp();
                    fn_ << "  " << iv << " = ptrtoint ptr " << r << " to i64\n";
                    st(TD_PTR, rb, iv);
                } else if (name == "dlsym") {
                    const std::string h = ld(TD_PTR, ab);
                    const std::string s2 = ld(TD_PTR, ab + 8);
                    const std::string hp = tmp(), sp2 = tmp();
                    fn_ << "  " << hp << " = inttoptr i64 " << h << " to ptr\n";
                    fn_ << "  " << sp2 << " = inttoptr i64 " << s2 << " to ptr\n";
                    const std::string r = tmp();
                    fn_ << "  " << r << " = call ptr @j8_dlsym(ptr " << hp << ", ptr " << sp2 << ")\n";
                    const std::string iv = tmp();
                    fn_ << "  " << iv << " = ptrtoint ptr " << r << " to i64\n";
                    st(TD_PTR, rb, iv);
                } else {
                    // 通用 libc 调用：按清单签名生成（类型名映射到 IR 类型）
                    const std::pair<std::string, std::vector<std::string>>* sig = nullptr;
                    if (extSigs_) {
                        for (auto& kv : *extSigs_) if (kv.first == name) { sig = &kv.second; break; }
                    }
                    if (!sig) {
                        fail("AOT 不支持 extern '" + name + "'（缺少签名清单）");
                        fn_ << "  ret void\n";
                        return true;
                    }
                    auto irTyOf = [](const std::string& t) -> std::string {
                        if (t == "ptr" || t == "void*") return "ptr";
                        if (t == "void") return "void";
                        if (t == "f32" || t == "float") return "float";
                        if (t == "f64" || t == "double") return "double";
                        if (t == "u8" || t == "i8" || t == "bool" || t == "char" || t == "signed char") return "i8";
                        if (t == "u16" || t == "i16" || t == "short" || t == "unsigned short") return "i16";
                        if (t == "u32" || t == "i32" || t == "int" || t == "unsigned" || t == "unsigned int") return "i32";
                        return "i64";   // u64/i64/long/size_t/...
                    };
                    const std::string rty = irTyOf(sig->first);
                    std::string decl = std::string(rty == "void" ? "void" : rty) + " @" + name + "(";
                    for (size_t i = 0; i < sig->second.size(); ++i) {
                        if (i) decl += ", ";
                        decl += irTyOf(sig->second[i]);
                    }
                    decl += ")";
                    if (!declaredExt_.count(name)) {
                        declaredExt_.insert(name);
                        ir_ << "declare " << decl << "\n";
                    }
                    std::string callArgs;
                    long aoff = 0;   // 实参在调用帧里按各自宽度紧凑排布（与 codegen argBytes 一致）
                    for (size_t i = 0; i < sig->second.size(); ++i) {
                        const std::string at = irTyOf(sig->second[i]);
                        std::string av;
                        if (at == "ptr") {
                            const std::string raw = ld(TD_U64, ab + aoff);
                            av = tmp();
                            fn_ << "  " << av << " = inttoptr i64 " << raw << " to ptr\n";
                            aoff += 8;
                        } else if (at == "i32") {
                            av = ld(TD_U32, ab + aoff);
                            aoff += 4;
                        } else if (at == "i16") {
                            av = ld(TD_U16, ab + aoff);
                            aoff += 2;
                        } else if (at == "i8") {
                            av = ld(TD_U8, ab + aoff);
                            aoff += 1;
                        } else if (at == "double") {
                            av = ld(TD_F64, ab + aoff);
                            aoff += 8;
                        } else if (at == "float") {
                            av = ld(TD_F32, ab + aoff);
                            aoff += 4;
                        } else {   // i64
                            av = ld(TD_U64, ab + aoff);
                            aoff += 8;
                        }
                        if (i) callArgs += ", ";
                        callArgs += at + " " + av;
                    }
                    if (rty == "void") {
                        fn_ << "  call void @" << name << "(" << callArgs << ")\n";
                    } else {
                        const std::string r = tmp();
                        fn_ << "  " << r << " = call " << rty << " @" << name << "(" << callArgs << ")\n";
                        std::string iv = r;
                        if (rty == "i32" || rty == "i16" || rty == "i8") {
                            const bool sgn = rty != "i8" || true;
                            iv = tmp();
                            fn_ << "  " << iv << " = " << (sgn ? "sext " : "zext ") << rty << " " << r
                                << " to i64\n";
                        } else if (rty == "ptr") {
                            iv = tmp();
                            fn_ << "  " << iv << " = ptrtoint ptr " << r << " to i64\n";
                        } else if (rty == "double") {
                            iv = tmp();
                            fn_ << "  " << iv << " = bitcast double " << r << " to i64\n";
                        } else if (rty == "float") {
                            const std::string t64 = tmp();
                            fn_ << "  " << t64 << " = bitcast float " << r << " to i32\n";
                            iv = tmp();
                            fn_ << "  " << iv << " = zext i32 " << t64 << " to i64\n";
                        }
                        const uint8_t rtd = rty == "i8" ? TD_U8 : rty == "i16" ? TD_U16
                                          : (rty == "i32" || rty == "float") ? TD_U32 : TD_U64;
                        st(rtd, rb, fromI64(rtd, iv));
                    }
                }
                return false;
            }
            default:
                fail("AOT 暂不支持指令 " + std::string(opName(op)));
                fn_ << "  ret void\n";
                return true;
        }
    }

    void emitMain() {
        const uint16_t e = static_cast<uint16_t>(img_.entryFunc);
        // 入口帧大小：重跑一次分析拿 frameBytes_
        const long save = frameBytes_;
        (void)save;
        ir_ << "define i32 @main() {\n";
        ir_ << "entry:\n";
        ir_ << "  call void @j8_run(i32 " << threads_ << ", ptr @j8f" << e << ")\n";
        ir_ << "  ret i32 0\n";
        ir_ << "}\n";
    }
};

}  // namespace

bool emitAotIR(const ModuleImage& img, const std::vector<std::string>& externNames,
               const std::string& triple, std::string& ir, std::string& err,
               const std::vector<std::vector<AotArrayInfo>>* arrays,
               const std::vector<std::pair<std::string, std::pair<std::string, std::vector<std::string>>>>* externSigs,
               int threads) {
    Emitter e(img, externNames, triple, arrays, externSigs, threads);
    return e.run(ir, err);
}

}  // namespace j8
