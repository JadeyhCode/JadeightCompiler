// parser.h — J8 语法分析器
#pragma once

#include <map>
#include <set>
#include <vector>

#include "ast.h"
#include "lexer.h"

namespace j8 {

class Parser {
public:
    explicit Parser(std::vector<Token> toks) : toks_(std::move(toks)) {}

    std::unique_ptr<Program> parseProgram();
    bool ok() const { return ok_; }

private:
    std::vector<Token> toks_;
    size_t pos_ = 0;
    std::map<std::string, std::string> typedefs_;   // typedef 别名（C 兼容）
    std::map<std::string, long long> enumConsts_;   // enum 常量（C 兼容）
    bool ok_ = true;

    const Token& peek(size_t off = 0) const;
    const Token& next();
    bool at(Tok k, size_t off = 0) const;
    bool accept(Tok k);
    bool expect(Tok k, const char* what);
    bool isTypeToken(const Token& t) const;

    // 声明
    DeclPtr parseFunctionOrDecl();
    StmtPtr parseSwitch();
    DeclPtr parseStruct(bool isUnion = false);
    DeclPtr parseProtocol();
    DeclPtr parseImpl();
    DeclPtr parseComponent();
    DeclPtr parseSystem();
    DeclPtr parseExtern();
    bool parseParamList(std::vector<Param>& out, bool& hasThis, bool* isVariadic = nullptr);
    bool parseTypeName(std::string& out, Type*& resolved);
    bool parseFieldList(std::vector<Field>& out);

    // 语句
    StmtPtr parseStmt();
    StmtPtr parseBlock();
    StmtPtr parseIf();
    StmtPtr parseTry();
    StmtPtr parseWhile();
    StmtPtr parseDoWhile();
    StmtPtr parseFor();
    StmtPtr parseVarDecl(bool isConst, bool isStatic = false);
    StmtPtr parseReturn();
    StmtPtr parseExprStmt();

    // 表达式（C 优先级）
    ExprPtr parseExpr();
    ExprPtr parseCommaExpr();   // C 逗号运算符（语句/for 子句位置）
    ExprPtr parseAssign();
    ExprPtr parseTernary();
    ExprPtr parseLogOr();
    ExprPtr parseLogAnd();
    ExprPtr parseBitOr();
    ExprPtr parseBitXor();
    ExprPtr parseBitAnd();
    ExprPtr parseEquality();
    ExprPtr parseRelational();
    ExprPtr parseShift();
    ExprPtr parseAdditive();
    ExprPtr parseMultiplicative();
    ExprPtr parseUnary();
    ExprPtr parsePostfix();
    ExprPtr applyPostfix(ExprPtr e);
    ExprPtr parsePrimary();
    ExprPtr parseCallArgs(ExprPtr callee);
    ExprPtr parseGenericCall(const Token& identTok);
    ExprPtr parseNew();
    ExprPtr parseSizeof();

    // pragma 状态（附着到下一个 for）
    bool pendingUnroll_ = false;
    std::vector<StmtPtr> pendingStmts_;   // 多声明符展开产生的额外语句（由 parseBlock 吸收）
    std::vector<DeclPtr> pendingDecls_;    // 全局多声明符产生的额外声明（由 parseProgram 吸收）
    int anonFieldN_ = 0;                   // 匿名 union/struct 字段的合成类型计数
    // 函数指针 typedef：别名 -> (返回类型名, 参数类型名列表)
    std::map<std::string, std::pair<std::string, std::vector<std::string>>> fnPtrTypedefs_;
    // 函数指针类型表：类型名 "@fn<N>" → FnTypeP（semantic 层解析为 FnPtr 类型）
    std::vector<FnTypeP> fnTypes_;
    std::string internFnType(const std::string& ret, const std::vector<std::string>& params,
                             const std::vector<std::string>& names = {});
    // C 声明器：T (*name[N])(P) / T (*(*name)(P))(Q) / T name[N] ...
    bool parseDeclarator(std::string base, std::string& outName, std::string& outType,
                         std::vector<int>& dims, bool* outIsFunc = nullptr);
    std::string parseDeclSuffixes(std::string t, std::vector<int>& dims, bool* sawFn = nullptr);
    bool parseFnParamTypes(std::vector<std::string>& out, std::vector<std::string>* names = nullptr);
    bool parseBraceInit(std::vector<ExprPtr>& out);   // { a, b, ... } 初始化列表（可嵌套，展平）
public:
    // 函数指针 typedef 的名字集合（语义层的 resolveType 用它把别名解析成 8 字节函数地址）
    std::vector<FnTypeP> fnTypesCopy() const { return fnTypes_; }
    std::set<std::string> fnPtrNames() const {
        std::set<std::string> r;
        for (auto& kv : fnPtrTypedefs_) r.insert(kv.first);
        return r;
    }
private:
    int pendingUnrollFactor_ = 0;

    // 已声明的类型名（struct/protocol/component）——用于 (T)expr 转型前瞻消歧，
    // 避免把 (var) 误判为转型
    std::set<std::string> typeNames_;
    // 已声明的变量名（函数内 + 文件级全局）：用于语句开头 `x * y;` 的乘法/指针声明消歧
    std::set<std::string> varNames_;
    std::set<std::string> globalVarNames_;
    void beginFnScope(const std::vector<Param>& ps);   // 进入函数体：清空局部名集合并登记形参

    ExprPtr binary(ExprPtr lhs, Tok op, ExprPtr rhs, const SourceLoc& loc);
};

} // namespace j8
