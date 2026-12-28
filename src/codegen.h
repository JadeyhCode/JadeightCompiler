// codegen.h — J8 代码生成：AST → Jadeight 汇编 → .bc
#pragma once

#include <map>
#include <unordered_map>
#include <set>
#include <string>
#include <vector>

#include "jadeight_asm.hpp"
#include "optimize.h"
#include "sema.h"

namespace j8 {

class CodeGen {
public:
    CodeGen(Sema* sema, CompileOptions& opts) : sema_(sema), opts_(opts) {}

    // 生成汇编文本 + 汇编出字节码（LE 头，FunctionSave 兼容）
    bool generate(std::string& asmText, std::vector<uint8_t>& outBytes,
                  uint32_t& argSize, uint32_t& retSize, uint32_t& entry);
    uint32_t stackSizeForDisplay() const { return stackSize_; }

    // v3 模块：汇编产出的函数目录 + 入口函数下标（driver 直接写 .bc 用）
    std::vector<jadeight::ModuleFunc> moduleFuncs;
    uint32_t entryFuncIndex = 0;
    int dataStart() const { return dataStart_; }   // 数据段起点（最后一个"函数"其实是数据）

    // -g：调试信息 JSON（modulePath 写入 module 字段）；须在 generate() 成功之后调用
    std::string debugInfoJson(const std::string& modulePath) const;

private:
    Sema* sema_;
    CompileOptions& opts_;

    // 调试行记录（相对函数起点的 pc）
    struct DbgLineRec { int relPc = 0; int file = -1; int line = 0; int col = 0; };

    // ---------------- 发射器 ----------------
    struct Emitter {
        bool counting = false;
        std::vector<DbgLineRec>* dbgLines = nullptr;   // 非空时记录 (pc, 源位置)
        SourceLoc curLoc;
        bool hasLoc = false;
        void setLoc(const SourceLoc& l) { curLoc = l; hasLoc = true; }
        void clearLoc() { hasLoc = false; }
        void recordAt(int at) {
            if (!dbgLines || !hasLoc || curLoc.fileId < 0) return;
            if (!dbgLines->empty()) {
                const DbgLineRec& b = dbgLines->back();
                if (b.relPc == at) return;
                if (b.file == curLoc.fileId && b.line == curLoc.line && b.col == curLoc.col) return;
            }
            dbgLines->push_back(DbgLineRec{at, curLoc.fileId, curLoc.line, curLoc.col});
        }
        std::string* out = nullptr;
        std::map<std::string, int>* labels = nullptr;
        int pc = 0;
        int depth = 0;
        int maxDepth = 0;
        // 最后一条指令（供「压值后立刻丢弃」的对消）
        uint8_t lastOp_ = 0;
        int lastWidth_ = 0;
        int lastLen_ = 0;
        size_t lastStart_ = 0;

        void reset(bool c, std::string* o, std::map<std::string, int>* lb) {
            counting = c; out = o; labels = lb; pc = 0; depth = 0; maxDepth = 0;
        }
        void ins(uint8_t op, const std::string& args = "", const std::string& comment = "") {
            const int at = pc;
            lastOp_ = op; lastWidth_ = 0; lastLen_ = static_cast<int>(jadeight::opLenFixed(op));
            lastStart_ = out ? out->size() : 0;
            pc += lastLen_;
            recordAt(at);
            if (!counting) writeIns(op, {}, args, comment);
        }
        // 若最后一条是「压入 w 字节的值」，直接撤销（语句表达式的值没人要）
        bool dropLastPush(int w) {
            if (lastOp_ != jadeight::OP_PUSH_REG && lastOp_ != jadeight::OP_PUSH_IMM) return false;
            if (lastWidth_ != w) return false;
            if (!counting && out) out->resize(lastStart_);
            pc -= lastLen_;
            if (dbgLines) while (!dbgLines->empty() && dbgLines->back().relPc >= pc) dbgLines->pop_back();
            depth -= w;
            lastOp_ = 0;
            return true;
        }
        // 拼一行：直接 append，避免每行堆 std::string 临时量
        void writeIns(uint8_t op, std::string_view tdPart,
                      const std::string& args, const std::string& comment) {
            auto& o = *out;
            o.append(nameOf(op));
            if (!tdPart.empty()) { o.push_back(' '); o.append(tdPart); }
            if (!args.empty()) { o.push_back(' '); o.append(args); }
            if (!comment.empty()) { o.append(" ; "); o.append(comment); }
            o.push_back('\n');
        }
        // ISA v3：类型是操作数（TypeDesc）。MOVI/PUSH_IMM 的长度还要加立即数宽度。
        void insT(uint8_t op, uint8_t td, const std::string& args = "", const std::string& comment = "") {
            int len = static_cast<int>(jadeight::opLenFixed(op));
            if (op == jadeight::OP_MOVI || op == jadeight::OP_PUSH_IMM)
                len += jadeight::tdBytes(td);
            const int at = pc;
            lastOp_ = op; lastWidth_ = jadeight::tdBytes(td); lastLen_ = len;
            lastStart_ = out ? out->size() : 0;
            pc += len;
            recordAt(at);
            if (!counting) writeIns(op, jadeight::tdName(td), args, comment);
        }
        // ISA v3 的 CVT 同时带源/目标类型
        void insCvt(uint8_t src, uint8_t dst, const std::string& comment = "") {
            const int at = pc;
            pc += 3;
            recordAt(at);
            if (!counting) {
                std::string a(jadeight::tdName(src));
                a += ", ";
                a += jadeight::tdName(dst);
                writeIns(jadeight::OP_CVT, a, {}, comment);
            }
        }
        // ISA v3 的 OP_CMP 带一个子操作（LT/LE/EQ/NE/GT/GE）
        void insCmp(uint8_t sub, uint8_t td, const std::string& comment = "") {
            static const char* names[] = {"LT", "LE", "EQ", "NE", "GT", "GE"};
            const int at = pc;
            pc += 3;
            recordAt(at);
            if (!counting) {
                std::string a(names[sub & 7]);
                a.push_back(' ');
                a += jadeight::tdName(td);
                writeIns(jadeight::OP_CMP, a, {}, comment);
            }
        }
        void label(const std::string& name) {
            if (counting) (*labels)[name] = pc;
            else *out += name + ":\n";   // v3 用标签跳转：标签要真的写进汇编文本
        }
        void dataByte(uint64_t v) {
            if (counting) pc += 1;
            else *out += ".BYTE " + std::to_string(v) + "\n";
        }
        void comment(const std::string& c) {
            if (!counting) *out += "; " + c + "\n";
        }
        void pushD(int w) { depth += w; if (depth > maxDepth) maxDepth = depth; }
        void popD(int w) { depth -= w; }
        void beginStmt() { depth = 0; }

        static std::string_view nameOf(uint8_t op);
    };

    Emitter em_;
    int curFuncIdx_ = 0;
    bool counting_ = false;
    bool anyIndirect_ = false;
    std::vector<std::set<int>> callEdges_;   // 计数遍记录的调用边（含 helper）
    int tryDepth_ = 0;   // 当前 try 嵌套深度（用于"库不可用可能抛异常"的告警）

    // ---------------- 实例偏移/尺寸 ----------------
    std::vector<int> codeSizes_;
    std::vector<int> codeOff_;
    std::vector<std::map<std::string, int>> labelPos_;
    std::vector<std::map<std::string, int>> labelPosEmit_;
    int mainIndex_ = -1;

    // -g：每个函数实例的调试行记录（下标同 sema_->instances）与局部声明 pc
    std::vector<std::vector<DbgLineRec>> dbgLines_;
    std::vector<std::map<int, int>> localDeclPc_;

    // ---------------- 数据段 ----------------
    std::vector<std::string> strings_;
    std::map<std::string, int> stringRelOff_;
    int dataStart_ = 0;
    int dataCursor_ = 0;

    uint32_t stackSize_ = 16384;
    uint32_t scopeSize_ = 16;

    // ---------------- 寄存器约定 ----------------
    static constexpr int kBcBase = 12;
    static constexpr int kWorld = 13;

    // ---------------- 内部 ----------------
    void measureAll();
    void pruneUnreachable();
    void layoutData();
    void assignOffsets();
    void computeStackSizes();
    void emitAll(std::string& asmText);
    void emitDataSection(std::string& asmText);

    void emitFunction(FuncInstance* inst, int idx, bool counting);
    void emitStmt(Stmt* s, FuncInstance* inst);
    void emitStmts(std::vector<StmtPtr>& body, FuncInstance* inst);
    void emitPrologue(FuncInstance* inst);
    void emitReturn(FuncInstance* inst);

    void ins(uint8_t op, const std::string& args = "", const std::string& comment = "") {
        // 间接调用/取函数地址 → 调用图不精确，DCE 时保守保留全部函数
        if (op == jadeight::OP_CALL_IND || op == jadeight::OP_FUNC_ADDR) anyIndirect_ = true;
        em_.ins(op, args, comment);
    }
    void insT(uint8_t op, uint8_t td, const std::string& args = "", const std::string& comment = "") { em_.insT(op, td, args, comment); }
    void insCmp(uint8_t sub, uint8_t td, const std::string& comment = "") { em_.insCmp(sub, td, comment); }
    void insCvt(uint8_t src, uint8_t dst, const std::string& comment = "") { em_.insCvt(src, dst, comment); }
    void label(const std::string& n) { em_.label(n); }
    void pushConst(int width, uint64_t value, const std::string& comment = "");
    void pushReg(int reg, int width);
    void popReg(int reg, int width);
    void loadSlot(int reg, int width, int off);
    void storeSlot(int reg, int width, int off);
    void loadPtr(int reg, int width, int slot);
    void storePtr(int reg, int width, int slot);
    int tempOffset(FuncInstance* inst, int k);
    void planStructRetTemps();
    int structRetBuf(FuncInstance* inst, Expr* e);
    bool needsStructRetCopy(Expr* e);
    void emitStructRetCopy(Expr* e, FuncInstance* inst);
    std::string newLabel(const std::string& prefix);
    int labelCount_ = 0;

    // 表达式
    void emitExpr(Expr* e, FuncInstance* inst);
    void emitAddress(Expr* e, FuncInstance* inst);
    void emitBoolFlag(Expr* e, FuncInstance* inst);
    void emitBinaryOp(BinaryOp op, Type* t, FuncInstance* inst);
    void emitCompare(BinaryOp op, Type* t, FuncInstance* inst);
    void emitBoolNot();   // NOT_U8 + AND 1 → 规范化 0/1
    void coerceOnStack(Type* from, Type* to, FuncInstance* inst);
    void loadThroughAddress(Type* t, FuncInstance* inst);
    void emitAssign(Expr* e, FuncInstance* inst);
    void emitCompoundAssign(Expr* e, FuncInstance* inst);
    void emitIncDec(Expr* e, FuncInstance* inst);
    void emitNew(Expr* e, FuncInstance* inst);
    void emitCallExpr(Expr* e, FuncInstance* inst);
    void emitStaticCall(FuncInstance* callee, std::vector<ExprPtr>& args, FuncInstance* inst);
    void emitIndirectCall(Expr* e, FuncInstance* inst);
    void emitIndirectVariadicCall(Expr* e, FuncInstance* inst);
    void emitVariadicCall(FuncInstance* callee, std::vector<ExprPtr>& args, FuncInstance* inst);
    void emitMethodCall(FuncInstance* callee, Expr* obj, std::vector<ExprPtr>& args, FuncInstance* inst);
    void emitObjectAddress(Expr* obj, FuncInstance* inst);
    void emitDynamicCall(Expr* e, FuncInstance* inst);
    void emitExternCall(Expr* e, FuncInstance* inst);
    void externMemcpy(Expr* e, FuncInstance* inst);
    void externFree(Expr* e, FuncInstance* inst);
    void callHelper(const std::string& name, int argWidth, FuncInstance* inst);
    FuncInstance* helper(const std::string& name);
    int instanceIndex(FuncInstance* fi);
    // 实例指针 → 下标缓存。全量工程有上万函数、上百万次调用点，
    // 每次 std::find 线性扫描会让代码生成变成 O(调用数 × 函数数)（实测 >25 分钟）。
    std::unordered_map<FuncInstance*, int> instanceIndexCache_;
    void rebuildInstanceIndexCache();
    void branchOnFlag(const std::string& lTrue, const std::string& lFalse);
    void jumpTo(const std::string& target);

    // 内建 / ECS
    void emitPrint(Expr* e, FuncInstance* inst);
    void emitEcs(Expr* e, FuncInstance* inst, const std::string& name, const std::string& tmpl);
    void worldAddr(uint64_t off);

    std::vector<std::pair<std::string, std::string>> loopStack_;
    std::map<std::string, std::string> gotoLabels_;   // C 标签 → 字节码标签
    std::set<std::string> definedLabels_;
    void collectLabels(Stmt* s, FuncInstance* inst);
    int bitWidthOfMember(Expr* e);
    int fieldArraySize(Expr* e);   // 数组字段的元素个数（0=非数组）
    std::map<std::string, int> staticOff_;                 // 实例::变量 → 静态块内偏移
    int fntabOff_ = -1;                                    // 函数名表在静态块内偏移（-1=无）
    void layoutFnTable();                                  // 反射：函数名表空间（measure 前）
    void fillFnTable();                                    // 反射：填入入口偏移（assignOffsets 后）
    std::map<int, std::vector<uint8_t>> staticData_;       // 偏移 → 初始字节
    int staticTotal_ = 0;
    void planStatics();
    void pushStaticsBase(FuncInstance* inst);   // 压入 t->statics（线程级静态区基址）  // break, continue
};

} // namespace j8
