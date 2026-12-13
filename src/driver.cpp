// driver.cpp — j8c 命令行入口
//
// 用法:
//   j8c input.j8 [-o out.bc] [-S] [-O0|-O1|-O2] [--no-unroll] [--unroll-limit N]
//              [--ecs-capacity N] [-emit-externs manifest.txt] [-v] [--dump-ast]
//
// 流程: 词法 → 语法 → 语义（协议/泛型/ECS 检查）→ 优化（常量折叠/循环展开/DCE…）
//       → 代码生成（Jadeight 汇编）→ 复用 jadeight_asm 汇编器 → .bc（LE 头，VM 兼容）

#include <fstream>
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
              << "  --aot               提前编译：v3 字节码 → LLVM IR → llc -O3 → 原生可执行文件\n"
              << "  -v / --verbose     详细输出\n"
              << "  --dump-ast         打印 AST\n";
}

// 类型名 → manifest 类型名（ptr 归一化）
static std::string manifestType(const std::string& t) {
    if (!t.empty() && t.back() == '*') return "ptr";
    if (t == "void") return "void";
    return t;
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

int main(int argc, char* argv[]) {
    PhaseTimer timer;
    timer.on = getenv("J8C_PROFILE") != nullptr;
    std::string input, output, externsPath;
    bool verbose = false, dumpAst = false, aot = false;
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
        else if (a == "--aot") aot = true;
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
        else if (a == "-h" || a == "--help") { usage(argv[0]); return 0; }
        else input = a;
    }
    if (input.empty()) { usage(argv[0]); return 1; }

    // 读源码
    timer.tick("args");
    std::ifstream in(input, std::ios::binary);
    if (!in) {
        std::cerr << "j8c: 无法打开 " << input << "\n";
        return 1;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    std::string src = ss.str();

    // 词法
    timer.tick("read");
    Lexer lexer(src);
    auto toks = lexer.tokenize();
    if (!lexer.ok() || Diag::errorCount) {
        std::cerr << "j8c: 词法分析失败\n";
        return 1;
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
    if (output.empty()) {
        size_t dot = input.rfind('.');
        const bool bundleOut = !bundleLibs.empty() || !bundleUrls.empty() || !bundleRequire.empty();
        output = (dot != std::string::npos) ? input.substr(0, dot) : input;
        if (!aot) output += bundleOut ? ".j8x" : ".bc";
    }

    // 提前编译：模块 → LLVM IR → llc -O3 → 目标文件 → 与 j8rt.c 链接成可执行文件
    if (aot) {
        std::cerr << "j8c: 注意：--aot 仍属实验特性（CALL_IND / 原子 / 异常暂不支持，"
                     "见 docs/04 的 AOT 一节）；提交可执行文件前请用 j8run 对照验证。\n";
        jadeight::ModuleImage img;
        img.entryFunc = cg.entryFuncIndex;
        img.funcs = cg.moduleFuncs;
        img.code = bc;
        // 最后一个"函数"是数据段（.FUNC __data），不是代码，AOT 要跳过
        if (!img.funcs.empty() && static_cast<int>(img.funcs.back().offset) == cg.dataStart())
            img.funcs.pop_back();
        std::vector<std::string> extNames;
        for (auto* d : sema.externs) extNames.push_back(d->name);
        std::string ir, aerr;
        if (!j8::emitAotIR(img, extNames, ir, aerr)) {
            std::cerr << "j8c: AOT 失败：" << aerr << "\n";
            return 1;
        }
        const std::string llPath = output + ".ll";
        const std::string objPath = output + ".o";
        {
            std::ofstream out(llPath);
            if (!out) { std::cerr << "j8c: 无法写入 " << llPath << "\n"; return 1; }
            out << ir;
        }
        auto run = [&](const std::string& cmd) {
            if (verbose) std::cerr << "j8c: " << cmd << "\n";
            return std::system(cmd.c_str());
        };
        // 先跑完整 -O3 管线：llc 自带的 -O3 不做 mem2reg/SROA，
        // 帧槽/寄存器的 alloca 会全部留在内存里（性能差 3 倍）。
        const std::string optPath = output + ".opt.ll";
        const std::string llc = "llc-14";
        // 默认跑完整 -O3 管线：llc 自带的 -O3 不做 mem2reg/SROA，
        // 帧槽/寄存器的 alloca 会全部留在内存里（性能差 2.4 倍）。
        // J8C_AOT_NO_OPT=1 可退回仅 llc（对照/缺 opt-14 时）。
        const bool wantOpt = std::getenv("J8C_AOT_NO_OPT") == nullptr;
        const bool optOk = wantOpt && run("opt-14 -opaque-pointers -O3 '" + llPath + "' -o '" + optPath + "'") == 0;
        const std::string inIr = optOk ? optPath : llPath;
        if (run(llc + " -opaque-pointers -relocation-model=pic -O3 -filetype=obj '" + inIr + "' -o '" + objPath + "'") != 0) {
            std::cerr << "j8c: llc-14 失败（需要 llvm-14；IR 保留在 " << llPath << "）\n";
            return 1;
        }
        const std::string rt = std::string(J8_RUNTIME_DIR) + "/j8rt.c";
        if (run("gcc -O2 -s -Wl,--gc-sections -o '" + output + "' '" + objPath + "' '" + rt + "' -lm -ldl") != 0) {
            std::cerr << "j8c: 链接失败（运行时 " << rt << "）\n";
            return 1;
        }
        if (verbose) std::cerr << "j8c: AOT 产物 " << output << "（IR: " << llPath << "）\n";
        std::remove(objPath.c_str());
        if (optOk) std::remove(optPath.c_str());
        return 0;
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

    // extern manifest
    if (!externsPath.empty()) {
        std::ofstream out(externsPath);
        if (!out) { std::cerr << "j8c: 无法写入 " << externsPath << "\n"; return 1; }
        for (Decl* d : sema.externs) {
            out << d->name << ":" << manifestType(d->externRetType) << "(";
            for (size_t i = 0; i < d->externTypes.size(); ++i) {
                if (i) out << ",";
                out << manifestType(d->externTypes[i]);
            }
            out << ")\n";
        }
        out.close();
        if (verbose) std::cout << "外部函数清单: " << externsPath << "\n";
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
