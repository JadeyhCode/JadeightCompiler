// parser.cpp — J8 语法分析器实现
#include <functional>
#include "parser.h"

#include <cstring>

namespace j8 {

const Token& Parser::peek(size_t off) const {
    static Token endTok = [] { Token t; t.kind = Tok::End; return t; }();
    if (pos_ + off >= toks_.size()) return endTok;
    return toks_[pos_ + off];
}
const Token& Parser::next() { return toks_[pos_ < toks_.size() ? pos_++ : pos_]; }
bool Parser::at(Tok k, size_t off) const { return peek(off).kind == k; }
bool Parser::accept(Tok k) { if (at(k)) { next(); return true; } return false; }
bool Parser::expect(Tok k, const char* what) {
    if (at(k)) { next(); return true; }
    Diag::error(peek().loc, std::string("expected ") + what);
    ok_ = false;
    return false;
}

bool Parser::isTypeToken(const Token& t) const {
    switch (t.kind) {
        case Tok::KwVoid: case Tok::KwEnt: case Tok::KwStruct:
            return true;
        case Tok::Ident: {
            const std::string& s = t.text;
            if (typedefs_.count(s)) return true;
            if (s == "int" || s == "unsigned" || s == "signed" || s == "long" ||
                s == "short" || s == "double" || s == "float") return true;
            return s == "u8" || s == "u16" || s == "u32" || s == "u64" ||
                   s == "i8" || s == "i16" || s == "i32" || s == "i64" ||
                   s == "f32" || s == "f64" || s == "bool" || s == "char";
        }
        default: return false;
    }
}

// ---------------- C 函数指针声明器解析 ----------------
// 类型名 "@fn<N>" 表示一个带签名的函数指针类型（见 Parser::fnTypes_）。
std::string Parser::internFnType(const std::string& ret, const std::vector<std::string>& params,
                                const std::vector<std::string>& names) {
    for (size_t i = 0; i < fnTypes_.size(); ++i) {
        if (fnTypes_[i].ret == ret && fnTypes_[i].params == params) {
            // 已有同签名条目：若原本没有形参名而现在有，补上（声明为函数定义时有用）
            if (fnTypes_[i].names.size() < names.size() && !names.empty()) {
                bool anyName = false;
                for (auto& n2 : names) if (!n2.empty()) anyName = true;
                if (anyName) fnTypes_[i].names = names;
            }
            return "@fn" + std::to_string(i);
        }
    }
    FnTypeP p;
    p.ret = ret;
    p.params = params;
    p.names = names;
    fnTypes_.push_back(std::move(p));
    return "@fn" + std::to_string(fnTypes_.size() - 1);
}

// 参数类型表（用于函数指针类型的参数列表；(void) 表示无参）
bool Parser::parseFnParamTypes(std::vector<std::string>& out, std::vector<std::string>* names) {
    if (!expect(Tok::LParen, "'('")) return false;
    if (at(Tok::RParen)) { next(); return true; }
    if (at(Tok::KwVoid) && at(Tok::RParen, 1)) { next(); next(); return true; }
    (void)names;
    for (;;) {
        if (at(Tok::RParen)) break;
        if (at(Tok::Ellipsis)) { next(); out.push_back("..."); if (names) names->push_back(""); if (!accept(Tok::Comma)) break; continue; }
        // 参数可能是函数指针声明器：T (*name)(P) —— 复用声明器解析
        std::string base; Type* dummy = nullptr;
        if (!parseTypeName(base, dummy)) {
            Diag::error(peek().loc, "expected parameter type");
            ok_ = false;
            return false;
        }
        std::string ty = base;
        std::string pname;
        if (at(Tok::LParen) && (at(Tok::Star, 1) || at(Tok::LParen, 1))) {
            std::string nm2;
            std::vector<int> dims2;
            if (parseDeclarator(base, nm2, ty, dims2)) {
                pname = nm2;          // 函数指针形参的名字由声明器解析出来
            }
        }
        out.push_back(ty);
        if (pname.empty() && at(Tok::Ident)) pname = next().text;   // 可选参数名
        if (names) names->push_back(pname);
        if (accept(Tok::LBracket)) {           // 数组参数退化为指针
            if (at(Tok::Int)) next();
            expect(Tok::RBracket, "']'");
        }
        if (!accept(Tok::Comma)) break;
    }
    return expect(Tok::RParen, "')'");
}

// 花括号初始化列表 { a, b, ... }（嵌套时展平）
bool Parser::parseBraceInit(std::vector<ExprPtr>& out) {
    if (!expect(Tok::LBrace, "'{'")) return false;
    while (!at(Tok::RBrace) && !at(Tok::End)) {
        if (at(Tok::LBrace)) {
            if (!parseBraceInit(out)) return false;
        } else {
            out.push_back(parseExpr());
        }
        if (!accept(Tok::Comma)) break;
    }
    return expect(Tok::RBrace, "'}'");
}

// 声明器后缀：数组 [N] 与参数表 (T...)（从右向左套在 t 上）
std::string Parser::parseDeclSuffixes(std::string t, std::vector<int>& dims, bool* sawFn) {
    std::vector<std::string> suffixTypes;   // 先收集，按 C 的顺序：最内层后缀先作用
    struct Suf { int kind; int n; std::vector<std::string> params; std::vector<std::string> names; };
    std::vector<Suf> sufs;
    for (;;) {
        if (at(Tok::LBracket)) {
            next();
            int n = 0;
            if (at(Tok::Int)) n = static_cast<int>(next().intVal);
            else { Diag::error(peek().loc, "array size must be a constant integer"); ok_ = false; }
            expect(Tok::RBracket, "']'");
            Suf sf; sf.kind = 0; sf.n = n;
            sufs.push_back(std::move(sf));
        } else if (at(Tok::LParen)) {
            Suf sf; sf.kind = 1;
            if (!parseFnParamTypes(sf.params, &sf.names)) { ok_ = false; return t; }
            sufs.push_back(std::move(sf));
        } else break;
    }
    // 从右往左：紧贴名字的后缀先作用（C 声明符读取规则）
    for (size_t i = sufs.size(); i-- > 0;) {
        if (sufs[i].kind == 1) {
            if (sawFn) *sawFn = true;
            t = internFnType(t, sufs[i].params, sufs[i].names);
        } else {
            dims.push_back(sufs[i].n);
        }
    }
    return t;
}

// 完整 C 声明器：指针前缀 + 直接声明器（标识符或括号分组）+ 后缀
bool Parser::parseDeclarator(std::string base, std::string& outName, std::string& outType,
                             std::vector<int>& dims, bool* outIsFunc) {
    if (outIsFunc) *outIsFunc = false;
    int stars = 0;
    while (accept(Tok::Star)) ++stars;
    // @fnN 本身是"函数指针"类型；外层多出来的 * 是"指向函数指针的指针"（保留为 @fnN*、@fnN**）
    // 注意 C 语义：int (*f)(int) 的 1 个 * 已在 @fn 里，所以 stars=2 → "@fn*"。
    const bool baseIsFn = base.size() > 3 && base.compare(0, 3, "@fn") == 0;
    std::string t = base;
    if (!baseIsFn) { for (int i = 0; i < stars; ++i) t += "*"; }
    else { for (int i = 1; i < stars; ++i) t += "*"; }

    if (at(Tok::LParen) && (at(Tok::Star, 1) || at(Tok::LParen, 1))) {
        // 分组：先看括号后的后缀（作用于 base），再解析括号内的声明器
        next();   // (
        const size_t innerStart = pos_;
        int depth = 1;
        size_t q = pos_;
        while (q < toks_.size() && depth > 0) {
            if (toks_[q].kind == Tok::LParen) ++depth;
            else if (toks_[q].kind == Tok::RParen) --depth;
            if (depth > 0) ++q;
        }
        if (depth != 0) { Diag::error(peek().loc, "unbalanced parentheses in declarator"); ok_ = false; return false; }
        const size_t closePos = q;
        pos_ = closePos + 1;
        std::vector<int> outerDims;
        const std::string t2 = parseDeclSuffixes(t, outerDims);
        const size_t afterSuffixes = pos_;
        pos_ = innerStart;
        if (!parseDeclarator(t2, outName, outType, dims, outIsFunc)) return false;
        // 内层解析应停在与之配对的 ')'
        if (!at(Tok::RParen)) {
            Diag::error(peek().loc, "expected ')' in declarator");
            ok_ = false;
            return false;
        }
        next();
        pos_ = afterSuffixes;
        for (int d : outerDims) dims.push_back(d);   // 外层数组维度在最后
        return true;
    }
    if (!at(Tok::Ident)) {
        Diag::error(peek().loc, "expected declarator name");
        ok_ = false;
        return false;
    }
    outName = next().text;
    bool sawFn2 = false;
    outType = parseDeclSuffixes(t, dims, &sawFn2);
    if (outIsFunc) *outIsFunc = sawFn2;
    return true;
}

// 解析类型名（带指针后缀），返回名字字符串与 resolved 指针（可为空，语义分析再解析）
bool Parser::parseTypeName(std::string& out, Type*& resolved) {
    resolved = nullptr;
    while (at(Tok::KwConst)) next();   // C：类型前的 const 限定符
    const Token& t = peek();
    std::string base;
    if (t.kind == Tok::KwVoid) { base = "void"; next(); }
    else if (t.kind == Tok::KwEnt) { base = "ent"; next(); }
    else if (t.kind == Tok::KwStruct) {   // C 风格：struct Name 作为类型
        next();
        if (!at(Tok::Ident)) return false;
        base = next().text;
    }
    else if (t.kind == Tok::Ident) {
        base = t.text; next();
        if ((base == "enum" || base == "union") && at(Tok::Ident)) {
            base = next().text;   // C 风格：enum Name / union Name 作为类型
        }
        // C 多词类型：unsigned int / unsigned long long / short int ...
        if (base == "unsigned" || base == "signed" || base == "long" || base == "short") {
            while (at(Tok::Ident) &&
                   (peek().text == "int" || peek().text == "long" || peek().text == "short" ||
                    peek().text == "char")) {
                base += " " + next().text;
            }
        }
        for (int guard = 0; guard < 8; ++guard) {   // typedef 别名展开
            auto it = typedefs_.find(base);
            if (it == typedefs_.end()) break;
            base = it->second;
        }
    }
    else return false;

    while (at(Tok::Star)) {
        next();
        base += "*";
    }
    out = base;
    return true;
}

bool Parser::parseFieldList(std::vector<Field>& out) {
    while (!at(Tok::RBrace) && !at(Tok::End)) {
        // 匿名 union/struct 字段：union { ... } name; / struct { ... } name;
        if (at(Tok::Ident) && (peek().text == "union" || peek().text == "struct") && at(Tok::LBrace, 1)) {
            const bool isUn = peek().text == "union";
            next();   // union/struct
            auto nd = std::make_unique<Decl>(DeclKind::Struct, peek().loc);
            nd->isUnion = isUn;
            const std::string synthName = "__anonfield_" + std::to_string(anonFieldN_++);
            nd->name = synthName;
            if (!expect(Tok::LBrace, "'{'")) return false;
            if (!parseFieldList(nd->fields)) return false;
            if (!expect(Tok::RBrace, "'}'")) return false;
            typeNames_.insert(nd->name);
            pendingDecls_.push_back(std::move(nd));
            if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected field name"); ok_ = false; return false; }
            Field f;
            f.typeName = synthName;
            f.name = next().text;
            while (accept(Tok::Semicolon)) {}
            out.push_back(f);
            continue;
        }
        std::string tn; Type* t = nullptr;
        if (!parseTypeName(tn, t)) {
            Diag::error(peek().loc, "expected field type");
            ok_ = false; return false;
        }
        if (at(Tok::LParen) && (at(Tok::Star, 1) || at(Tok::LParen, 1))) {
            // 函数指针字段：int (*cmp)(int, int);
            std::string nm2, ty2;
            std::vector<int> dims2;
            if (!parseDeclarator(tn, nm2, ty2, dims2)) return false;
            Field f;
            f.typeName = ty2;
            f.name = nm2;
            if (dims2.size() == 1) f.arraySize = dims2[0];
            while (accept(Tok::Semicolon)) {}
            out.push_back(f);
            continue;
        }
        if (!at(Tok::Ident)) {
            Diag::error(peek().loc, "expected field name");
            ok_ = false; return false;
        }
        Field f;
        f.typeName = tn;
        f.name = next().text;
        if (accept(Tok::LBracket)) {   // 数组字段：char name[8]
            if (at(Tok::Int)) f.arraySize = static_cast<int>(next().intVal);
            expect(Tok::RBracket, "']'");
        }
        if (accept(Tok::Colon)) {   // 位域 u32 a : 4
            if (!at(Tok::Int)) { Diag::error(peek().loc, "expected bit width"); ok_ = false; return false; }
            f.bitWidth = static_cast<int>(next().intVal);
        }
        while (accept(Tok::Semicolon)) {}
        out.push_back(f);
    }
    return true;
}

void Parser::beginFnScope(const std::vector<Param>& ps) {
    varNames_.clear();
    for (auto& p : ps) if (!p.name.empty()) varNames_.insert(p.name);
}

bool Parser::parseParamList(std::vector<Param>& out, bool& hasThis, bool* isVariadic) {
    hasThis = false;
    if (isVariadic) *isVariadic = false;
    if (!expect(Tok::LParen, "'('")) return false;
    if (accept(Tok::RParen)) return true;

    for (;;) {
        if (at(Tok::Ellipsis)) {          // C 可变参数 ...
            next();
            if (isVariadic) *isVariadic = true;
            break;
        }
        // C 的 f(void)：单独 void 参数表示空参数表
        if (at(Tok::KwVoid) && (peek(1).kind == Tok::RParen || peek(1).kind == Tok::Comma)) {
            next();
            if (!accept(Tok::Comma)) break;
            continue;
        }
        // 可能带 this 参数：`ret name(this, ...)`
        if (at(Tok::Ident) && peek().text == "this") {
            next();
            Param p;
            p.name = "this";
            p.typeName = "this";
            hasThis = true;
            out.push_back(p);
        } else {
            // C 风格: Type name  或 Swift 风格: name: Type
            std::string tn; Type* t = nullptr;
            Param p;
            const bool kwPrefix = peek().kind == Tok::Ident &&
                                  (peek().text == "enum" || peek().text == "union");
            if ((isTypeToken(peek()) || at(Tok::KwConst) || kwPrefix) &&
                at(Tok::LParen, 1) && (at(Tok::Star, 2) || at(Tok::LParen, 2))) {
                // 函数指针参数：T (*name)(P...)
                if (!parseTypeName(tn, t)) return false;
                std::string nm2, ty2;
                std::vector<int> dims2;
                if (!parseDeclarator(tn, nm2, ty2, dims2)) return false;
                p.typeName = ty2;
                p.name = nm2;
            } else if ((isTypeToken(peek()) || at(Tok::KwConst) || kwPrefix) &&
                (isTypeToken(peek(1)) || at(Tok::KwEnt, 1) || at(Tok::KwConst, 1) ||
                 (peek(1).kind == Tok::Ident) || at(Tok::Star, 1))) {
                if (!parseTypeName(tn, t)) return false;
                if (at(Tok::Star)) return false;
                p.typeName = tn;
                auto fpt = fnPtrTypedefs_.find(tn);
                if (fpt != fnPtrTypedefs_.end()) {
                    p.isFnPtr = true;
                    p.fnRetTypeName = fpt->second.first;
                    p.fnParamTypeNames = fpt->second.second;
                } else if (tn.size() > 3 && tn.compare(0, 3, "@fn") == 0) {
                    const size_t fi3 = static_cast<size_t>(std::stoul(tn.substr(3)));
                    if (fi3 < fnTypes_.size()) {
                        p.isFnPtr = true;
                        p.fnRetTypeName = fnTypes_[fi3].ret;
                        p.fnParamTypeNames = fnTypes_[fi3].params;
                    }
                }
                if (at(Tok::Ident)) p.name = next().text;
                else { Diag::error(peek().loc, "expected parameter name"); ok_ = false; return false; }
            } else if (at(Tok::Ident) && peek(1).kind == Tok::Ident) {
                // C 风格泛型/结构体参数: T a  或  Shape s（类型名是标识符）
                p.typeName = next().text;
                p.name = next().text;
                for (int guard = 0; guard < 8; ++guard) {   // typedef 展开（函数指针 typedef → @fnN）
                    auto it = typedefs_.find(p.typeName);
                    if (it == typedefs_.end()) break;
                    p.typeName = it->second;
                }
                auto fpt2 = fnPtrTypedefs_.find(p.typeName);
                if (fpt2 != fnPtrTypedefs_.end()) {
                    p.isFnPtr = true;
                    p.fnRetTypeName = fpt2->second.first;
                    p.fnParamTypeNames = fpt2->second.second;
                } else if (p.typeName.size() > 3 && p.typeName.compare(0, 3, "@fn") == 0) {
                    const size_t fi4 = static_cast<size_t>(std::stoul(p.typeName.substr(3)));
                    if (fi4 < fnTypes_.size()) {
                        p.isFnPtr = true;
                        p.fnRetTypeName = fnTypes_[fi4].ret;
                        p.fnParamTypeNames = fnTypes_[fi4].params;
                    }
                }
            } else if (at(Tok::Ident) && at(Tok::Colon, 1)) {
                p.name = next().text;
                next(); // ':'
                if (!parseTypeName(p.typeName, t)) return false;
            } else if (at(Tok::KwEnt) && peek(1).kind == Tok::Ident) {
                p.typeName = "ent";
                next();
                p.name = next().text;
            } else {
                Diag::error(peek().loc, "expected parameter");
                ok_ = false; return false;
            }
            out.push_back(p);
        }
        if (!accept(Tok::Comma)) break;
    }
    return expect(Tok::RParen, "')'");
}

// ---------------- 声明 ----------------
std::unique_ptr<Program> Parser::parseProgram() {
    auto prog = std::make_unique<Program>();
    while (!at(Tok::End)) {
        if (at(Tok::Pragma)) {
            const Token& t = next();
            // #pragma unroll N
            std::string txt = t.text;
            size_t u = txt.find("unroll");
            if (u != std::string::npos) {
                pendingUnroll_ = true;
                pendingUnrollFactor_ = 0;
                size_t d = txt.find_first_of("0123456789", u + 6);
                if (d != std::string::npos) pendingUnrollFactor_ = std::atoi(txt.c_str() + d);
            }
            continue;
        }
        // typedef <type> <alias>;（C 兼容）
        if (at(Tok::Ident) && peek().text == "typedef") {
            const SourceLoc tdLoc = peek().loc;
            next();
            // 匿名枚举 typedef：typedef enum { A, B } E;
            if (at(Tok::Ident) && peek().text == "enum" && at(Tok::LBrace, 1)) {
                next();   // enum
                if (!expect(Tok::LBrace, "'{'")) break;
                long long ev2 = 0;
                EnumInfo ei;
                while (!at(Tok::RBrace) && !at(Tok::End)) {
                    if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected enumerator"); ok_ = false; break; }
                    const std::string nm = next().text;
                    if (accept(Tok::Assign)) {
                        if (!at(Tok::Int)) { Diag::error(peek().loc, "expected integer"); ok_ = false; break; }
                        ev2 = static_cast<long long>(next().intVal);
                    }
                    enumConsts_[nm] = ev2++;
                    ei.values.emplace_back(nm, ev2 - 1);
                    if (!accept(Tok::Comma)) break;
                }
                if (!expect(Tok::RBrace, "'}'")) break;
                if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected typedef name"); ok_ = false; break; }
                const std::string alias = next().text;
                expect(Tok::Semicolon, "';'");
                typedefs_[alias] = "i32";
                ei.name = alias;
                if (!ei.values.empty()) prog->enums.push_back(std::move(ei));
                if (!ok_) break;
                continue;
            }
            // 具名结构体 typedef：typedef struct Name { ... } Alias;
            if (at(Tok::KwStruct) && at(Tok::Ident, 1) && at(Tok::LBrace, 2)) {
                DeclPtr sd = parseStruct(false);
                if (!sd) break;
                if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected typedef name"); ok_ = false; break; }
                const std::string alias = next().text;
                expect(Tok::Semicolon, "';'");
                typedefs_[alias] = sd->name;
                prog->decls.push_back(std::move(sd));
                if (!ok_) break;
                continue;
            }
            // 匿名结构体 typedef：typedef struct { ... } P;
            if (at(Tok::KwStruct) && at(Tok::LBrace, 1)) {
                next();   // struct
                if (!expect(Tok::LBrace, "'{'")) break;
                auto dd = std::make_unique<Decl>(DeclKind::Struct, tdLoc);
                std::vector<Field> fields;
                if (!parseFieldList(fields)) break;
                if (!expect(Tok::RBrace, "'}'")) break;
                if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected typedef name"); ok_ = false; break; }
                dd->name = next().text;
                dd->fields = std::move(fields);
                expect(Tok::Semicolon, "';'");
                typedefs_[dd->name] = dd->name;
                prog->decls.push_back(std::move(dd));
                if (!ok_) break;
                continue;
            }
            std::string tn; Type* res = nullptr;
            if (!parseTypeName(tn, res)) { ok_ = false; break; }
            // 函数指针 typedef：typedef Ret (*Name)(P1, P2);（支持嵌套声明符）
            if (at(Tok::LParen) && (at(Tok::Star, 1) || at(Tok::LParen, 1))) {
                std::string alias, ty;
                std::vector<int> dims;
                if (!parseDeclarator(tn, alias, ty, dims)) { ok_ = false; break; }
                expect(Tok::Semicolon, "';'");
                typedefs_[alias] = ty;
                if (ty.size() > 3 && ty.compare(0, 3, "@fn") == 0) {
                    const size_t fi2 = static_cast<size_t>(std::stoul(ty.substr(3)));
                    if (fi2 < fnTypes_.size()) fnPtrTypedefs_[alias] = {fnTypes_[fi2].ret, fnTypes_[fi2].params};
                }
                if (!ok_) break;
                continue;
            }
            if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected typedef name"); ok_ = false; break; }
            const std::string alias = next().text;
            expect(Tok::Semicolon, "';'");
            typedefs_[alias] = tn;
            if (!ok_) break;
            continue;
        }
        // enum [Name] { A, B = 3, ... };（C 兼容：常量在表达式里按字面量替换）
        if (at(Tok::Ident) && peek().text == "enum") {
            next();
            std::string enumName;
            if (at(Tok::Ident) && at(Tok::LBrace, 1)) {
                typedefs_[peek().text] = "i32";   // 枚举名作为类型别名（C 的 enum 即 int）
                enumName = peek().text;
                next();
            }
            if (!expect(Tok::LBrace, "'{'")) { ok_ = false; break; }
            long long ev = 0;
            EnumInfo ei;
            while (!at(Tok::RBrace) && !at(Tok::End)) {
                if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected enumerator"); ok_ = false; break; }
                const std::string nm = next().text;
                if (accept(Tok::Assign)) {
                    if (!at(Tok::Int)) { Diag::error(peek().loc, "expected integer"); ok_ = false; break; }
                    ev = static_cast<long long>(next().intVal);
                }
                enumConsts_[nm] = ev++;
                ei.values.emplace_back(nm, ev - 1);
                if (!accept(Tok::Comma)) break;
            }
            expect(Tok::RBrace, "'}'");
            expect(Tok::Semicolon, "';'");
            ei.name = enumName;
            if (!ei.values.empty()) prog->enums.push_back(std::move(ei));
            if (!ok_) break;
            continue;
        }
        DeclPtr d = parseFunctionOrDecl();
        if (!d) { ok_ = false; break; }
        prog->decls.push_back(std::move(d));
        for (auto& extra : pendingDecls_) prog->decls.push_back(std::move(extra));
        pendingDecls_.clear();
        if (!ok_) break;
    }
    return prog;
}

DeclPtr Parser::parseFunctionOrDecl() {
    const Token& t = peek();
    // 顶层 static：[static] 函数或全局变量（static 修饰符对 J8 无链接差异，直接跳过）
    if (t.kind == Tok::Ident && t.text == "static") {
        next();
        return parseFunctionOrDecl();
    }
    if (t.kind == Tok::KwStruct) {
        // struct Name Ident ;/= /[ → 全局变量；struct Name Ident ( → 函数；否则结构体定义
        const bool isGlobal = peek(1).kind == Tok::Ident && peek(2).kind == Tok::Ident &&
                              (peek(3).kind == Tok::Semicolon || peek(3).kind == Tok::Assign ||
                               peek(3).kind == Tok::LBracket);
        const bool isFn = peek(1).kind == Tok::Ident && peek(2).kind == Tok::Ident &&
                          peek(3).kind == Tok::LParen;
        if (!isGlobal && !isFn) return parseStruct(false);
    }
    if (t.kind == Tok::Ident && t.text == "union") { next(); return parseStruct(true); }
    if (t.kind == Tok::KwProtocol) return parseProtocol();
    if (t.kind == Tok::KwImpl) return parseImpl();
    if (t.kind == Tok::KwComponent) return parseComponent();
    if (t.kind == Tok::KwSystem) return parseSystem();
    if (t.kind == Tok::KwExtern) return parseExtern();

    // 函数：retType name(params) { ... }   或带泛型 fn name<T: Proto>(...)
    std::string retTn; Type* rt = nullptr;
    if (!parseTypeName(retTn, rt)) {
        Diag::error(t.loc, "expected declaration");
        ok_ = false;
        return nullptr;
    }
    // 函数指针声明器形式：函数返回函数指针 `R (*name(P))(Q)` 或顶层函数指针变量 `R (*name)(Q)`
    if (at(Tok::LParen) && (at(Tok::Star, 1) || at(Tok::LParen, 1))) {
        std::string nm2, ty2;
        std::vector<int> dims2;
        bool isFunc2 = false;
        if (!parseDeclarator(retTn, nm2, ty2, dims2, &isFunc2)) { ok_ = false; return nullptr; }
        const bool fnTy = ty2.size() > 3 && ty2.compare(0, 3, "@fn") == 0;
        if (isFunc2 && fnTy) {
            auto fn2 = std::make_unique<Decl>(DeclKind::Function, peek().loc);
            fn2->name = nm2;
            const size_t fi2 = static_cast<size_t>(std::stoul(ty2.substr(3)));
            const FnTypeP& fp = fnTypes_[fi2];
            fn2->retTypeName = fp.ret;
            for (size_t i = 0; i < fp.params.size(); ++i) {
                Param p;
                p.typeName = fp.params[i];
                p.name = (i < fp.names.size() && !fp.names[i].empty()) ? fp.names[i]
                                                                      : ("p" + std::to_string(i));
                fn2->params.push_back(p);
            }
            if (at(Tok::LBrace)) { beginFnScope(fn2->params); fn2->body = parseBlock(); return fn2; }
            if (accept(Tok::Semicolon)) return fn2;     // 原型
            Diag::error(peek().loc, "expected '{' or ';' after function declarator");
            ok_ = false;
            return nullptr;
        }
        // 顶层函数指针变量（含数组）
        auto gv = std::make_unique<Decl>(DeclKind::Var, peek().loc);
        gv->name = nm2;
        gv->retTypeName = ty2;
        if (dims2.size() == 1) gv->arraySize = dims2[0];
        else if (dims2.size() >= 2) { gv->arraySize = dims2[0] * dims2[1]; gv->arrayDim2 = dims2[1]; }
        if (accept(Tok::Assign)) {
            if (at(Tok::LBrace)) parseBraceInit(gv->fieldInits);
            else gv->init = parseExpr();
        }
        expect(Tok::Semicolon, "';'");
        return gv;
    }
    if (!at(Tok::Ident)) {
        Diag::error(peek().loc, "expected function name");
        ok_ = false;
        return nullptr;
    }
    auto fn = std::make_unique<Decl>(DeclKind::Function, peek().loc);
    fn->retTypeName = retTn;
    fn->name = next().text;

    // 全局变量：T name; / T name = init; / T name[N];
    if (!at(Tok::LParen) && !at(Tok::Lt)) {
        auto gv = std::make_unique<Decl>(DeclKind::Var, fn->loc);
        gv->name = fn->name;
        globalVarNames_.insert(gv->name);
        gv->retTypeName = retTn;
        if (accept(Tok::LBracket)) {
            if (at(Tok::Int)) gv->arraySize = static_cast<int>(next().intVal);
            expect(Tok::RBracket, "']'");
            // 全局二维数组：[N][M] → 扁平 N*M，行宽 M
            if (accept(Tok::LBracket)) {
                if (at(Tok::Int)) {
                    const int m2 = static_cast<int>(next().intVal);
                    gv->arraySize *= m2;
                    gv->arrayDim2 = m2;
                }
                expect(Tok::RBracket, "']'");
            }
        }
        if (accept(Tok::Assign)) {
            if (at(Tok::LBrace)) {
                std::function<void(std::vector<ExprPtr>&)> parseInitList2 = [&](std::vector<ExprPtr>& out) {
                    if (!expect(Tok::LBrace, "'{'")) return;
                    while (!at(Tok::RBrace) && !at(Tok::End)) {
                        if (at(Tok::LBrace)) parseInitList2(out);
                        else out.push_back(parseExpr());
                        if (!accept(Tok::Comma)) break;
                    }
                    expect(Tok::RBrace, "'}'");
                };
                parseInitList2(gv->fieldInits);
            } else {
                gv->init = parseExpr();
            }
        }
        // 全局多声明符：T a = 0, b = 0; —— 额外声明进 pendingDecls_
        while (accept(Tok::Comma)) {
            auto extra = std::make_unique<Decl>(DeclKind::Var, peek().loc);
            extra->retTypeName = gv->retTypeName;
            if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected variable name"); ok_ = false; break; }
            extra->name = next().text;
            globalVarNames_.insert(extra->name);
            if (accept(Tok::LBracket)) {
                if (at(Tok::Int)) extra->arraySize = static_cast<int>(next().intVal);
                expect(Tok::RBracket, "']'");
                if (accept(Tok::LBracket)) {
                    if (at(Tok::Int)) {
                        const int m3 = static_cast<int>(next().intVal);
                        extra->arraySize *= m3;
                        extra->arrayDim2 = m3;
                    }
                    expect(Tok::RBracket, "']'");
                }
            }
            if (accept(Tok::Assign)) extra->init = parseExpr();
            pendingDecls_.push_back(std::move(extra));
        }
        expect(Tok::Semicolon, "';'");
        return gv;
    }

    // 泛型参数: name<T: Proto, U>
    if (accept(Tok::Lt)) {
        for (;;) {
            std::string g;
            if (at(Tok::Ident)) g = next().text;
            else { Diag::error(peek().loc, "expected generic parameter"); ok_ = false; return nullptr; }
            if (accept(Tok::Colon)) {
                if (at(Tok::Ident)) fn->constraints.emplace_back(g, next().text);
                else { Diag::error(peek().loc, "expected protocol name"); ok_ = false; return nullptr; }
            }
            fn->genericParams.push_back(g);
            if (!accept(Tok::Comma)) break;
        }
        if (!expect(Tok::Gt, "'>'")) return nullptr;
    }

    bool hasThis = false;
    if (!parseParamList(fn->params, hasThis, &fn->isVariadic)) return nullptr;

    if (accept(Tok::Semicolon)) return fn;   // 函数原型（前置声明，无函数体）
    if (!at(Tok::LBrace)) {
        Diag::error(peek().loc, "expected '{' for function body");
        ok_ = false;
        return nullptr;
    }
    beginFnScope(fn->params);
    fn->body = parseBlock();
    return fn;
}

DeclPtr Parser::parseStruct(bool isUnion) {
    auto d = std::make_unique<Decl>(DeclKind::Struct, isUnion ? peek().loc : next().loc);
    d->isUnion = isUnion;
    if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected struct name"); ok_ = false; return nullptr; }
    d->name = next().text;
    if (!expect(Tok::LBrace, "'{'")) return nullptr;
    if (!parseFieldList(d->fields)) return nullptr;
    if (!expect(Tok::RBrace, "'}'")) return nullptr;
    accept(Tok::Semicolon);
    typeNames_.insert(d->name);
    return d;
}

DeclPtr Parser::parseProtocol() {
    auto d = std::make_unique<Decl>(DeclKind::Protocol, next().loc); // protocol
    if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected protocol name"); ok_ = false; return nullptr; }
    d->name = next().text;
    if (!expect(Tok::LBrace, "'{'")) return nullptr;

    while (!at(Tok::RBrace) && !at(Tok::End)) {
        std::string retTn; Type* rt = nullptr;
        if (!parseTypeName(retTn, rt)) {
            Diag::error(peek().loc, "expected return type in protocol method");
            ok_ = false; return nullptr;
        }
        if (!at(Tok::Ident)) {
            Diag::error(peek().loc, "expected method name");
            ok_ = false; return nullptr;
        }
        ProtoMethod m;
        m.retTypeName = retTn;
        m.name = next().text;
        m.index = static_cast<int>(d->methods.size());
        bool hasThis = false;
        if (!parseParamList(m.params, hasThis)) return nullptr;
        if (!hasThis) {
            Diag::error(m.name.empty() ? peek().loc : d->loc,
                        "protocol method '" + m.name + "' must take 'this' as first parameter");
            ok_ = false; return nullptr;
        }
        if (accept(Tok::Semicolon)) {
            // 无默认实现
        } else if (at(Tok::LBrace)) {
            beginFnScope(m.params);
            m.body = parseBlock();
        } else {
            Diag::error(peek().loc, "expected ';' or '{' after protocol method");
            ok_ = false; return nullptr;
        }
        d->methods.push_back(std::move(m));
    }
    expect(Tok::RBrace, "'}'");
    accept(Tok::Semicolon);
    typeNames_.insert(d->name);
    return d;
}

DeclPtr Parser::parseImpl() {
    auto d = std::make_unique<Decl>(DeclKind::Impl, next().loc); // impl
    if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected protocol name"); ok_ = false; return nullptr; }
    d->protoName = next().text;
    if (!expect(Tok::KwFor, "'for'")) return nullptr;
    if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected type name"); ok_ = false; return nullptr; }
    d->typeName = next().text;
    if (!expect(Tok::LBrace, "'{'")) return nullptr;

    while (!at(Tok::RBrace) && !at(Tok::End)) {
        std::string retTn; Type* rt = nullptr;
        if (!parseTypeName(retTn, rt)) {
            Diag::error(peek().loc, "expected return type in impl method");
            ok_ = false; return nullptr;
        }
        if (!at(Tok::Ident)) {
            Diag::error(peek().loc, "expected method name");
            ok_ = false; return nullptr;
        }
        std::string mname = next().text;
        std::vector<Param> params;
        bool hasThis = false;
        if (!parseParamList(params, hasThis)) return nullptr;
        if (!hasThis) {
            Diag::error(d->loc, "impl method '" + mname + "' must take 'this'");
            ok_ = false; return nullptr;
        }
        if (!at(Tok::LBrace)) {
            Diag::error(peek().loc, "expected '{' in impl method body");
            ok_ = false; return nullptr;
        }
        beginFnScope(params);
        StmtPtr body = parseBlock();
        d->implMethods.emplace_back(mname, std::move(body));
    }
    expect(Tok::RBrace, "'}'");
    accept(Tok::Semicolon);
    return d;
}

DeclPtr Parser::parseComponent() {
    auto d = std::make_unique<Decl>(DeclKind::Component, next().loc); // component
    if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected component name"); ok_ = false; return nullptr; }
    d->name = next().text;
    if (!expect(Tok::LBrace, "'{'")) return nullptr;
    if (!parseFieldList(d->fields)) return nullptr;
    if (!expect(Tok::RBrace, "'}'")) return nullptr;
    accept(Tok::Semicolon);
    typeNames_.insert(d->name);
    return d;
}

DeclPtr Parser::parseSystem() {
    auto d = std::make_unique<Decl>(DeclKind::System, next().loc); // system
    if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected system name"); ok_ = false; return nullptr; }
    d->name = next().text;
    if (accept(Tok::Colon)) {
        for (;;) {
            if (at(Tok::Ident)) d->componentNames.push_back(next().text);
            else { Diag::error(peek().loc, "expected component name"); ok_ = false; return nullptr; }
            if (!accept(Tok::Comma)) break;
        }
    }
    if (!expect(Tok::LBrace, "'{'")) return nullptr;

    while (!at(Tok::RBrace) && !at(Tok::End)) {
        // fn update(e: ent) { ... }
        if (accept(Tok::KwFn)) {
            if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected method name"); ok_ = false; return nullptr; }
            std::string mname = next().text;
            std::vector<Param> params;
            bool hasThis = false;
            if (!parseParamList(params, hasThis)) return nullptr;
            if (mname != "update") {
                Diag::error(d->loc, "system only supports 'fn update(ent e)' in this version");
                ok_ = false; return nullptr;
            }
            if (!at(Tok::LBrace)) { Diag::error(peek().loc, "expected '{'"); ok_ = false; return nullptr; }
            beginFnScope(params);
            auto body = parseBlock();
            d->implMethods.emplace_back(mname, std::move(body));
            // 记录 update 的参数（应为一个 ent）
            if (!params.empty()) {
                d->retTypeName = params[0].typeName; // 借用字段存 update 的 e 参数类型
                d->sysUpdateParamName = params[0].name;
            }
        } else {
            Diag::error(peek().loc, "expected 'fn update(...)' in system");
            ok_ = false; return nullptr;
        }
    }
    expect(Tok::RBrace, "'}'");
    accept(Tok::Semicolon);
    return d;
}

DeclPtr Parser::parseExtern() {
    auto d = std::make_unique<Decl>(DeclKind::Extern, next().loc); // extern
    if (!parseTypeName(d->externRetType, d->retType)) {
        Diag::error(peek().loc, "expected return type");
        ok_ = false; return nullptr;
    }
    if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected extern function name"); ok_ = false; return nullptr; }
    d->name = next().text;
    if (!expect(Tok::LParen, "'('")) return nullptr;
    while (!at(Tok::RParen) && !at(Tok::End)) {
        std::string tn; Type* t = nullptr;
        if (!parseTypeName(tn, t)) { ok_ = false; return nullptr; }
        d->externTypes.push_back(tn);
        // 跳过参数名（可选）
        if (at(Tok::Ident)) next();
        if (!accept(Tok::Comma)) break;
    }
    expect(Tok::RParen, "')'");
    expect(Tok::Semicolon, "';'");
    return d;
}

// ---------------- 语句 ----------------
StmtPtr Parser::parseStmt() {
    const Token& t = peek();
    if (t.kind == Tok::LBrace) return parseBlock();
    // C 标签 name:
    if (t.kind == Tok::Ident && at(Tok::Colon, 1) && t.text != "case" && t.text != "default") {
        auto s = std::make_unique<Stmt>(StmtKind::Label, t.loc);
        s->jumpLabel = t.text;
        next(); next();
        return s;
    }
    // C goto name;
    if (t.kind == Tok::Ident && t.text == "goto") {
        auto s = std::make_unique<Stmt>(StmtKind::Goto, next().loc);
        if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected label name"); ok_ = false; return nullptr; }
        s->jumpLabel = next().text;
        expect(Tok::Semicolon, "';'");
        return s;
    }
    if (t.kind == Tok::Ident && t.text == "switch") return parseSwitch();
    if (t.kind == Tok::KwIf) return parseIf();
    if (t.kind == Tok::KwTry) return parseTry();
    if (t.kind == Tok::KwWhile) return parseWhile();
    if (t.kind == Tok::KwDo) return parseDoWhile();
    if (t.kind == Tok::KwFor) return parseFor();
    if (t.kind == Tok::KwBreak) {
        auto s = std::make_unique<Stmt>(StmtKind::Break, next().loc);
        expect(Tok::Semicolon, "';'");
        return s;
    }
    if (t.kind == Tok::KwContinue) {
        auto s = std::make_unique<Stmt>(StmtKind::Continue, next().loc);
        expect(Tok::Semicolon, "';'");
        return s;
    }
    if (t.kind == Tok::KwReturn) return parseReturn();
    if (t.kind == Tok::KwConst) return parseVarDecl(true);
    // static 局部（C 兼容）：static [const] T name = const;（存在线程级静态区）
    if (t.kind == Tok::Ident && t.text == "static") {
        if (peek(1).kind == Tok::KwConst) return parseVarDecl(true, true);
        return parseVarDecl(false, true);
    }
    if (isTypeToken(t)) {
        // 变量声明 vs 表达式语句（类型名开头一定是声明，因为表达式不能以类型名开头）
        // 需要前瞻：Type Ident (;|=|,)
        const Token& t2 = peek(1);
        if (t2.kind == Tok::Ident) return parseVarDecl(false);
        // C 风格指针声明：Type* name（含 void*）
        if (t2.kind == Tok::Star) {
            size_t k = 1;
            while (at(Tok::Star, k)) ++k;
            if (at(Tok::Ident, k)) return parseVarDecl(false);
        }
        if (t2.kind == Tok::LParen && (at(Tok::Star, 2) || at(Tok::LParen, 2))) {
            // T (*name)(...) / T (*name[N])(...) / 嵌套 T (*(*h)(P))(Q)
            if (at(Tok::Ident, 3) || at(Tok::LParen, 3) || at(Tok::Star, 3)) return parseVarDecl(false);
        }
        if (t2.kind == Tok::KwEnt && peek(2).kind == Tok::Ident) { next(); return parseVarDecl(false); }
    }
    if (t.kind == Tok::KwEnt && peek(1).kind == Tok::Ident) return parseVarDecl(false);
    // 结构体/协议/泛型类型名的 C 风格声明: Shape s = {...};  Shape *p = &c;
    // （歧义：`x * y;` 乘法语句会被当作声明，属已知取舍，与 C 的 typedef 消歧同理）
    // 函数指针 typedef 作类型的声明：Inner (*h)(u32) —— 需要与表达式区分
    if (t.kind == Tok::Ident && peek(1).kind == Tok::LParen && (at(Tok::Star, 2) || at(Tok::LParen, 2)) &&
        (typeNames_.count(t.text) || fnPtrTypedefs_.count(t.text) || typedefs_.count(t.text))) {
        if (at(Tok::Ident, 3) || at(Tok::LParen, 3) || at(Tok::Star, 3)) return parseVarDecl(false);
    }
    if (t.kind == Tok::Ident && peek(1).kind == Tok::Ident) return parseVarDecl(false);
    if (t.kind == Tok::Ident && peek(1).kind == Tok::Star && peek(2).kind == Tok::Ident) {
        // 已知变量名（且不是类型名）开头的 `x * y;` 是乘法表达式，不是指针声明
        const bool knownVar = varNames_.count(t.text) || globalVarNames_.count(t.text);
        const bool knownType = typeNames_.count(t.text) || fnPtrTypedefs_.count(t.text) || typedefs_.count(t.text);
        if (!(knownVar && !knownType)) return parseVarDecl(false);
    }
    return parseExprStmt();
}

StmtPtr Parser::parseBlock() {
    auto s = std::make_unique<Stmt>(StmtKind::Block, next().loc); // {
    while (!at(Tok::RBrace) && !at(Tok::End)) {
        if (at(Tok::Pragma)) {
            // #pragma unroll N（函数体内也允许）
            const Token& t = next();
            std::string txt = t.text;
            size_t u = txt.find("unroll");
            if (u != std::string::npos) {
                pendingUnroll_ = true;
                pendingUnrollFactor_ = 0;
                size_t d = txt.find_first_of("0123456789", u + 6);
                if (d != std::string::npos) pendingUnrollFactor_ = std::atoi(txt.c_str() + d);
            }
            continue;
        }
        const size_t before = pos_;
        StmtPtr st = parseStmt();
        if (!st) { ok_ = false; break; }
        s->body.push_back(std::move(st));
        for (auto& extra : pendingStmts_) s->body.push_back(std::move(extra));
        pendingStmts_.clear();
        if (pos_ == before) {   // 错误恢复：保证至少前进一个 token，避免死循环
            Diag::error(peek().loc, "unexpected token");
            next();
        }
    }
    expect(Tok::RBrace, "'}'");
    return s;
}

StmtPtr Parser::parseSwitch() {
    auto s = std::make_unique<Stmt>(StmtKind::Switch, next().loc);   // switch
    if (!expect(Tok::LParen, "'('")) return nullptr;
    s->cond = parseExpr();
    if (!expect(Tok::RParen, "')'")) return nullptr;
    if (!expect(Tok::LBrace, "'{'")) return nullptr;
    auto parseBody = [&](StmtPtr& out) {
        auto blk = std::make_unique<Stmt>(StmtKind::Block, peek().loc);
        while (!at(Tok::RBrace) && !at(Tok::End) &&
               !(at(Tok::Ident) && (peek().text == "case" || peek().text == "default"))) {
            const size_t before = pos_;
            StmtPtr bst = parseStmt();
            if (!bst) { ok_ = false; break; }
            blk->body.push_back(std::move(bst));
            if (pos_ == before) next();
        }
        out = std::move(blk);
    };
    while (!at(Tok::RBrace) && !at(Tok::End)) {
        if (at(Tok::Ident) && peek().text == "case") {
            next();
            // case 值：整数字面量 / 枚举常量 / 负字面量
            long long cv = 0;
            bool negCase = false;
            if (at(Tok::Minus)) { next(); negCase = true; }
            if (at(Tok::Int)) cv = static_cast<long long>(next().intVal);
            else if (at(Tok::Char)) cv = static_cast<long long>(next().intVal);
            else if (at(Tok::Ident) && enumConsts_.count(peek().text)) cv = enumConsts_[next().text];
            else { Diag::error(peek().loc, "expected case value"); ok_ = false; return nullptr; }
            if (negCase) cv = -cv;
            SwitchCase sc;
            sc.value = static_cast<uint64_t>(cv);
            expect(Tok::Colon, "':'");
            parseBody(sc.body);
            s->cases.push_back(std::move(sc));
        } else if (at(Tok::Ident) && peek().text == "default") {
            next();
            expect(Tok::Colon, "':'");
            parseBody(s->defaultBody);
        } else {
            Diag::error(peek().loc, "expected case/default");
            ok_ = false;
            return nullptr;
        }
        if (!ok_) return nullptr;
    }
    expect(Tok::RBrace, "'}'");
    return s;
}

StmtPtr Parser::parseIf() {
    auto s = std::make_unique<Stmt>(StmtKind::If, next().loc); // if
    if (!expect(Tok::LParen, "'('")) return nullptr;
    s->cond = parseExpr();
    if (!expect(Tok::RParen, "')'")) return nullptr;
    s->single = parseStmt();
    if (accept(Tok::KwElse)) {
        StmtPtr elseStmt = parseStmt();
        if (elseStmt) {
            // 转为 if 的 else 分支：用 block 包一层
            auto blk = std::make_unique<Stmt>(StmtKind::Block, elseStmt->loc);
            blk->body.push_back(std::move(elseStmt));
            s->body.push_back(std::move(blk));
        }
    }
    return s;
}

StmtPtr Parser::parseTry() {
    auto s = std::make_unique<Stmt>(StmtKind::Try, next().loc); // try
    s->single = parseStmt();
    if (!s->single) return nullptr;
    if (!expect(Tok::KwCatch, "'catch'")) return nullptr;
    s->catchBody = parseStmt();
    return s;
}

StmtPtr Parser::parseWhile() {
    auto s = std::make_unique<Stmt>(StmtKind::While, next().loc); // while
    if (!expect(Tok::LParen, "'('")) return nullptr;
    s->cond = parseExpr();
    if (!expect(Tok::RParen, "')'")) return nullptr;
    s->single = parseStmt();
    return s;
}

StmtPtr Parser::parseDoWhile() {
    auto s = std::make_unique<Stmt>(StmtKind::DoWhile, next().loc); // do
    s->single = parseStmt();
    if (!expect(Tok::KwWhile, "'while'")) return nullptr;
    if (!expect(Tok::LParen, "'('")) return nullptr;
    s->cond = parseExpr();
    if (!expect(Tok::RParen, "')'")) return nullptr;
    expect(Tok::Semicolon, "';'");
    return s;
}

StmtPtr Parser::parseFor() {
    auto s = std::make_unique<Stmt>(StmtKind::For, next().loc); // for
    if (pendingUnroll_) {
        s->hasUnrollPragma = true;
        s->unrollFactor = pendingUnrollFactor_;
        pendingUnroll_ = false;
        pendingUnrollFactor_ = 0;
    }
    if (!expect(Tok::LParen, "'('")) return nullptr;
    if (at(Tok::Semicolon)) {
        // 无初始化（分号由下面的统一 expect(Semicolon) 消费，避免双消费）
    } else if (isTypeToken(peek()) || (peek().kind == Tok::KwEnt && peek(1).kind == Tok::Ident)) {
        s->forVar = std::make_unique<VarDeclStmt>();
        if (!parseTypeName(s->forVar->typeName, s->forVar->type)) return nullptr;
        if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected variable name"); ok_ = false; return nullptr; }
        s->forVar->name = next().text;
        varNames_.insert(s->forVar->name);
        if (accept(Tok::Assign)) s->forVar->init = parseExpr();
        // C 声明式多变量：for (u32 i = 0, j = 0; ...) —— 额外声明符提升到外层块
        std::vector<StmtPtr> forExtras;
        while (accept(Tok::Comma)) {
            auto extra = std::make_unique<Stmt>(StmtKind::VarDecl, peek().loc);
            extra->varDecl = std::make_unique<VarDeclStmt>();
            extra->varDecl->typeName = s->forVar->typeName;
            if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected variable name"); ok_ = false; return nullptr; }
            extra->varDecl->name = next().text;
            varNames_.insert(extra->varDecl->name);
            if (accept(Tok::Assign)) extra->varDecl->init = parseExpr();
            forExtras.push_back(std::move(extra));
        }
        if (!forExtras.empty()) {
            // 解析剩余分句与循环体，再把 for 包进一个块：块内先声明 extras，再执行 for
            if (!expect(Tok::Semicolon, "';'")) return nullptr;
            if (!at(Tok::Semicolon)) s->cond = parseExpr();
            if (!expect(Tok::Semicolon, "';'")) return nullptr;
            if (!at(Tok::RParen)) s->step = parseCommaExpr();
            if (!expect(Tok::RParen, "')'")) return nullptr;
            s->single = parseStmt();
            auto blk = std::make_unique<Stmt>(StmtKind::Block, s->loc);
            for (auto& ex : forExtras) blk->body.push_back(std::move(ex));
            blk->body.push_back(std::move(s));
            return blk;
        }
    } else {
        s->init = parseCommaExpr();
    }
    if (!expect(Tok::Semicolon, "';'")) return nullptr;
    if (!at(Tok::Semicolon)) s->cond = parseExpr();
    if (!expect(Tok::Semicolon, "';'")) return nullptr;
    if (!at(Tok::RParen)) s->step = parseCommaExpr();
    if (!expect(Tok::RParen, "')'")) return nullptr;
    s->single = parseStmt();
    return s;
}

StmtPtr Parser::parseVarDecl(bool isConst, bool isStatic) {
    auto s = std::make_unique<Stmt>(StmtKind::VarDecl, peek().loc);
    s->varDecl = std::make_unique<VarDeclStmt>();
    s->varDecl->isConst = isConst;
    s->varDecl->isStatic = isStatic;
    if (isStatic) next(); // static
    if (isConst) next(); // const
    // C 风格 `enum Name x;`：跳过 enum 前缀
    if (at(Tok::Ident) && peek().text == "enum" && peek(1).kind == Tok::Ident) next();
    if (!parseTypeName(s->varDecl->typeName, s->varDecl->type)) {
        ok_ = false;
        return nullptr;
    }
    // 函数指针 typedef 变量：BinOp op = add;
    {
        auto fpt = fnPtrTypedefs_.find(s->varDecl->typeName);
        if (fpt != fnPtrTypedefs_.end() && at(Tok::Ident)) {
            s->varDecl->name = next().text;
            varNames_.insert(s->varDecl->name);
            s->varDecl->isFnPtr = true;
            s->varDecl->fnRetTypeName = fpt->second.first;
            s->varDecl->fnParamTypeNames = fpt->second.second;
            if (accept(Tok::LBracket)) {   // 函数指针数组：BinOp ops[3];
                if (at(Tok::Int)) s->varDecl->arraySize = static_cast<int>(next().intVal);
                expect(Tok::RBracket, "']'");
            }
            if (accept(Tok::Assign)) s->varDecl->init = parseExpr();
            expect(Tok::Semicolon, "';'");
            return s;
        }
    }
    // 函数指针声明器：T (*name)(P1, P2) / T (*name[N])(P) / 嵌套 T (*(*h)(P))(Q)
    if (at(Tok::LParen) && (at(Tok::Star, 1) || at(Tok::LParen, 1))) {
        std::string nm2, ty2;
        std::vector<int> dims2;
        if (!parseDeclarator(s->varDecl->typeName, nm2, ty2, dims2)) { ok_ = false; return nullptr; }
        s->varDecl->name = nm2;
        varNames_.insert(s->varDecl->name);
        s->varDecl->typeName = ty2;
        if (dims2.size() == 1) s->varDecl->arraySize = dims2[0];
        else if (dims2.size() >= 2) { s->varDecl->arraySize = dims2[0] * dims2[1]; s->varDecl->arrayDim2 = dims2[1]; }
        if (accept(Tok::Assign)) {
            if (at(Tok::LBrace)) parseBraceInit(s->varDecl->fieldInits);
            else s->varDecl->init = parseExpr();
        }
        expect(Tok::Semicolon, "';'");
        return s;
    }
    if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected variable name"); ok_ = false; return nullptr; }
    s->varDecl->name = next().text;
    varNames_.insert(s->varDecl->name);

    // 数组声明: T name[N] 或 T name[N][M]
    if (accept(Tok::LBracket)) {
        if (at(Tok::Int)) {
            s->varDecl->arraySize = static_cast<int>(next().intVal);
        } else {
            Diag::error(peek().loc, "array size must be a constant integer");
            ok_ = false;
        }
        expect(Tok::RBracket, "']'");
        // 二维数组：[N][M] → 扁平 N*M，行宽 M
        if (accept(Tok::LBracket)) {
            if (at(Tok::Int)) {
                const int m = static_cast<int>(next().intVal);
                s->varDecl->arrayDim2 = m;
                s->varDecl->arraySize *= m;
            } else {
                Diag::error(peek().loc, "array size must be a constant integer");
                ok_ = false;
            }
            expect(Tok::RBracket, "']'");
        }
    }

    if (accept(Tok::Assign)) {
        // C 常见：char s[N] = "text" —— 展开为逐字节初始化
        if (s->varDecl->arraySize > 0 && at(Tok::Str)) {
            const Token st = next();
            const size_t n = std::min<size_t>(st.text.size(), static_cast<size_t>(s->varDecl->arraySize));
            for (size_t k = 0; k < n; ++k) {
                auto lit = std::make_unique<Expr>(ExprKind::IntLit, st.loc);
                lit->intVal = static_cast<unsigned char>(st.text[k]);
                s->varDecl->fieldInits.push_back(std::move(lit));
            }
        } else if (at(Tok::LBrace)) {
            // 结构体/数组初始化 {a, b, ...}（支持二维嵌套 {{..},{..}}，展平）
            std::function<void(std::vector<ExprPtr>&)> parseInitList = [&](std::vector<ExprPtr>& out) {
                if (!expect(Tok::LBrace, "'{'")) return;
                while (!at(Tok::RBrace) && !at(Tok::End)) {
                    if (at(Tok::LBrace)) parseInitList(out);
                    else out.push_back(parseExpr());
                    if (!accept(Tok::Comma)) break;
                }
                expect(Tok::RBrace, "'}'");
            };
            parseInitList(s->varDecl->fieldInits);
        } else {
            s->varDecl->init = parseExpr();
        }
    }
    // C 多声明符：u32 i = 0, j = 9; —— 额外声明符作为同级语句交给 parseBlock
    while (accept(Tok::Comma)) {
        auto extra = std::make_unique<Stmt>(StmtKind::VarDecl, peek().loc);
        extra->varDecl = std::make_unique<VarDeclStmt>();
        extra->varDecl->isConst = s->varDecl->isConst;
        extra->varDecl->isStatic = s->varDecl->isStatic;
        extra->varDecl->typeName = s->varDecl->typeName;
        if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected variable name"); ok_ = false; break; }
        extra->varDecl->name = next().text;
        varNames_.insert(extra->varDecl->name);
        if (accept(Tok::LBracket)) {
            if (at(Tok::Int)) extra->varDecl->arraySize = static_cast<int>(next().intVal);
            expect(Tok::RBracket, "']'");
        }
        if (accept(Tok::Assign)) {
            if (extra->varDecl->arraySize > 0 && at(Tok::Str)) {
                const Token st = next();
                for (size_t k = 0; k < std::min<size_t>(st.text.size(), static_cast<size_t>(extra->varDecl->arraySize)); ++k) {
                    auto lit = std::make_unique<Expr>(ExprKind::IntLit, st.loc);
                    lit->intVal = static_cast<unsigned char>(st.text[k]);
                    extra->varDecl->fieldInits.push_back(std::move(lit));
                }
            } else if (at(Tok::LBrace)) {
                next();
                while (!at(Tok::RBrace) && !at(Tok::End)) {
                    extra->varDecl->fieldInits.push_back(parseExpr());
                    if (!accept(Tok::Comma)) break;
                }
                expect(Tok::RBrace, "'}'");
            } else {
                extra->varDecl->init = parseExpr();
            }
        }
        pendingStmts_.push_back(std::move(extra));
    }
    expect(Tok::Semicolon, "';'");
    return s;
}

StmtPtr Parser::parseReturn() {
    auto s = std::make_unique<Stmt>(StmtKind::Return, next().loc); // return
    if (!at(Tok::Semicolon)) s->expr = parseExpr();
    expect(Tok::Semicolon, "';'");
    return s;
}

StmtPtr Parser::parseExprStmt() {
    auto s = std::make_unique<Stmt>(StmtKind::ExprStmt, peek().loc);
    s->expr = parseCommaExpr();   // 语句位置允许逗号运算符
    expect(Tok::Semicolon, "';'");
    return s;
}

// ---------------- 表达式 ----------------
ExprPtr Parser::binary(ExprPtr lhs, Tok op, ExprPtr rhs, const SourceLoc& loc) {
    BinaryOp b;
    switch (op) {
        case Tok::Plus: b = BinaryOp::Add; break;
        case Tok::Minus: b = BinaryOp::Sub; break;
        case Tok::Star: b = BinaryOp::Mul; break;
        case Tok::Slash: b = BinaryOp::Div; break;
        case Tok::Percent: b = BinaryOp::Mod; break;
        case Tok::Shl: b = BinaryOp::Shl; break;
        case Tok::Shr: b = BinaryOp::Shr; break;
        case Tok::Amp: b = BinaryOp::And; break;
        case Tok::Pipe: b = BinaryOp::Or; break;
        case Tok::Caret: b = BinaryOp::Xor; break;
        case Tok::Lt: b = BinaryOp::Lt; break;
        case Tok::Le: b = BinaryOp::Le; break;
        case Tok::Gt: b = BinaryOp::Gt; break;
        case Tok::Ge: b = BinaryOp::Ge; break;
        case Tok::EqEq: b = BinaryOp::Eq; break;
        case Tok::BangEq: b = BinaryOp::Ne; break;
        case Tok::AmpAmp: b = BinaryOp::LogAnd; break;
        case Tok::PipePipe: b = BinaryOp::LogOr; break;
        default: return lhs;
    }
    auto e = std::make_unique<Expr>(ExprKind::Binary, loc);
    e->binOp = b;
    e->lhs = std::move(lhs);
    e->rhs = std::move(rhs);
    return e;
}

ExprPtr Parser::parseExpr() { return parseAssign(); }

ExprPtr Parser::parseCommaExpr() {
    auto e = parseExpr();
    while (accept(Tok::Comma)) {
        auto rhs = parseExpr();
        auto b = std::make_unique<Expr>(ExprKind::Binary, e->loc);
        b->binOp = BinaryOp::Comma;
        b->lhs = std::move(e);
        b->rhs = std::move(rhs);
        e = std::move(b);
    }
    return e;
}

ExprPtr Parser::parseAssign() {
    ExprPtr lhs = parseTernary();
    const Token& t = peek();
    AssignOp op;
    switch (t.kind) {
        case Tok::Assign: op = AssignOp::Assign; break;
        case Tok::PlusEq: op = AssignOp::Add; break;
        case Tok::MinusEq: op = AssignOp::Sub; break;
        case Tok::StarEq: op = AssignOp::Mul; break;
        case Tok::SlashEq: op = AssignOp::Div; break;
        case Tok::PercentEq: op = AssignOp::Mod; break;
        case Tok::ShlEq: op = AssignOp::Shl; break;
        case Tok::ShrEq: op = AssignOp::Shr; break;
        case Tok::AmpEq: op = AssignOp::And; break;
        case Tok::PipeEq: op = AssignOp::Or; break;
        case Tok::CaretEq: op = AssignOp::Xor; break;
        default: return lhs;
    }
    next();
    ExprPtr rhs = parseAssign();
    if (op == AssignOp::Assign) {
        auto e = std::make_unique<Expr>(ExprKind::Assign, t.loc);
        e->lhs = std::move(lhs);
        e->rhs = std::move(rhs);
        return e;
    }
    auto e = std::make_unique<Expr>(ExprKind::CompoundAssign, t.loc);
    e->asOp = op;
    e->lhs = std::move(lhs);
    e->rhs = std::move(rhs);
    return e;
}

ExprPtr Parser::parseTernary() {
    ExprPtr c = parseLogOr();
    if (at(Tok::Question)) {
        SourceLoc loc = next().loc;
        ExprPtr a = parseExpr();
        if (!expect(Tok::Colon, "':'")) return c;
        ExprPtr b = parseAssign();
        auto e = std::make_unique<Expr>(ExprKind::Ternary, loc);
        e->cond = std::move(c);
        e->thenExpr = std::move(a);
        e->elseExpr = std::move(b);
        return e;
    }
    return c;
}

ExprPtr Parser::parseLogOr() {
    ExprPtr lhs = parseLogAnd();
    while (at(Tok::PipePipe)) {
        SourceLoc loc = next().loc;
        lhs = binary(std::move(lhs), Tok::PipePipe, parseLogAnd(), loc);
    }
    return lhs;
}
ExprPtr Parser::parseLogAnd() {
    ExprPtr lhs = parseBitOr();
    while (at(Tok::AmpAmp)) {
        SourceLoc loc = next().loc;
        lhs = binary(std::move(lhs), Tok::AmpAmp, parseBitOr(), loc);
    }
    return lhs;
}
ExprPtr Parser::parseBitOr() {
    ExprPtr lhs = parseBitXor();
    while (at(Tok::Pipe)) {
        SourceLoc loc = next().loc;
        lhs = binary(std::move(lhs), Tok::Pipe, parseBitXor(), loc);
    }
    return lhs;
}
ExprPtr Parser::parseBitXor() {
    ExprPtr lhs = parseBitAnd();
    while (at(Tok::Caret)) {
        SourceLoc loc = next().loc;
        lhs = binary(std::move(lhs), Tok::Caret, parseBitAnd(), loc);
    }
    return lhs;
}
ExprPtr Parser::parseBitAnd() {
    ExprPtr lhs = parseEquality();
    while (at(Tok::Amp)) {
        SourceLoc loc = next().loc;
        lhs = binary(std::move(lhs), Tok::Amp, parseEquality(), loc);
    }
    return lhs;
}
ExprPtr Parser::parseEquality() {
    ExprPtr lhs = parseRelational();
    while (at(Tok::EqEq) || at(Tok::BangEq)) {
        SourceLoc loc = peek().loc;
        Tok op = next().kind;
        lhs = binary(std::move(lhs), op, parseRelational(), loc);
    }
    return lhs;
}
ExprPtr Parser::parseRelational() {
    ExprPtr lhs = parseShift();
    while (at(Tok::Lt) || at(Tok::Le) || at(Tok::Gt) || at(Tok::Ge)) {
        SourceLoc loc = peek().loc;
        Tok op = next().kind;
        lhs = binary(std::move(lhs), op, parseShift(), loc);
    }
    return lhs;
}
ExprPtr Parser::parseShift() {
    ExprPtr lhs = parseAdditive();
    while (at(Tok::Shl) || at(Tok::Shr)) {
        SourceLoc loc = peek().loc;
        Tok op = next().kind;
        lhs = binary(std::move(lhs), op, parseAdditive(), loc);
    }
    return lhs;
}
ExprPtr Parser::parseAdditive() {
    ExprPtr lhs = parseMultiplicative();
    while (at(Tok::Plus) || at(Tok::Minus)) {
        SourceLoc loc = peek().loc;
        Tok op = next().kind;
        lhs = binary(std::move(lhs), op, parseMultiplicative(), loc);
    }
    return lhs;
}
ExprPtr Parser::parseMultiplicative() {
    ExprPtr lhs = parseUnary();
    while (at(Tok::Star) || at(Tok::Slash) || at(Tok::Percent)) {
        SourceLoc loc = peek().loc;
        Tok op = next().kind;
        lhs = binary(std::move(lhs), op, parseUnary(), loc);
    }
    return lhs;
}

ExprPtr Parser::parseUnary() {
    const Token& t = peek();
    switch (t.kind) {
        case Tok::Bang: {
            next();
            auto e = std::make_unique<Expr>(ExprKind::Unary, t.loc);
            e->unOp = UnaryOp::Not;
            e->lhs = parseUnary();
            return e;
        }
        case Tok::Tilde: {
            next();
            auto e = std::make_unique<Expr>(ExprKind::Unary, t.loc);
            e->unOp = UnaryOp::BitNot;
            e->lhs = parseUnary();
            return e;
        }
        case Tok::Minus: {
            next();
            // 负数直接字面量：-123
            const Token& n = peek();
            if (n.kind == Tok::Int) {
                next();
                auto lit = std::make_unique<Expr>(ExprKind::IntLit, n.loc);
                lit->intVal = n.intVal;
                lit->name = "neg"; // 标记：负数
                auto e = std::make_unique<Expr>(ExprKind::Unary, t.loc);
                e->unOp = UnaryOp::Neg;
                e->lhs = std::move(lit);
                return e;
            }
            auto e = std::make_unique<Expr>(ExprKind::Unary, t.loc);
            e->unOp = UnaryOp::Neg;
            e->lhs = parseUnary();
            return e;
        }
        case Tok::Plus: {
            next();
            auto e = std::make_unique<Expr>(ExprKind::Unary, t.loc);
            e->unOp = UnaryOp::Pos;
            e->lhs = parseUnary();
            return e;
        }
        case Tok::Amp: {
            next();
            auto e = std::make_unique<Expr>(ExprKind::Unary, t.loc);
            e->unOp = UnaryOp::AddrOf;
            e->lhs = parseUnary();
            return e;
        }
        case Tok::Star: {
            next();
            auto e = std::make_unique<Expr>(ExprKind::Unary, t.loc);
            e->unOp = UnaryOp::Deref;
            e->lhs = parseUnary();
            return e;
        }
        case Tok::Inc: case Tok::Dec: {
            next();
            auto e = std::make_unique<Expr>(ExprKind::IncDec, t.loc);
            e->unOp = (t.kind == Tok::Inc) ? UnaryOp::PreInc : UnaryOp::PreDec;
            e->postfix = false;
            e->lhs = parseUnary();
            return e;
        }
        case Tok::KwNew: return parseNew();
        case Tok::KwSizeof: return parseSizeof();
        case Tok::LParen: {
            // 可能是类型转换 (T)expr
            const Token& n1 = peek(1);
            // Ident 转型仅当该名字是已声明的类型（struct/protocol/component/泛型名除外），
            // 避免把 (var).x 误判为转型
            auto isBuiltinTypeName = [](const std::string& nm) {
                static const std::set<std::string> kBuiltin{
                    "ptr", "u8", "u16", "u32", "u64", "i8", "i16", "i32", "i64",
                    "f64", "bool", "char", "int", "unsigned", "long", "short", "double", "float"};
                return kBuiltin.count(nm) > 0;
            };
            bool identIsType = n1.kind == Tok::Ident &&
                               (typeNames_.count(n1.text) > 0 || isBuiltinTypeName(n1.text));
            if ((isTypeToken(n1)) || (n1.kind == Tok::KwVoid) || (n1.kind == Tok::KwEnt) ||
                (identIsType && (at(Tok::Star, 2) || at(Tok::RParen, 2)))) {
                // 前瞻：Type ')' 后跟表达式
                size_t save = pos_;
                next(); // (
                std::string tn; Type* t2 = nullptr;
                if (parseTypeName(tn, t2)) {
                    if (at(Tok::RParen)) {
                        next();
                        ExprPtr inner = parseUnary();
                        auto e = std::make_unique<Expr>(ExprKind::Cast, t.loc);
                        e->name = tn;
                        e->lhs = std::move(inner);
                        return applyPostfix(std::move(e));
                    }
                }
                pos_ = save;
            }
            // 普通括号：解析后继续处理后缀（(var).x 等）
            next();
            ExprPtr inner = parseExpr();
            if (!expect(Tok::RParen, "')'")) return nullptr;
            return applyPostfix(std::move(inner));
        }
        default: return parsePostfix();
    }
}

ExprPtr Parser::parsePostfix() {
    return applyPostfix(parsePrimary());
}

// 对已有表达式继续处理后缀（.x / ->x / [i] / (args) / ++ / -- / 泛型调用）
ExprPtr Parser::applyPostfix(ExprPtr e) {
    for (;;) {
        // 泛型调用消歧：ident < T1, T2, ... > ( args )；< 也可能是不等号，试探后回退
        if (e && e->kind == ExprKind::VarRef && at(Tok::Lt)) {
            const size_t save = pos_;
            next(); // <
            std::vector<std::string> targs;
            bool okTy = true;
            for (;;) {
                std::string tn;
                Type* dummy = nullptr;
                if (!parseTypeName(tn, dummy)) { okTy = false; break; }
                targs.push_back(tn);
                if (accept(Tok::Comma)) continue;
                if (accept(Tok::Gt)) break;
                okTy = false;
                break;
            }
            if (okTy && at(Tok::LParen)) {
                auto gc = std::make_unique<Expr>(ExprKind::GenericCall, e->loc);
                gc->tmplName = e->name;
                gc->typeArgs = targs;
                if (!targs.empty()) gc->name = targs[0];
                next(); // (
                while (!at(Tok::RParen) && !at(Tok::End)) {
                    gc->args.push_back(parseExpr());
                    if (!accept(Tok::Comma)) break;
                }
                expect(Tok::RParen, "')'");
                e = std::move(gc);
                continue;
            }
            pos_ = save;
        }
        if (at(Tok::LParen)) {
            e = parseCallArgs(std::move(e));
        } else if (at(Tok::LBracket)) {
            SourceLoc loc = next().loc;
            ExprPtr idx = parseExpr();
            expect(Tok::RBracket, "']'");
            auto i = std::make_unique<Expr>(ExprKind::Index, loc);
            i->lhs = std::move(e);
            i->rhs = std::move(idx);
            e = std::move(i);
        } else if (at(Tok::Dot) || at(Tok::Arrow)) {
            SourceLoc loc = peek().loc;
            bool isArrow = at(Tok::Arrow);
            next();
            if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected member name"); ok_ = false; return nullptr; }
            std::string mname = next().text;
            auto m = std::make_unique<Expr>(ExprKind::Member, loc);
            m->name = mname;
            m->lhs = std::move(e);
            m->intVal = isArrow ? 1 : 0; // 复用 intVal 标记 -> 还是 .
            e = std::move(m);
        } else if (at(Tok::Inc) || at(Tok::Dec)) {
            SourceLoc loc = peek().loc;
            Tok incTok = peek().kind;
            next();
            auto inc = std::make_unique<Expr>(ExprKind::IncDec, loc);
            inc->unOp = (incTok == Tok::Inc) ? UnaryOp::PostInc : UnaryOp::PostDec;
            inc->postfix = true;
            inc->lhs = std::move(e);
            e = std::move(inc);
        } else {
            break;
        }
    }
    return e;
}

ExprPtr Parser::parseGenericCall(const Token& identTok) {
    // ident < Type1, Type2, ... > ( args )
    next(); // <
    std::vector<std::string> targs;
    for (;;) {
        std::string tn; Type* t = nullptr;
        if (!parseTypeName(tn, t)) { ok_ = false; return nullptr; }
        targs.push_back(tn);
        if (accept(Tok::Comma)) continue;
        break;
    }
    if (!expect(Tok::Gt, "'>'")) return nullptr;
    auto e = std::make_unique<Expr>(ExprKind::GenericCall, identTok.loc);
    e->tmplName = identTok.text;
    e->typeArgs = targs;
    if (!targs.empty()) e->name = targs[0]; // 泛型参数类型名（兼容）
    if (accept(Tok::LParen)) {
        while (!at(Tok::RParen) && !at(Tok::End)) {
            e->args.push_back(parseExpr());
            if (!accept(Tok::Comma)) break;
        }
        expect(Tok::RParen, "')'");
    }
    return e;
}

ExprPtr Parser::parseCallArgs(ExprPtr callee) {
    // callee 是 VarRef（名字）或 Member（obj.method）
    SourceLoc loc = peek().loc;
    auto call = std::make_unique<Expr>(ExprKind::Call, loc);
    if (callee && callee->kind == ExprKind::Member) {
        call->kind = ExprKind::MethodCall;
        call->lhs = std::move(callee->lhs);
        call->name = callee->name;
        call->intVal = callee->intVal; // 标记 ->/.
    } else if (callee && callee->kind == ExprKind::VarRef) {
        call->callee = callee->name;
        call->loc = callee->loc;
    } else if (callee) {
        // 间接调用：任意表达式作为被调对象（函数指针数组元素等）
        call->lhs = std::move(callee);
        call->loc = call->lhs->loc;
    } else {
        Diag::error(loc, "cannot call this expression");
        ok_ = false;
        while (!at(Tok::RParen) && !at(Tok::End)) parseExpr();
        if (at(Tok::RParen)) next();
        return nullptr;
    }
    next(); // (
    while (!at(Tok::RParen) && !at(Tok::End)) {
        call->args.push_back(parseExpr());
        if (!accept(Tok::Comma)) break;
    }
    expect(Tok::RParen, "')'");
    return call;
}

ExprPtr Parser::parseNew() {
    auto e = std::make_unique<Expr>(ExprKind::New, next().loc); // new
    std::string tn; Type* t = nullptr;
    if (!parseTypeName(tn, t)) { ok_ = false; return nullptr; }
    e->name = tn;
    if (at(Tok::LBracket)) {
        next();
        e->rhs = parseExpr(); // 长度
        expect(Tok::RBracket, "']'");
    } else {
        // new T —— 单个对象
        auto one = std::make_unique<Expr>(ExprKind::IntLit, e->loc);
        one->intVal = 1;
        e->rhs = std::move(one);
    }
    return e;
}

ExprPtr Parser::parseSizeof() {
    auto e = std::make_unique<Expr>(ExprKind::Sizeof, next().loc); // sizeof
    if (!expect(Tok::LParen, "'('")) return nullptr;
    // 尝试类型
    const Token& t = peek();
    if (isTypeToken(t) || t.kind == Tok::KwVoid || t.kind == Tok::KwEnt ||
        (t.kind == Tok::Ident && typeNames_.count(t.text))) {
        std::string tn; Type* tt = nullptr;
        if (parseTypeName(tn, tt)) {
            if (accept(Tok::RParen)) {
                e->name = tn;
                return e;
            }
        }
    }
    e->lhs = parseExpr();
    expect(Tok::RParen, "')'");
    return e;
}

ExprPtr Parser::parsePrimary() {
    const Token& t = peek();
    // 闭包字面量：|a, b| expr  或  |u32 a, u32 b| { ... }
    if (t.kind == Tok::Pipe) {
        auto e = std::make_unique<Expr>(ExprKind::Lambda, t.loc);
        next();   // |
        while (!at(Tok::Pipe) && !at(Tok::End)) {
            LambdaParam lp;
            if (isTypeToken(peek()) && at(Tok::Ident, 1)) {
                std::string tn; Type* tp = nullptr;
                if (!parseTypeName(tn, tp)) { ok_ = false; return e; }
                lp.typeName = tn;
            }
            if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected lambda parameter name"); ok_ = false; return e; }
            lp.name = next().text;
            e->lambdaParams.push_back(lp);
            if (!accept(Tok::Comma)) break;
        }
        if (!expect(Tok::Pipe, "'|'")) { ok_ = false; return e; }
        {
            const std::set<std::string> savedLocals = varNames_;
            for (auto& lp : e->lambdaParams) if (!lp.name.empty()) varNames_.insert(lp.name);
            if (at(Tok::LBrace)) {
                e->lambdaBody = parseBlock();
            } else {
                e->lambdaExpr = parseExpr();
            }
            varNames_ = savedLocals;
        }
        return e;
    }
    switch (t.kind) {
        case Tok::Int: {
            next();
            auto e = std::make_unique<Expr>(ExprKind::IntLit, t.loc);
            e->intVal = t.intVal;
            return e;
        }
        case Tok::Float: {
            next();
            auto e = std::make_unique<Expr>(ExprKind::FloatLit, t.loc);
            e->floatVal = t.floatVal;
            return e;
        }
        case Tok::Str: {
            next();
            auto e = std::make_unique<Expr>(ExprKind::StrLit, t.loc);
            e->strVal = t.text;
            while (at(Tok::Str)) e->strVal += next().text;   // C：相邻字面量拼接
            return e;
        }
        case Tok::Char: {
            next();
            auto e = std::make_unique<Expr>(ExprKind::CharLit, t.loc);
            e->intVal = t.intVal;
            return e;
        }
        case Tok::KwTrue: {
            next();
            auto e = std::make_unique<Expr>(ExprKind::BoolLit, t.loc);
            e->intVal = 1;
            return e;
        }
        case Tok::KwFalse: {
            next();
            auto e = std::make_unique<Expr>(ExprKind::BoolLit, t.loc);
            e->intVal = 0;
            return e;
        }
        case Tok::KwNull: {
            next();
            return std::make_unique<Expr>(ExprKind::NullLit, t.loc);
        }
        case Tok::Ident: {
            // 编译期反射内建：field_offset(T, member) / field_count(T) / field_name(T, idx)
            if ((t.text == "field_offset" || t.text == "field_count" || t.text == "field_name") &&
                at(Tok::LParen, 1)) {
                const std::string fn = t.text;
                const SourceLoc loc = t.loc;
                next();   // 名字
                next();   // (
                ExprKind kind = fn == "field_offset" ? ExprKind::FieldOffset
                              : fn == "field_count"  ? ExprKind::FieldCount
                                                     : ExprKind::FieldName;
                auto e = std::make_unique<Expr>(kind, loc);
                std::string tn; Type* tt = nullptr;
                if (!parseTypeName(tn, tt)) { ok_ = false; return e; }
                e->name = tn;
                if (kind == ExprKind::FieldCount) {
                    expect(Tok::RParen, "')'");
                    return e;
                }
                if (!expect(Tok::Comma, "','")) { ok_ = false; return e; }
                if (kind == ExprKind::FieldOffset) {
                    if (!at(Tok::Ident)) { Diag::error(peek().loc, "expected field name"); ok_ = false; return e; }
                    e->strVal = next().text;
                } else {
                    e->lhs = parseExpr();
                }
                expect(Tok::RParen, "')'");
                return e;
            }
            auto ec = enumConsts_.find(t.text);
            if (ec != enumConsts_.end()) {
                next();
                auto e = std::make_unique<Expr>(ExprKind::IntLit, t.loc);
                e->intVal = static_cast<uint64_t>(ec->second);
                return e;
            }
            next();
            auto e = std::make_unique<Expr>(ExprKind::VarRef, t.loc);
            e->name = t.text;
            return e;
        }
        case Tok::LParen: {
            next();
            ExprPtr inner = parseExpr();
            expect(Tok::RParen, "')'");
            return inner;
        }
        default:
            Diag::error(t.loc, "unexpected token in expression");
            ok_ = false;
            return nullptr;
    }
}

} // namespace j8
