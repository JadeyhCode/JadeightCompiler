// driver.cpp — j8c 命令行入口
//
// 用法:
//   j8c input.j8 [-o out.bc] [-S] [-O0|-O1|-O2] [--no-unroll] [--unroll-limit N]
//              [--ecs-capacity N] [-emit-externs manifest.txt] [-v] [--dump-ast]
//
// 流程: 词法 → 语法 → 语义（协议/泛型/ECS 检查）→ 优化（常量折叠/循环展开/DCE…）
//       → 代码生成（Jadeight 汇编）→ 复用 jadeight_asm 汇编器 → .bc（LE 头，VM 兼容）

#include <fstream>
#include <functional>
#include <map>
#include <iostream>
#include <chrono>
#include <sstream>

#include "aot.h"
#include "bundle.hpp"
#include "jadeight_asm.hpp"
#include "codegen.h"
#include "lexer.h"
#include "optimize.h"
#include "parser.h"
#include "sema.h"

using namespace j8;

static void usage(const char* prog) {
    std::cerr << "用法: " << prog << " input.j8 [选项]\n"
              << "  -o out.bc          输出文件（默认 input.bc）\n"
              << "  -S                 保留生成的 Jadeight 汇编（out.jasm）\n"
              << "  -O0 / -O1 / -O2    优化级别（默认 -O2）\n"
              << "  --no-unroll        禁用循环展开\n"
              << "  --unroll-limit N   全展开迭代上限（默认 8）\n"
              << "  --no-inline        禁用内联（当前版本无内联，保留兼容）\n"
              << "  --ecs-capacity N   ECS 世界实体容量（默认 4096）\n"
              << "  --stack N          覆盖栈大小（字节，默认自动计算）\n"
              << "  -emit-externs f    输出外部函数清单（供 j8run 注册）\n"
              << "  --bundle-lib NAME=TAG:FILE   把某平台的预编译库打进产物（可多次）\n"
              << "  --bundle-url NAME=TAG:URL    库缺失时的下载地址（可多次，TAG 可为 any）\n"
              << "  --bundle-require NAME        运行期必须解析成功的库组（可多次/逗号分隔）\n"
              << "  --aot               提前编译：v3 字节码 → LLVM IR → opt -O3 → llc → 原生可执行文件\n"
              << "  --native            纯编译器模式（等价 --aot + --portable none），直接产出可执行文件\n"
              << "  -target TAG         指定目标平台（别名 --target / --aot-target；如 linux-x86_64）\n"
              << "  -c                  只编译为目标文件 .o，不链接（需配 --native/--aot）\n"
              << "  --emit-lib          编译并归档为静态库 .a（需配 --native/--aot）\n"
              << "  --cpu CPU           传给 llc 的 -mcpu（如 x86-64-v3 / native）\n"
              << "  --threads N         写入产物的 SPMD 线程数（默认读运行期 J8_THREADS，缺省 1）\n"
              << "  --aot-target TAG    为指定平台交叉编译 AOT（可多次；见 #targets 指令）\n"
              << "  --link-stdlib      AOT 链接时强制加入 libj8std.a（默认只在引用 jadure_*/tvg_* extern 时自动加）\n"
              << "  -v / --verbose     详细输出\n"
              << "  --dump-ast         打印 AST\n"
              << "  -g / --debug-info  输出调试信息 <out>.dbg.json（供 j8dbg 使用）\n";
}

// ---------------- 模块级构建指令 ----------------
//   #targets linux-x86_64, windows-x86_64     // 为这些平台各产一份 AOT
//   #portable bc | j8x | none                 // 是否同时产可移植字节码/打包
// 只允许出现在文件开头（可夹杂空行）；处理时用空格覆盖，保持行号不变。
namespace {
struct AotTarget { const char* tag; const char* triple; };
constexpr AotTarget kAotTargets[] = {
    {"linux-x86_64", "x86_64-pc-linux-gnu"},
    {"linux-arm64", "aarch64-linux-gnu"},
    {"windows-x86_64", "x86_64-pc-windows-msvc"},
    {"windows-arm64", "aarch64-pc-windows-msvc"},
    {"macos-arm64", "arm64-apple-macosx11.0.0"},
    {"macos-x86_64", "x86_64-apple-macosx10.15.0"},
};
const char* tripleOf(const std::string& tag) {
    for (auto& t : kAotTargets) if (tag == t.tag) return t.triple;
    return nullptr;
}
std::string hostTag() {
#if defined(_WIN32) && defined(_M_X64)
    return "windows-x86_64";
#elif defined(__APPLE__) && defined(__aarch64__)
    return "macos-arm64";
#elif defined(__APPLE__) && defined(__x86_64__)
    return "macos-x86_64";
#elif defined(__linux__) && defined(__aarch64__)
    return "linux-arm64";
#elif defined(__linux__) && defined(__x86_64__)
    return "linux-x86_64";
#else
    return "linux-x86_64";
#endif
}

std::string trimStr(const std::string& v) {
    size_t a = v.find_first_not_of(" \t\r");
    if (a == std::string::npos) return {};
    size_t z = v.find_last_not_of(" \t\r");
    return v.substr(a, z - a + 1);
}

bool parseModuleDirectives(std::string& src, std::vector<std::string>& targets,
                           std::string& portable, std::string& err) {
    size_t pos = 0;
    while (pos < src.size()) {
        size_t eol = src.find('\n', pos);
        if (eol == std::string::npos) eol = src.size();
        const std::string line = src.substr(pos, eol - pos);
        const std::string t = trimStr(line);
        if (t.empty()) { pos = eol + 1; continue; }
        if (t[0] != '#') break;                 // 指令区结束
        if (t.rfind("#targets", 0) == 0) {
            std::string rest = t.substr(8);
            size_t s2 = 0;
            while (s2 <= rest.size()) {
                size_t c = rest.find(',', s2);
                const std::string one = trimStr(rest.substr(s2, c == std::string::npos ? std::string::npos : c - s2));
                if (!one.empty()) targets.push_back(one);
                if (c == std::string::npos) break;
                s2 = c + 1;
            }
        } else if (t.rfind("#portable", 0) == 0) {
            portable = trimStr(t.substr(9));
        } else if (t.rfind("#define", 0) == 0 || t.rfind("#include", 0) == 0 ||
                   t.rfind("#ifdef", 0) == 0 || t.rfind("#ifndef", 0) == 0 ||
                   t.rfind("#if ", 0) == 0 || t.rfind("#if\t", 0) == 0 ||
                   t.rfind("#elif", 0) == 0 ||
                   t.rfind("#undef", 0) == 0 || t.rfind("#error", 0) == 0 ||
                   t.rfind("#warning", 0) == 0 || t.rfind("#line", 0) == 0 ||
                   t.rfind("#pragma", 0) == 0 ||
                   t.rfind("#else", 0) == 0 || t.rfind("#endif", 0) == 0) {
            // 交给 token 级预处理（preprocessMacros）；#include 会在那里报错
            pos = eol + 1;          // 保留行内容，不覆盖
            continue;
        } else {
            err = "未知的模块指令: " + t;
            return false;
        }
        for (size_t k = pos; k < eol; ++k) src[k] = ' ';   // 覆盖成空格，保留行号
        pos = eol + 1;
    }
    return true;
}
} // namespace

// 类型名 → manifest 类型名（ptr 归一化）
static std::string manifestType(const std::string& t) {
    if (!t.empty() && t.back() == '*') return "ptr";
    if (t == "void") return "void";
    return t;
}

// 把外部函数清单写到 path（-emit-externs 与 .bc 旁的 .externs 侧车文件共用）
static bool writeExternManifest(const std::string& path, const std::vector<Decl*>& externs, bool verbose) {
    std::ofstream out(path);
    if (!out) return false;
    for (Decl* d : externs) {
        out << d->name << ":" << manifestType(d->externRetType) << "(";
        for (size_t i = 0; i < d->externTypes.size(); ++i) {
            if (i) out << ",";
            out << manifestType(d->externTypes[i]);
        }
        out << ")\n";
    }
    out.close();
    if (verbose) std::cout << "外部函数清单: " << path << "\n";
    return true;
}

// J8C_PROFILE=1：把各阶段耗时打到 stderr（性能分析用，不影响产物）
namespace {
struct PhaseTimer {
    using clk = std::chrono::steady_clock;
    bool on = false;
    clk::time_point last = clk::now();
    void tick(const char* what) {
        auto now = clk::now();
        if (on) {
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(now - last).count();
            std::fprintf(stderr, "[j8c] %-12s %6lld us\n", what, static_cast<long long>(us));
        }
        last = now;
    }
};
} // namespace


// 程序中是否有 static 局部（AOT 暂不支持：NEW_ARRAY 的帧槽写在 VM 栈上，与 %frame 不同步）
static bool stmtHasStaticLocal(const Stmt* st) {
    if (!st) return false;
    if (st->kind == StmtKind::VarDecl && st->varDecl && st->varDecl->isStatic) return true;
    for (auto& b : st->body) if (stmtHasStaticLocal(b.get())) return true;
    if (stmtHasStaticLocal(st->single.get())) return true;
    if (stmtHasStaticLocal(st->catchBody.get())) return true;
    for (auto& c : st->cases) if (stmtHasStaticLocal(c.body.get())) return true;
    return stmtHasStaticLocal(st->defaultBody.get());
}

// #if 条件表达式求值器（递归下降：|| && == != < <= > >= + - * / % ! 括号、defined(X)、宏值）
struct CondEval {
    const std::vector<Token>& ts;
    const std::map<std::string, std::string>& macros;
    size_t i = 0;
    CondEval(const std::vector<Token>& t, const std::map<std::string, std::string>& m) : ts(t), macros(m) {}
    bool at(Tok k) const { return i < ts.size() && ts[i].kind == k; }
    Token take() { return ts[i++]; }
    long primary() {
        if (i >= ts.size()) return 0;
        Token t = ts[i];
        if (t.kind == Tok::Int) { take(); return static_cast<long>(t.intVal); }
        if (t.kind == Tok::LParen) {
            take();
            long v = parseOr();
            if (at(Tok::RParen)) take();
            return v;
        }
        if (t.kind == Tok::Ident) {
            take();
            if (t.text == "defined") {
                bool paren = false;
                if (at(Tok::LParen)) { take(); paren = true; }
                std::string nm;
                if (i < ts.size() && ts[i].kind == Tok::Ident) nm = take().text;
                if (paren && at(Tok::RParen)) take();
                return macros.count(nm) ? 1 : 0;
            }
            auto mi = macros.find(t.text);
            if (mi != macros.end()) {
                char* ep = nullptr;
                return static_cast<long>(std::strtol(mi->second.c_str(), &ep, 0));
            }
            return 0;
        }
        take();
        return 0;
    }
    long unary() {
        if (at(Tok::Bang)) { take(); return unary() ? 0 : 1; }
        if (at(Tok::Minus)) { take(); return -unary(); }
        if (at(Tok::Plus)) { take(); return unary(); }
        return primary();
    }
    long parseMul() {
        long v = unary();
        while (at(Tok::Star) || at(Tok::Slash) || at(Tok::Percent)) {
            Tok k = take().kind;
            long r = unary();
            if (k == Tok::Star) v *= r; else if (k == Tok::Slash) v = r ? v / r : 0; else v = r ? v % r : 0;
        }
        return v;
    }
    long parseAdd() {
        long v = parseMul();
        while (at(Tok::Plus) || at(Tok::Minus)) {
            Tok k = take().kind;
            long r = parseMul();
            v = (k == Tok::Plus) ? v + r : v - r;
        }
        return v;
    }
    long parseRel() {
        long v = parseAdd();
        while (at(Tok::Lt) || at(Tok::Gt) || at(Tok::Le) || at(Tok::Ge)) {
            Tok k = take().kind;
            long r = parseAdd();
            v = (k == Tok::Lt) ? (v < r) : (k == Tok::Gt) ? (v > r) : (k == Tok::Le) ? (v <= r) : (v >= r);
        }
        return v;
    }
    long parseEq() {
        long v = parseRel();
        while (at(Tok::EqEq) || at(Tok::BangEq)) {
            Tok k = take().kind;
            long r = parseRel();
            v = (k == Tok::EqEq) ? (v == r) : (v != r);
        }
        return v;
    }
    long parseAnd() {
        long v = parseEq();
        while (at(Tok::AmpAmp)) { take(); long r = parseEq(); v = (v && r) ? 1 : 0; }
        return v;
    }
    long parseOr() {
        long v = parseAnd();
        while (at(Tok::PipePipe)) { take(); long r = parseAnd(); v = (v || r) ? 1 : 0; }
        return v;
    }
};

// ---- 预处理：对象式宏 #define NAME value（token 级展开，字符串/注释里不受影响）----
static bool preprocessMacros(std::vector<Token>& toks, const std::string& baseDir) {
    std::map<std::string, std::string> macros;
    // 函数式宏：名字 → (参数名列表, 宏体)
    std::map<std::string, std::pair<std::vector<std::string>, std::string>> fnMacros;
    std::vector<Token> out;
    std::function<void(const std::string&, std::vector<Token>&, int)> expand = [&](const std::string& text, std::vector<Token>& dst, int depth) {
        if (depth > 32) return;
        Lexer lx(text);
        auto ts = lx.tokenize();
        for (size_t i = 0; i < ts.size(); ++i) {
            Token& t = ts[i];
            if (t.kind == Tok::End) break;
            if (t.kind == Tok::Ident) {
                auto it = macros.find(t.text);
                if (it != macros.end()) { expand(it->second, dst, depth + 1); continue; }
                auto fi = fnMacros.find(t.text);
                if (fi != fnMacros.end() && i + 1 < ts.size() && ts[i + 1].kind == Tok::LParen) {
                    // 解析顶层实参
                    std::vector<std::vector<Token>> args;
                    std::vector<Token> cur;
                    int dep = 0;
                    size_t j = i + 2;
                    bool ok = false;
                    for (; j < ts.size(); ++j) {
                        if (ts[j].kind == Tok::End) break;
                        if (ts[j].kind == Tok::LParen) { ++dep; cur.push_back(ts[j]); continue; }
                        if (ts[j].kind == Tok::RParen) {
                            if (dep == 0) { args.push_back(cur); ok = true; break; }
                            --dep; cur.push_back(ts[j]); continue;
                        }
                        if (ts[j].kind == Tok::Comma && dep == 0) { args.push_back(cur); cur.clear(); continue; }
                        cur.push_back(ts[j]);
                    }
                    if (ok) {
                        const auto& params = fi->second.first;
                        Lexer blx(fi->second.second);
                        auto bts = blx.tokenize();
                        for (auto& bt : bts) {
                            if (bt.kind == Tok::End) break;
                            bool repl = false;
                            if (bt.kind == Tok::Ident) {
                                for (size_t pi = 0; pi < params.size(); ++pi) {
                                    if (params[pi] == bt.text) {
                                        if (pi < args.size()) for (auto& at : args[pi]) dst.push_back(at);
                                        repl = true;
                                        break;
                                    }
                                }
                            }
                            if (!repl) dst.push_back(bt);
                        }
                        i = j;
                        continue;
                    }
                }
            }
            dst.push_back(t);
        }
    };
    // 宏展开（对象宏 + 函数宏，递归）：对任意 token 流工作
    std::function<void(const std::vector<Token>&, std::vector<Token>&, int)> substExpand =
        [&](const std::vector<Token>& in, std::vector<Token>& dst, int depth) {
        if (depth > 16) return;
        for (size_t i = 0; i < in.size(); ++i) {
            const Token& t = in[i];
            if (t.kind == Tok::End) break;
            if (t.kind == Tok::Ident) {
                auto oi = macros.find(t.text);
                if (oi != macros.end()) { expand(oi->second, dst, depth + 1); continue; }
                auto fi = fnMacros.find(t.text);
                if (fi != fnMacros.end() && i + 1 < in.size() && in[i + 1].kind == Tok::LParen) {
                    std::vector<std::vector<Token>> args;
                    std::vector<Token> cur;
                    int dep = 0;
                    size_t j = i + 2;
                    bool ok = false;
                    for (; j < in.size(); ++j) {
                        if (in[j].kind == Tok::End) break;
                        if (in[j].kind == Tok::LParen) { ++dep; cur.push_back(in[j]); continue; }
                        if (in[j].kind == Tok::RParen) {
                            if (dep == 0) { args.push_back(cur); ok = true; break; }
                            --dep; cur.push_back(in[j]); continue;
                        }
                        if (in[j].kind == Tok::Comma && dep == 0) { args.push_back(cur); cur.clear(); continue; }
                        cur.push_back(in[j]);
                    }
                    if (ok) {
                        const auto& params = fi->second.first;
                        Lexer blx(fi->second.second);
                        std::vector<Token> sub;
                        for (auto& bt : blx.tokenize()) {
                            if (bt.kind == Tok::End) break;
                            bool repl = false;
                            if (bt.kind == Tok::Ident) {
                                for (size_t pi = 0; pi < params.size(); ++pi) {
                                    if (params[pi] == bt.text) {
                                        if (pi < args.size()) for (auto& at : args[pi]) sub.push_back(at);
                                        repl = true;
                                        break;
                                    }
                                }
                            }
                            if (!repl) sub.push_back(bt);
                        }
                        substExpand(sub, dst, depth + 1);
                        i = j;
                        continue;
                    }
                }
            }
            dst.push_back(t);
        }
    };

    std::function<bool(std::vector<Token>&, int)> processTokens = [&](std::vector<Token>& ts, int depth) -> bool {
    // 条件编译栈：(活跃, 已见 else)
    std::vector<std::pair<bool, bool>> condStack;
    auto activeNow = [&]() {
        for (auto& c : condStack) if (!c.first) return false;
        return true;
    };
    for (size_t ti = 0; ti < ts.size(); ++ti) {
        Token& t = ts[ti];
        if (t.kind == Tok::End) continue;   // 拼接时不能把内层的 End 带进来
        if (t.kind != Tok::Pragma && !activeNow()) continue;   // 非活跃分支的代码跳过
        if (t.kind == Tok::Pragma) {
            std::string txt = t.text;
            size_t p = txt.find_first_not_of(" \t");
            if (p == std::string::npos) continue;
            txt = txt.substr(p);
            // 条件编译
            auto macroArg = [&](size_t at) {
                size_t q = txt.find_first_not_of(" \t", at);
                if (q == std::string::npos) return std::string();
                size_t e = txt.find_first_of(" \t", q);
                return txt.substr(q, e == std::string::npos ? std::string::npos : e - q);
            };
            // #if 表达式：递归下降求值（常量/defined()/宏值/算术/比较/逻辑/括号）
            auto evalIfExpr = [&](const std::string& expr) -> bool {
                Lexer elx(expr);
                auto ets = elx.tokenize();
                CondEval ce(ets, macros);
                return ce.parseOr() != 0;
            };
            auto outerActive = [&]() {
                for (size_t ci = 0; ci + 1 < condStack.size(); ++ci) if (!condStack[ci].first) return false;
                return true;
            };
            if (txt.rfind("if", 0) == 0 && txt.size() > 2 &&
                (txt[2] == ' ' || txt[2] == '\t' || txt[2] == '!' || txt[2] == '(')) {
                const bool cond = evalIfExpr(txt.substr(2));
                condStack.push_back({outerActive() && cond, cond});
                continue;
            }
            if (txt.rfind("elif", 0) == 0) {
                if (!condStack.empty()) {
                    auto& c = condStack.back();
                    if (c.second) { c.first = false; }          // 前面已有分支命中
                    else {
                        const bool cond = evalIfExpr(txt.substr(4));
                        c.first = outerActive() && cond;
                        c.second = cond;
                    }
                }
                continue;
            }
            if (txt.rfind("ifdef", 0) == 0) {
                const std::string n = macroArg(5);
                const bool cond = macros.count(n) > 0;
                condStack.push_back({outerActive() && cond, cond});
                continue;
            }
            if (txt.rfind("ifndef", 0) == 0) {
                const std::string n = macroArg(6);
                const bool cond = macros.count(n) == 0;
                condStack.push_back({outerActive() && cond, cond});
                continue;
            }
            if (txt.rfind("else", 0) == 0) {
                if (!condStack.empty()) {
                    auto& c = condStack.back();
                    if (c.second) c.first = false;
                    else { c.first = outerActive(); c.second = true; }
                }
                continue;
            }
            if (txt.rfind("endif", 0) == 0) {
                if (!condStack.empty()) condStack.pop_back();
                continue;
            }
            if (txt.rfind("pragma", 0) == 0) { out.push_back(t); continue; }  // #pragma 原样保留
            if (txt.rfind("undef", 0) == 0) {
                size_t q = txt.find_first_not_of(" \t", 5);
                if (q != std::string::npos) {
                    size_t e2 = txt.find_first_of(" \t", q);
                    const std::string nm = txt.substr(q, e2 == std::string::npos ? std::string::npos : e2 - q);
                    macros.erase(nm);
                    fnMacros.erase(nm);
                }
                continue;
            }
            if (txt.rfind("error", 0) == 0 || txt.rfind("warning", 0) == 0) {
                const bool isErr = txt.rfind("error", 0) == 0;
                std::string msg = txt.substr(isErr ? 5 : 7);
                size_t q = msg.find_first_not_of(" \t");
                if (q != std::string::npos) msg = msg.substr(q);
                Diag::error(t.loc, std::string(isErr ? "#error: " : "#warning: ") + msg);
                continue;
            }
            if (txt.rfind("define", 0) != 0 && txt.rfind("include", 0) != 0) continue;   // 其它指令忽略
            if (!activeNow()) continue;   // 非活跃分支：跳过（但条件指令已处理）
        }
        if (t.kind == Tok::Pragma) {
            std::string txt = t.text;
            size_t p = txt.find_first_not_of(" \t");
            if (p == std::string::npos) continue;
            txt = txt.substr(p);
            if (txt.rfind("define", 0) == 0) {
                size_t q = txt.find_first_not_of(" \t", 6);
                if (q == std::string::npos) continue;
                size_t e = txt.find_first_of(" \t(", q);
                const std::string name = txt.substr(q, e == std::string::npos ? std::string::npos : e - q);
                if (e != std::string::npos && txt[e] == '(') {
                    // 函数式宏：#define F(a,b) body
                    const size_t rp = txt.find(')', e);
                    if (rp != std::string::npos) {
                        std::vector<std::string> params;
                        Lexer plx(txt.substr(e + 1, rp - e - 1));
                        for (auto& pt : plx.tokenize()) {
                            if (pt.kind == Tok::Ident) params.push_back(pt.text);
                        }
                        fnMacros[name] = {params, txt.substr(rp + 1)};
                        continue;
                    }
                }
                std::string val = (e == std::string::npos) ? "1" : txt.substr(e);
                size_t v = val.find_first_not_of(" \t");
                val = (v == std::string::npos) ? "1" : val.substr(v);
                macros[name] = val;
                continue;   // 宏定义行本身不进入语法
            }
            if (txt.rfind("include", 0) == 0) {
                // 内置系统头（常见标准头的最小子集）：注入标准定义，不需要真实文件
                {
                    const size_t lt = txt.find('<');
                    const size_t gt = txt.find('>');
                    if (lt != std::string::npos && gt != std::string::npos && gt > lt) {
                        const std::string hdr = txt.substr(lt + 1, gt - lt - 1);
                        static const std::map<std::string, std::string> kBuiltin = {
                            {"stdint.h",
                             "typedef unsigned char uint8_t;\n"
                             "typedef unsigned short uint16_t;\n"
                             "typedef unsigned int uint32_t;\n"
                             "typedef unsigned long long uint64_t;\n"
                             "typedef signed char int8_t;\n"
                             "typedef short int16_t;\n"
                             "typedef int int32_t;\n"
                             "typedef long long int64_t;\n"
                             "typedef uint64_t uintptr_t;\n"
                             "typedef int64_t intptr_t;\n"
                             "#define UINT8_MAX 255\n#define UINT16_MAX 65535\n"
                             "#define UINT32_MAX 4294967295\n#define UINT64_MAX 18446744073709551615\n"
                             "#define INT8_MAX 127\n#define INT16_MAX 32767\n"
                             "#define INT32_MAX 2147483647\n#define INT64_MAX 9223372036854775807\n"
                             "#define INT8_MIN (-127-1)\n#define INT16_MIN (-32767-1)\n"
                             "#define INT32_MIN (-2147483647-1)\n#define INT64_MIN (-9223372036854775807-1)\n"},
                            {"stdbool.h", "#define true 1\n#define false 0\n"},
                            {"stddef.h",
                             "typedef unsigned long long size_t;\n"
                             "typedef long long ptrdiff_t;\n"
                             "#define NULL 0\n#define offsetof(T, m) 0\n"},
                            {"stdlib.h",
                             "extern ptr malloc(u64 size);\n"
                             "extern ptr calloc(u64 n, u64 size);\n"
                             "extern ptr realloc(ptr p, u64 size);\n"
                             "extern void free(u64 p);\n"
                             "extern int abs(int x);\n"
                             "extern long labs(long x);\n"
                             "extern int atoi(ptr s);\n"
                             "extern void exit(int code);\n"},
                            {"string.h",
                             "extern u64 strlen(ptr s);\n"
                             "extern u64 strnlen(ptr s, u64 n);\n"
                             "extern ptr memcpy(ptr d, ptr s, u64 n);\n"
                             "extern ptr memmove(ptr d, ptr s, u64 n);\n"
                             "extern ptr memset(ptr d, int c, u64 n);\n"
                             "extern int strcmp(ptr a, ptr b);\n"
                             "extern int strncmp(ptr a, ptr b, u64 n);\n"
                             "extern int memcmp(ptr a, ptr b, u64 n);\n"
                             "extern ptr strcpy(ptr d, ptr s);\n"
                             "extern ptr strncpy(ptr d, ptr s, u64 n);\n"
                             "extern ptr strcat(ptr d, ptr s);\n"
                             "extern ptr strchr(ptr s, int c);\n"
                             "extern ptr strstr(ptr h, ptr n);\n"
                             "extern int toupper(int c);\n"
                             "extern int tolower(int c);\n"
                             "extern int isalpha(int c);\n"
                             "extern int isdigit(int c);\n"
                             "extern int isspace(int c);\n"},
                            {"stdio.h",
                             "extern int puts(ptr s);\n"
                             "extern int putchar(int c);\n"
                             "extern int fflush(ptr p);\n"},
                            {"jadure.h",
                             "// Jadeight 标准库：Jadure v2 图像编解码器（FFI 绑定，实现见 libj8std）\n"
                             "extern ptr jadure_encode_raster(ptr rgb, i32 width, i32 height, u64 stride, ptr out_len);\n"
                             "extern ptr jadure_decode_argb(ptr data, u64 size, ptr out_w, ptr out_h);\n"
                             "extern i32 jadure_is_jadure(ptr data, u64 size);\n"
                             "extern ptr jadure_image_new(i32 width, i32 height, u32 background_argb);\n"
                             "extern void jadure_image_free(ptr image);\n"
                             "extern void jadure_image_fill_rect(ptr image, i32 x0, i32 y0, i32 width, i32 height, u32 color_argb);\n"
                             "extern void jadure_image_set_pixel(ptr image, i32 x, i32 y, u32 color_argb);\n"
                             "extern void jadure_image_draw_line(ptr image, i32 x0, i32 y0, i32 x1, i32 y1, u32 color_argb);\n"
                             "extern ptr jadure_image_encode(ptr image, ptr out_len);\n"
                             "extern ptr jadure_image_rasterize(ptr image, ptr out_w, ptr out_h);\n"
                             "extern ptr jadure_decode_image(ptr data, u64 size);\n"
                             "extern ptr jadure_last_error();\n"
                             "extern void jadure_free_buffer(ptr p);\n"},
                            {"tvg.h",
                             "// Jadeight 标准库：TinyVG（C 版）矢量渲染器（FFI 绑定，实现见 libj8std）\n"
                             "typedef struct { u8* pixels; u32 width; u32 height; } tvg_image;\n"
                             "#define TVG_OK 0\n#define TVG_ERR_INVALID_DATA 1\n"
                             "#define TVG_ERR_UNSUPPORTED_VERSION 2\n"
                             "#define TVG_ERR_UNSUPPORTED_COLOR_FORMAT 3\n"
                             "#define TVG_ERR_OUT_OF_MEMORY 4\n"
                             "extern i32 tvg_render(ptr data, u64 len, u32 width, u32 height, u32 super_scale, ptr out);\n"
                             "extern void tvg_image_free(ptr image);\n"},
                            {"reflect.h",
                             "typedef unsigned long long (*j8_fn1)(unsigned long long);\n"
                             "typedef unsigned long long (*j8_fn2)(unsigned long long, unsigned long long);\n"
                             "typedef unsigned long long (*j8_fn3)(unsigned long long, unsigned long long, unsigned long long);\n"
                             "ptr func_by_name(ptr name) {\n"
                             "  u64 base = __j8_fntab;\n"
                             "  u32 n = *(u32*)base;\n"
                             "  for (u32 i = 0; i < n; i++) {\n"
                             "    ptr e = (ptr)(base + 4 + (u64)i * 8);\n"
                             "    ptr nm = (ptr)(base + (u64)(*(u32*)e));\n"
                             "    ptr a = nm;\n"
                             "    ptr b = name;\n"
                             "    u32 eq = 1;\n"
                             "    for (;;) {\n"
                             "      u8 ca = *(u8*)a;\n"
                             "      u8 cb = *(u8*)b;\n"
                             "      if (ca != cb) { eq = 0; break; }\n"
                             "      if (ca == 0) break;\n"
                             "      a = (ptr)((u64)a + 1);\n"
                             "      b = (ptr)((u64)b + 1);\n"
                             "    }\n"
                             "    if (eq) {\n"
                             "      ptr h = (ptr)malloc(16);\n"
                             "      *(u64*)h = __j8_bcbase + (u64)(*(u32*)(e + 4));\n"
                             "      *(u64*)(h + 8) = 0;\n"
                             "      return h;\n"
                             "    }\n"
                             "  }\n"
                             "  return 0;\n"
                             "}\n"
                             "u64 invoke_dyn1(ptr name, u64 a) { j8_fn1 f = func_by_name(name); if (f == 0) return 0; return f(a); }\n"
                             "u64 invoke_dyn2(ptr name, u64 a, u64 b) { j8_fn2 f = func_by_name(name); if (f == 0) return 0; return f(a, b); }\n"
                             "u64 invoke_dyn3(ptr name, u64 a, u64 b, u64 c) { j8_fn3 f = func_by_name(name); if (f == 0) return 0; return f(a, b, c); }\n"},
                            {"linq.h",
                             "typedef int (*j8_i32fn)(int);\n"
                             "typedef int (*j8_i32bin)(int, int);\n"
                             "typedef unsigned int (*j8_u32fn)(unsigned int);\n"
                             "typedef unsigned int (*j8_u32bin)(unsigned int, unsigned int);\n"
                             "typedef long long (*j8_i64fn)(long long);\n"
                             "typedef long long (*j8_i64bin)(long long, long long);\n"
                             "typedef unsigned long long (*j8_u64fn)(unsigned long long);\n"
                             "typedef unsigned long long (*j8_u64bin)(unsigned long long, unsigned long long);\n"
                             "unsigned int map_i32(int* src, unsigned int n, int* dst, j8_i32fn f) {\n"
                             "  for (unsigned int i = 0; i < n; i++) dst[i] = f(src[i]);\n"
                             "  return n;\n"
                             "}\n"
                             "unsigned int filter_i32(int* src, unsigned int n, int* dst, j8_i32fn p) {\n"
                             "  unsigned int k = 0;\n"
                             "  for (unsigned int i = 0; i < n; i++) if (p(src[i])) dst[k++] = src[i];\n"
                             "  return k;\n"
                             "}\n"
                             "int reduce_i32(int* src, unsigned int n, int init, j8_i32bin f) {\n"
                             "  int acc = init;\n"
                             "  for (unsigned int i = 0; i < n; i++) acc = f(acc, src[i]);\n"
                             "  return acc;\n"
                             "}\n"
                             "unsigned int map_u32(unsigned int* src, unsigned int n, unsigned int* dst, j8_u32fn f) {\n"
                             "  for (unsigned int i = 0; i < n; i++) dst[i] = f(src[i]);\n"
                             "  return n;\n"
                             "}\n"
                             "unsigned int filter_u32(unsigned int* src, unsigned int n, unsigned int* dst, j8_u32fn p) {\n"
                             "  unsigned int k = 0;\n"
                             "  for (unsigned int i = 0; i < n; i++) if (p(src[i])) dst[k++] = src[i];\n"
                             "  return k;\n"
                             "}\n"
                             "unsigned int reduce_u32(unsigned int* src, unsigned int n, unsigned int init, j8_u32bin f) {\n"
                             "  unsigned int acc = init;\n"
                             "  for (unsigned int i = 0; i < n; i++) acc = f(acc, src[i]);\n"
                             "  return acc;\n"
                             "}\n"
                             "unsigned int map_i64(long long* src, unsigned int n, long long* dst, j8_i64fn f) {\n"
                             "  for (unsigned int i = 0; i < n; i++) dst[i] = f(src[i]);\n"
                             "  return n;\n"
                             "}\n"
                             "unsigned int map_u64(unsigned long long* src, unsigned int n, unsigned long long* dst, j8_u64fn f) {\n"
                             "  for (unsigned int i = 0; i < n; i++) dst[i] = f(src[i]);\n"
                             "  return n;\n"
                             "}\n"
                             "unsigned int filter_u64(unsigned long long* src, unsigned int n, unsigned long long* dst, j8_u64fn p) {\n"
                             "  unsigned int k = 0;\n"
                             "  for (unsigned int i = 0; i < n; i++) if (p(src[i])) dst[k++] = src[i];\n"
                             "  return k;\n"
                             "}\n"
                             "unsigned long long reduce_u64(unsigned long long* src, unsigned int n, unsigned long long init, j8_u64bin f) {\n"
                             "  unsigned long long acc = init;\n"
                             "  for (unsigned int i = 0; i < n; i++) acc = f(acc, src[i]);\n"
                             "  return acc;\n"
                             "}\n"},
                            {"limits.h",
                             "#define CHAR_BIT 8\n#define INT_MAX 2147483647\n"
                             "#define INT_MIN (-2147483647-1)\n#define UINT_MAX 4294967295\n"
                             "#define LONG_MAX 9223372036854775807\n"
                             "#define LONG_MIN (-9223372036854775807-1)\n"},
                            {"j8test.h",
                             "extern void exit(int code);\n"
                             "extern int strcmp(ptr a, ptr b);\n"
                             "void j8_test_begin(ptr suite) {\n"
                             "  printf(\"j8test: BEGIN %s\\n\", (char*)suite);\n"
                             "}\n"
                             "void j8_test_end(ptr suite) {\n"
                             "  printf(\"j8test: PASS %s\\n\", (char*)suite);\n"
                             "}\n"
                             "void j8_assert_true(u32 cond, ptr name) {\n"
                             "  if (cond == 0) {\n"
                             "    printf(\"j8test: FAIL %s: expected true, got false\\n\", (char*)name);\n"
                             "    exit(1);\n"
                             "  }\n"
                             "}\n"
                             "void j8_assert_false(u32 cond, ptr name) {\n"
                             "  if (cond != 0) {\n"
                             "    printf(\"j8test: FAIL %s: expected false, got true\\n\", (char*)name);\n"
                             "    exit(1);\n"
                             "  }\n"
                             "}\n"
                             "void j8_assert_eq_u64(u64 actual, u64 expected, ptr name) {\n"
                             "  if (actual != expected) {\n"
                             "    printf(\"j8test: FAIL %s: expected %llu, got %llu\\n\", (char*)name, expected, actual);\n"
                             "    exit(1);\n"
                             "  }\n"
                             "}\n"
                             "void j8_assert_ne_u64(u64 actual, u64 notExpected, ptr name) {\n"
                             "  if (actual == notExpected) {\n"
                             "    printf(\"j8test: FAIL %s: expected != %llu, got %llu\\n\", (char*)name, notExpected, actual);\n"
                             "    exit(1);\n"
                             "  }\n"
                             "}\n"
                             "void j8_assert_eq_i64(i64 actual, i64 expected, ptr name) {\n"
                             "  if (actual != expected) {\n"
                             "    printf(\"j8test: FAIL %s: expected %lld, got %lld\\n\", (char*)name, expected, actual);\n"
                             "    exit(1);\n"
                             "  }\n"
                             "}\n"
                             "void j8_assert_eq_f64(f64 actual, f64 expected, ptr name) {\n"
                             "  if (actual != expected) {\n"
                             "    printf(\"j8test: FAIL %s: expected %.6f, got %.6f\\n\", (char*)name, expected, actual);\n"
                             "    exit(1);\n"
                             "  }\n"
                             "}\n"
                             "void j8_assert_eq_str(ptr actual, ptr expected, ptr name) {\n"
                             "  if (strcmp(actual, expected) != 0) {\n"
                             "    printf(\"j8test: FAIL %s: expected %s, got %s\\n\", (char*)name, (char*)expected, (char*)actual);\n"
                             "    exit(1);\n"
                             "  }\n"
                             "}\n"},
                        };
                        auto bi = kBuiltin.find(hdr);
                        if (bi != kBuiltin.end()) {
                            Lexer lx2(bi->second);
                            auto sub2 = lx2.tokenize();
                            if (!lx2.ok()) { Diag::error(t.loc, "内置头注入失败: " + hdr); return false; }
                            if (!processTokens(sub2, depth + 1)) return false;
                            continue;
                        }
                        Diag::error(t.loc, "系统头 <" + hdr + "> 暂不支持（仅内置 stdint/stdbool/stddef/limits 的最小子集）");
                        return false;
                    }
                }
                // #include "本地文件"：相对主输入目录读入并递归处理
                size_t q1 = txt.find('"');
                size_t q2 = txt.rfind('"');
                if (q1 == std::string::npos || q2 <= q1) {
                    Diag::error(t.loc, "#include 仅支持 \"本地文件\" 或内置系统头");
                    return false;
                }
                if (depth > 16) { Diag::error(t.loc, "#include 嵌套过深"); return false; }
                std::string inc = txt.substr(q1 + 1, q2 - q1 - 1);
                std::string path = (!inc.empty() && inc[0] == '/') ? inc : (baseDir.empty() ? inc : baseDir + "/" + inc);
                std::ifstream f(path, std::ios::binary);
                if (!f) { Diag::error(t.loc, "无法打开 #include 文件: " + path); return false; }
                std::string src((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                // 被包含文件注册为独立 fileId：诊断与调试行号才能指回真实文件
                int incFileId = static_cast<int>(Diag::sourceFiles.size());
                Diag::sourceFiles.push_back(path);
                Lexer lx(src, incFileId);
                auto sub = lx.tokenize();
                if (!lx.ok()) { Diag::error(t.loc, "#include 文件词法分析失败: " + path); return false; }
                if (!processTokens(sub, depth + 1)) return false;   // 递归处理会直接写入 out
                continue;
            }
            out.push_back(t);   // 其他 #pragma 等原样保留
            continue;
        }
        if (t.kind == Tok::Ident) {
            auto fi = fnMacros.find(t.text);
            if (fi != fnMacros.end() && ti + 1 < ts.size() && ts[ti + 1].kind == Tok::LParen) {
                std::vector<Token> seg;
                int dep2 = 0;
                size_t stop = ti;
                for (size_t j = ti; j < ts.size(); ++j) {
                    seg.push_back(ts[j]);
                    if (ts[j].kind == Tok::LParen) ++dep2;
                    else if (ts[j].kind == Tok::RParen) { --dep2; if (dep2 == 0) { stop = j; break; } }
                }
                substExpand(seg, out, 0);
                ti = stop;
                continue;
            }
            auto oi = macros.find(t.text);
            if (oi != macros.end()) { expand(oi->second, out, 0); continue; }
        }
        out.push_back(t);
    }
    return true;
    };
    if (!processTokens(toks, 0)) return false;
    { Token end; end.kind = Tok::End; if (!out.empty()) end.loc = out.back().loc; out.push_back(end); }
    toks = std::move(out);
    if (std::getenv("J8C_DEBUG_MACRO")) {
        std::fprintf(stderr, "[macro] defined %zu:", macros.size());
        for (auto& kv : macros) std::fprintf(stderr, " %s=%s", kv.first.c_str(), kv.second.c_str());
        std::fprintf(stderr, " | tokens=%zu\n", toks.size());
    }
    return true;
}

int main(int argc, char* argv[]) {
    PhaseTimer timer;
    timer.on = getenv("J8C_PROFILE") != nullptr;
    std::string input, output, externsPath;
    std::vector<std::string> inputs;
    bool dumpIndex = false;
    std::string findRefsName;
    std::string renameOld, renameNew;
    bool renameWrite = false;
    bool verbose = false, dumpAst = false, aot = false, forceStdlib = false;
    bool nativeMode = false, compileOnly = false, emitLib = false;
    std::string cpuOverride;
    int threadsOpt = 0;
    std::vector<std::string> aotTargetsCmd;
    std::vector<jadeight::BundleLib> bundleLibs;
    std::vector<jadeight::BundleUrl> bundleUrls;
    std::vector<std::string> bundleRequire;

    // NAME=TAG:VALUE
    auto splitSpec = [](const std::string& s, std::string& name, std::string& tag, std::string& val) {
        size_t eq = s.find('=');
        if (eq == std::string::npos) return false;
        name = s.substr(0, eq);
        std::string rest = s.substr(eq + 1);
        size_t colon = rest.find(':');
        if (colon == std::string::npos) return false;
        tag = rest.substr(0, colon);
        val = rest.substr(colon + 1);
        return !name.empty() && !tag.empty() && !val.empty();
    };

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-o" && i + 1 < argc) output = argv[++i];
        else if (a == "-S") gOpts.emitAsm = true;
        else if (a == "-O0") gOpts.optLevel = 0;
        else if (a == "-O1") gOpts.optLevel = 1;
        else if (a == "-O2") gOpts.optLevel = 2;
        else if (a == "--no-unroll") gOpts.noUnroll = true;
        else if (a == "--no-inline") gOpts.noInline = true;
        else if (a == "--unroll-limit" && i + 1 < argc) gOpts.unrollLimit = std::atoi(argv[++i]);
        else if (a == "--ecs-capacity" && i + 1 < argc) gOpts.ecsCapacity = std::atoi(argv[++i]);
        else if (a == "--stack" && i + 1 < argc) gOpts.stackSize = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "-emit-externs" && i + 1 < argc) externsPath = argv[++i];
        else if (a == "-v" || a == "--verbose") verbose = true;
        else if (a == "--dump-ast") dumpAst = true;
        else if (a == "-g" || a == "--debug-info") gOpts.debugInfo = true;
        else if (a == "--aot") aot = true;
        else if (a == "--native") { aot = true; nativeMode = true; }
        else if (a == "-c") compileOnly = true;
        else if (a == "--emit-lib") emitLib = true;
        else if (a == "--threads" && i + 1 < argc) threadsOpt = std::atoi(argv[++i]);
        else if (a == "--cpu" && i + 1 < argc) cpuOverride = argv[++i];
        else if ((a == "-target" || a == "--target") && i + 1 < argc) aotTargetsCmd.push_back(argv[++i]);
        else if (a.rfind("--target=", 0) == 0) aotTargetsCmd.push_back(a.substr(9));
        else if (a == "--link-stdlib") forceStdlib = true;
        else if (a == "--aot-target" && i + 1 < argc) aotTargetsCmd.push_back(argv[++i]);
        else if (a.rfind("--aot-target=", 0) == 0) aotTargetsCmd.push_back(a.substr(13));
        else if (a == "--bundle-lib" && i + 1 < argc) {
            std::string name, tag, path;
            if (!splitSpec(argv[++i], name, tag, path)) { std::cerr << "j8c: --bundle-lib 需要 NAME=TAG:FILE\n"; return 1; }
            std::ifstream lf(path, std::ios::binary);
            if (!lf) { std::cerr << "j8c: 打不开预编译库 " << path << "\n"; return 1; }
            std::stringstream ls; ls << lf.rdbuf();
            jadeight::BundleLib bl;
            bl.name = name; bl.tag = tag;
            size_t slash = path.find_last_of("/\\");
            bl.soname = (slash == std::string::npos) ? path : path.substr(slash + 1);
            const std::string& raw = ls.str();
            bl.data.assign(raw.begin(), raw.end());
            bundleLibs.push_back(std::move(bl));
            gOpts.portableLibs = true;
        }
        else if (a == "--bundle-url" && i + 1 < argc) {
            std::string name, tag, url;
            if (!splitSpec(argv[++i], name, tag, url)) { std::cerr << "j8c: --bundle-url 需要 NAME=TAG:URL\n"; return 1; }
            bundleUrls.push_back(jadeight::BundleUrl{name, tag, url});
            gOpts.portableLibs = true;
        }
        else if (a == "--bundle-require" && i + 1 < argc) {
            std::string v = argv[++i];
            size_t p = 0;
            while (p <= v.size()) {
                size_t c = v.find(',', p);
                std::string one = v.substr(p, c == std::string::npos ? std::string::npos : c - p);
                if (!one.empty()) bundleRequire.push_back(one);
                if (c == std::string::npos) break;
                p = c + 1;
            }
            gOpts.portableLibs = true;
        }
        else if (a == "--dump-index") { dumpIndex = true; }
        else if (a == "--find-refs" && i + 1 < argc) { findRefsName = argv[++i]; }
        else if (a == "--rename" && i + 2 < argc) {
            renameOld = argv[++i];
            renameNew = argv[++i];
            if (renameNew.empty() || renameNew == "-") { std::cerr << "j8c: --rename 需要新名字\n"; return 1; }
        }
        else if (a == "--rename-write") { renameWrite = true; }
        else if (a == "-h" || a == "--help") { usage(argv[0]); return 0; }
        else inputs.push_back(a);
    }
    if (inputs.empty()) { usage(argv[0]); return 1; }
    input = inputs.front();   // 主文件：决定输出名与模块指令

    // 读源码（多文件：逐个词法+预处理，token 流合并后统一语法分析，等价于一个编译单元）
    timer.tick("args");
    std::string src;   // 主文件源码（模块指令用）
    std::vector<Token> toks;
    for (size_t fi2 = 0; fi2 < inputs.size(); ++fi2) {
        std::ifstream in(inputs[fi2], std::ios::binary);
        if (!in) {
            std::cerr << "j8c: 无法打开 " << inputs[fi2] << "\n";
            return 1;
        }
        std::stringstream ss;
        ss << in.rdbuf();
        std::string one = ss.str();
        if (fi2 == 0) src = one;
        Diag::sourceFiles.push_back(inputs[fi2]);
        Lexer lexer(one, static_cast<int>(fi2));
        auto toksOne = lexer.tokenize();
        if (!lexer.ok() || Diag::errorCount) {
            std::cerr << "j8c: 词法分析失败（" << inputs[fi2] << "）\n";
            return 1;
        }
        std::string baseDir;
        {
            const size_t sl = inputs[fi2].find_last_of('/');
            if (sl != std::string::npos) baseDir = inputs[fi2].substr(0, sl);
        }
        if (!preprocessMacros(toksOne, baseDir)) {
            std::cerr << "j8c: 预处理失败（" << inputs[fi2] << "）\n";
            return 1;
        }
        for (auto& tk : toksOne) {
            if (tk.kind == Tok::End) continue;   // 各文件末尾的 End 丢弃，只留最后一个
            toks.push_back(std::move(tk));
        }
    }
    {
        Token endTok;
        endTok.kind = Tok::End;
        if (!toks.empty()) endTok.loc = toks.back().loc;
        toks.push_back(std::move(endTok));
    }

    // 模块级构建指令（#targets / #portable）
    std::vector<std::string> modTargets;
    std::string portable;
    {
        std::string derr;
        if (!parseModuleDirectives(src, modTargets, portable, derr)) {
            std::cerr << "j8c: " << derr << "\n";
            return 1;
        }
        if (!portable.empty() && portable != "bc" && portable != "j8x" && portable != "none") {
            std::cerr << "j8c: #portable 只能是 bc / j8x / none\n";
            return 1;
        }
        for (auto& t : modTargets)
            if (!tripleOf(t)) { std::cerr << "j8c: 未知目标平台 " << t << "\n"; return 1; }
    }

    // 词法（已在上面按文件完成并合并）
    timer.tick("read");

    // 符号索引模式（IDE 基础）：声明索引 + 标识符出现位置（token 级，跨文件）
    if (dumpIndex || !findRefsName.empty() || !renameOld.empty()) {
        auto fileOf = [](int fid) -> std::string {
            if (fid >= 0 && fid < static_cast<int>(Diag::sourceFiles.size())) return Diag::sourceFiles[static_cast<size_t>(fid)];
            return "<builtin>";
        };
        if (!findRefsName.empty()) {
            for (auto& tk : toks) {
                if (tk.kind != Tok::Ident || tk.text != findRefsName) continue;
                std::printf("ref %s:%d:%d %s\n", fileOf(tk.loc.fileId).c_str(), tk.loc.line, tk.loc.col,
                            tk.text.c_str());
            }
        }
        if (dumpIndex) {
            Parser iparser(std::move(toks));
            auto iprog = iparser.parseProgram();
            if (!iparser.ok()) { std::cerr << "j8c: 索引解析失败\n"; return 1; }
            for (auto& d : iprog->decls) {
                const char* kind = "decl";
                switch (d->kind) {
                    case DeclKind::Function: kind = "func"; break;
                    case DeclKind::Struct: kind = d->isUnion ? "union" : "struct"; break;
                    case DeclKind::Protocol: kind = "protocol"; break;
                    case DeclKind::Impl: kind = "impl"; break;
                    case DeclKind::Component: kind = "component"; break;
                    case DeclKind::System: kind = "system"; break;
                    case DeclKind::Extern: kind = "extern"; break;
                    case DeclKind::Var: kind = "var"; break;
                    default: break;
                }
                std::printf("def %s:%d:%d %s %s", fileOf(d->loc.fileId).c_str(), d->loc.line, d->loc.col,
                            kind, d->name.c_str());
                if (!d->retTypeName.empty()) std::printf(" : %s", d->retTypeName.c_str());
                std::printf("\n");
            }
        }
        if (!renameOld.empty()) {
            // 标识符级别的重命名（跳过字符串/注释——它们不在 token 流里）
            struct Edit { size_t start; size_t len; int line, col; };
            std::map<int, std::vector<Edit>> perFile;
            for (auto& tk : toks) {
                if (tk.kind != Tok::Ident || tk.text != renameOld) continue;
                perFile[tk.loc.fileId].push_back({0, renameOld.size(), tk.loc.line, tk.loc.col});
            }
            size_t total = 0;
            for (auto& [fid, edits] : perFile) {
                const std::string& path = (fid >= 0 && fid < static_cast<int>(Diag::sourceFiles.size()))
                                              ? Diag::sourceFiles[static_cast<size_t>(fid)] : std::string();
                if (path.empty()) continue;
                std::ifstream fin(path, std::ios::binary);
                if (!fin) { std::cerr << "j8c: 无法读取 " << path << "\n"; continue; }
                std::stringstream buf;
                buf << fin.rdbuf();
                std::string text = buf.str();
                std::vector<size_t> lineStart{0};
                for (size_t k = 0; k < text.size(); ++k)
                    if (text[k] == '\n') lineStart.push_back(k + 1);
                std::vector<std::pair<size_t, size_t>> repl;   // (offset, len)
                for (auto& ed : edits) {
                    if (ed.line <= 0 || static_cast<size_t>(ed.line) > lineStart.size()) continue;
                    const size_t off = lineStart[static_cast<size_t>(ed.line - 1)] + static_cast<size_t>(ed.col - 1);
                    if (off + ed.len > text.size()) continue;
                    if (text.compare(off, ed.len, renameOld) != 0) continue;   // 位置校验
                    repl.push_back({off, ed.len});
                    std::printf("%s %s:%d:%d\n", renameWrite ? "rename" : "would-rename",
                                path.c_str(), ed.line, ed.col);
                }
                total += repl.size();
                if (renameWrite && !repl.empty()) {
                    std::sort(repl.begin(), repl.end(), [](auto& x, auto& y) { return x.first > y.first; });
                    for (auto& r : repl) text.replace(r.first, r.second, renameNew);
                    std::ofstream fout(path, std::ios::binary);
                    fout << text;
                }
            }
            std::printf("%s %zu 处\n", renameWrite ? "renamed" : "total", total);
        }
        return 0;
    }

    // 语法
    timer.tick("lex");
    Parser parser(std::move(toks));
    std::unique_ptr<Program> prog = parser.parseProgram();
    if (!parser.ok() || Diag::errorCount) {
        std::cerr << "j8c: 语法分析失败\n";
        return 1;
    }
    if (dumpAst) {
        for (auto& d : prog->decls) {
            std::cout << "decl: " << d->name << " (kind=" << static_cast<int>(d->kind) << ")\n";
        }
    }

    // 语义
    timer.tick("parse");
    Sema sema(prog.get());
    sema.fnPtrTypeNames = parser.fnPtrNames();
    sema.fnTypes = parser.fnTypesCopy();
    if (!sema.run()) {
        std::cerr << "j8c: 语义分析失败\n";
        return 1;
    }

    // 优化
    timer.tick("sema");
    Optimizer opt(&sema, gOpts);
    opt.run(sema.instances);
    timer.tick("optimize");

    // 代码生成
    CodeGen cg(&sema, gOpts);
    std::string asmText;
    std::vector<uint8_t> bc;
    uint32_t argSize, retSize, entry;
    if (!cg.generate(asmText, bc, argSize, retSize, entry)) {
        std::cerr << "j8c: 代码生成失败\n";
        return 1;
    }

    timer.tick("codegen");
    // ---------------- 产物布局 ----------------
    std::string stem = input;
    { size_t dot = stem.rfind('.'); if (dot != std::string::npos) stem = stem.substr(0, dot); }
    std::vector<std::string> targets = modTargets;
    for (auto& t : aotTargetsCmd) targets.push_back(t);
    for (auto& t : targets)
        if (!tripleOf(t)) { std::cerr << "j8c: 未知目标平台 " << t << "\n"; return 1; }
    const bool bundleCfg = !bundleLibs.empty() || !bundleUrls.empty() || !bundleRequire.empty();
    const bool explicitTargets = !targets.empty();
    const bool wantAot = aot || explicitTargets;
    const bool bundleOut = bundleCfg || portable == "j8x";
    // --native 是纯编译器模式：不写 .bc/.j8x，即使源码里写了 #portable bc/j8x
    const bool writePortable = nativeMode ? false
                             : (portable == "bc" || portable == "j8x") ? true
                             : (portable == "none") ? false
                             : !wantAot;
    const std::string baseOut = output.empty() ? stem : output;
    const std::string bcOut = output.empty() ? (stem + (bundleOut ? ".j8x" : ".bc")) : output;

    if (wantAot) {
        if (!nativeMode)
            std::cerr << "j8c: 注意：--aot 仍属实验特性（跨平台链接依赖目标工具链；"
                         "见 docs/04 的 AOT 一节）；提交可执行文件前请用 j8run 对照验证。\n";
        jadeight::ModuleImage img;
        img.entryFunc = cg.entryFuncIndex;
        img.funcs = cg.moduleFuncs;
        img.code = bc;
        // 最后一个"函数"是数据段（.FUNC __data），不是代码，AOT 要跳过
        if (!img.funcs.empty() && static_cast<int>(img.funcs.back().offset) == cg.dataStart())
            img.funcs.pop_back();
        // 是否用到 DL_REG/DL_CALL：用到才链接 j8rt_ffi.c 与 -lffi（其余产物不依赖 libffi）
        bool usesDynFfi = false;
        for (const auto& ff : img.funcs) {
            for (uint32_t at = ff.offset; at < ff.offset + ff.size;) {
                const uint8_t* q = img.code.data() + at;
                const uint32_t ln = jadeight::instrLen(q);
                if (ln == 0) break;
                if (q[0] == jadeight::OP_DL_REG || q[0] == jadeight::OP_DL_CALL) usesDynFfi = true;
                at += ln;
            }
        }
        std::vector<std::string> extNames;
        bool usesStdlib = false;
        for (auto* d : sema.externs) {
            extNames.push_back(d->name);
            if (d->name.rfind("jadure_", 0) == 0 || d->name.rfind("tvg_", 0) == 0) usesStdlib = true;
        }
        auto run = [&](const std::string& cmd) {
            if (verbose) std::cerr << "j8c: " << cmd << "\n";
            return std::system(cmd.c_str());
        };
        const std::string host = hostTag();
        std::vector<std::pair<std::string, std::string>> jobs;   // tag, triple
        if (explicitTargets) {
            for (auto& t : targets) jobs.emplace_back(t, tripleOf(t));
        } else {
            jobs.emplace_back(host, tripleOf(host));
        }
        bool failed = false;
        for (auto& job : jobs) {
            const std::string& tag = job.first;
            const std::string& triple = job.second;
            // 单目标：-o 直接命名（gcc 习惯，无论本机/交叉）；多目标才加 -TAG 后缀
            const bool singleTarget = explicitTargets && jobs.size() == 1;
            const std::string outPath = (explicitTargets && !singleTarget) ? (baseOut + "-" + tag) : baseOut;
            std::string ir, aerr;
            std::vector<std::vector<j8::AotArrayInfo>> arrayRegions;
            for (auto* inst : sema.instances) {
                std::vector<j8::AotArrayInfo> regs;
                for (auto& [vid, vs] : inst->slots) {
                    if (vs.isArray && !vs.isStatic && vs.width > 0 && !vs.isFnPtr) {
                        j8::AotArrayInfo ai;
                        ai.offset = static_cast<long>(vs.offset);
                        ai.width = static_cast<long>(vs.width);
                        ai.elemW = (vs.type && vs.type->pointee) ? typeWidth(vs.type->pointee) : 0;
                        regs.push_back(ai);
                    }
                }
                arrayRegions.push_back(std::move(regs));
            }
            std::vector<std::pair<std::string, std::pair<std::string, std::vector<std::string>>>> extSigs;
            for (auto* d : sema.externs) extSigs.push_back({d->name, {d->externRetType, d->externTypes}});
            if (!j8::emitAotIR(img, extNames, triple, ir, aerr, &arrayRegions, &extSigs, threadsOpt)) {
                std::cerr << "j8c: AOT(" << tag << ") 失败：" << aerr << "\n";
                failed = true;
                continue;
            }
            const std::string llPath = outPath + ".ll";
            const std::string objPath = outPath + ".o";
            {
                std::ofstream out(llPath);
                if (!out) { std::cerr << "j8c: 无法写入 " << llPath << "\n"; failed = true; continue; }
                out << ir;
            }
            // 完整 -O3 管线：llc 自带的 -O3 不做 mem2reg/SROA
            const std::string optPath = outPath + ".opt.ll";
            const char* llcEnv = std::getenv("J8C_AOT_LLC");
            const std::string llc = (llcEnv && *llcEnv) ? llcEnv : "llc-14";
            const char* optEnv = std::getenv("J8C_AOT_OPT");
            const std::string opt = (optEnv && *optEnv) ? optEnv : "opt-14";
            // 可选：按本机微架构生成（与 C 的 -march=native 对照；默认关，保证产物可移植）
            std::string nativeFlag;
            if (!cpuOverride.empty()) nativeFlag = " -mcpu=" + cpuOverride;
            else if (std::getenv("J8C_AOT_NATIVE")) nativeFlag = " -mcpu=native";
            const bool wantOpt = std::getenv("J8C_AOT_NO_OPT") == nullptr && gOpts.optLevel > 0;
            // opt 失败（含 LLVM 自身崩溃）时回退到原始 IR；崩溃输出静默
            const bool optOk = wantOpt && run(opt + " -opaque-pointers -O3 '" + llPath + "' -o '" + optPath + "' 2>/dev/null") == 0;
            const std::string inIr = optOk ? optPath : llPath;
            if (run(llc + nativeFlag + " -opaque-pointers -relocation-model=pic -O3 -filetype=obj '" + inIr + "' -o '" + objPath + "'") != 0) {
                std::cerr << "j8c: " << llc << " 失败（需要 llvm-14；IR 保留在 " << llPath << "）\n";
                failed = true;
                continue;
            }
            if (compileOnly) {
                if (verbose) std::cerr << "j8c: AOT 目标文件 " << objPath << "（" << tag << "）\n";
                if (optOk) std::remove(optPath.c_str());
                continue;
            }
            if (emitLib) {
                const char* arEnv = std::getenv("J8C_AOT_AR");
                const std::string ar = (arEnv && *arEnv) ? arEnv : "ar";
                const std::string libPath = outPath + ".a";
                std::remove(libPath.c_str());
                if (run(ar + " rcs '" + libPath + "' '" + objPath + "'") != 0) {
                    std::cerr << "j8c: 静态库归档失败（" << ar << "）\n";
                    failed = true;
                    continue;
                }
                std::remove(objPath.c_str());
                if (optOk) std::remove(optPath.c_str());
                if (verbose) std::cerr << "j8c: AOT 静态库 " << libPath << "（" << tag << "）\n";
                continue;
            }
            const char* ccEnvEarly = std::getenv("J8C_AOT_CC");
            const bool haveCrossCC = ccEnvEarly && *ccEnvEarly;
            if (tag != host && !haveCrossCC) {
                std::cerr << "j8c: 目标 " << tag << " 需要交叉工具链（可用 J8C_AOT_CC 指定）；已生成目标文件 "
                          << objPath << "（IR: " << llPath << "），未链接\n";
                if (optOk) std::remove(optPath.c_str());
                continue;
            }
            const std::string rt = std::string(J8_RUNTIME_DIR) + "/j8rt.c";
            const char* strip = std::getenv("J8C_AOT_SYM") ? "" : "-s ";
            // 用到标准库 FFI（<jadure.h>/<tvg.h>）时链接 libj8std.a（Jadure 是 C++ + zlib）
            std::string stdLink;
            if (usesStdlib || forceStdlib) {
                std::ifstream chk(J8_STDLIB_A, std::ios::binary);
                if (chk.good()) stdLink = std::string(" '") + J8_STDLIB_A + "' -lstdc++ -lz";
                else std::cerr << "j8c: 警告：找不到标准库 " << J8_STDLIB_A << "（请先构建 j8std_static）\n";
            }
            const char* ccEnv = std::getenv("J8C_AOT_CC");
            const std::string cc = (ccEnv && *ccEnv) ? ccEnv : "gcc";
            if (tag != host)
                std::cerr << "j8c: 交叉链接 " << tag << " 使用 J8C_AOT_CC=" << cc << "\n";
            std::string ffiSrc, ffiLib;
            if (usesDynFfi) {
                ffiSrc = " '" + std::string(J8_RUNTIME_DIR) + "/j8rt_ffi.c'";
                ffiLib = " -lffi";
            }
            if (run(cc + " -O2 " + strip + "-Wl,--gc-sections -o '" + outPath + "' '" + objPath + "' '" + rt + "'" + ffiSrc + stdLink + " -lm -ldl -pthread" + ffiLib) != 0) {
                std::cerr << "j8c: 链接失败（运行时 " << rt << "）\n";
                failed = true;
                continue;
            }
            std::remove(objPath.c_str());
            if (optOk) std::remove(optPath.c_str());
            if (verbose) std::cerr << "j8c: AOT 产物 " << outPath << "（" << tag << "，IR: " << llPath << "）\n";
        }
        // -S：AOT 模式下也保留 Jadeight 汇编文本（.jasm）
        if (gOpts.emitAsm) {
            std::string asmPath = baseOut;
            const size_t dot = asmPath.rfind('.');
            if (dot != std::string::npos) asmPath = asmPath.substr(0, dot);
            asmPath += ".jasm";
            std::ofstream out(asmPath);
            if (out) out << asmText;
            if (verbose) std::cerr << "j8c: 汇编文本: " << asmPath << "\n";
        }
        if (!writePortable) return failed ? 1 : 0;
        output = bcOut;   // 继续写可移植产物
    } else if (!writePortable) {
        std::cerr << "j8c: #portable none 且没有 AOT 目标：不会产出任何文件\n";
        return 1;
    } else if (output.empty()) {
        output = bcOut;
    }

    // 写 .bc —— ISA v4 模块格式（magic "J3BC"：函数目录 + 连续码流）
    {
        jadeight::ModuleImage img;
        img.entryFunc = cg.entryFuncIndex;
        img.funcs = cg.moduleFuncs;
        img.code = bc;
        std::vector<uint8_t> bytes;
        if (!bundleLibs.empty() || !bundleUrls.empty() || !bundleRequire.empty()) {
            // 可移植产物：模块 + 多平台库 + 下载地址
            jadeight::BundleImage bundle;
            bundle.module = img.serialize();
            bundle.libs = bundleLibs;
            bundle.urls = bundleUrls;
            bundle.require = bundleRequire;
            if (bundle.require.empty()) {
                auto addReq = [&](const std::string& n) {
                    for (const auto& r : bundle.require) if (r == n) return;
                    bundle.require.push_back(n);
                };
                for (const auto& l : bundleLibs) addReq(l.name);
                for (const auto& u : bundleUrls) addReq(u.name);
            }
            bytes = bundle.serialize();
            if (verbose)
                std::cerr << "j8c: 可移植产物 " << bundle.libs.size() << " 个预编译库 / "
                          << bundle.urls.size() << " 个下载地址 / " << bundle.require.size()
                          << " 个必需库组，共 " << bytes.size() << " 字节\n";
        } else {
            bytes = img.serialize();
        }
        std::ofstream out(output, std::ios::binary);
        if (!out) { std::cerr << "j8c: 无法写入 " << output << "\n"; return 1; }
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.close();
        // 侧车外部函数清单：j8run/jadeightc 在未显式给 --externs 时自动读取，
        // 让 FFI 库（含标准库 <jadure.h>/<tvg.h>）开箱可用；-emit-externs 仍可另存一份。
        writeExternManifest(output + ".externs", sema.externs, false);
        if (verbose)
            std::cerr << "j8c: v3 模块 " << img.funcs.size() << " 个函数，入口 #" << img.entryFunc
                      << "，码流 " << bc.size() << " 字节\n";
    }

    // -S：保留汇编
    timer.tick("write");
    if (gOpts.emitAsm) {
        std::string asmPath = output;
        size_t dot = asmPath.rfind('.');
        if (dot != std::string::npos) asmPath = asmPath.substr(0, dot);
        asmPath += ".jasm";
        std::ofstream out(asmPath);
        if (out) out << asmText;
        if (verbose) std::cout << "汇编文本: " << asmPath << "\n";
    }

    // -g：调试信息 sidecar（j8dbg 用）
    if (gOpts.debugInfo) {
        const std::string dbgPath = output + ".dbg.json";
        std::ofstream dout(dbgPath);
        if (!dout) {
            std::cerr << "j8c: 无法写入调试信息 " << dbgPath << "\n";
            return 1;
        }
        dout << cg.debugInfoJson(output);
        dout.close();
        if (!dout) {
            std::cerr << "j8c: 写入调试信息失败 " << dbgPath << "\n";
            return 1;
        }
        if (verbose) std::cerr << "j8c: 调试信息 " << dbgPath << "\n";
    }

    // extern manifest
    if (!externsPath.empty()) {
        if (!writeExternManifest(externsPath, sema.externs, verbose)) {
            std::cerr << "j8c: 无法写入 " << externsPath << "\n";
            return 1;
        }
    }

    if (verbose) {
        std::cout << "j8c: 编译成功\n";
        std::cout << "  输出: " << output << " (" << (12 + bc.size()) << " 字节, entry=" << entry << ")\n";
        std::cout << "  函数实例: " << sema.instances.size() << "\n";
        std::cout << "  栈大小: " << cg.stackSizeForDisplay() << " 字节\n";
        std::cout << "  警告: " << Diag::warningCount << "\n";
    }
    return 0;
}
