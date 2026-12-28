// codegen2.inc — 表达式代码生成（由 codegen.cpp 尾部 include，已在 namespace j8 内）
// 所有函数都是 CodeGen 的成员方法定义。

// ---------------- 辅助 ----------------
static VarSlot* findSlot(FuncInstance* inst, const std::string& name) {
    for (auto& [id, s] : inst->slots) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

static bool isComparison(BinaryOp op) {
    return op == BinaryOp::Lt || op == BinaryOp::Le || op == BinaryOp::Gt ||
           op == BinaryOp::Ge || op == BinaryOp::Eq || op == BinaryOp::Ne;
}

// ---------- dl_reg / dl_call：签名串 "rettype(arg1,arg2,...)" 解析 ----------
static bool dlParseSig(const std::string& s, std::string& ret, std::vector<std::string>& args) {
    size_t lp = s.find('(');
    if (lp == std::string::npos || s.empty() || s.back() != ')') return false;
    ret = s.substr(0, lp);
    std::string a = s.substr(lp + 1, s.size() - lp - 2);
    if (!a.empty()) {
        size_t start = 0;
        while (true) {
            size_t comma = a.find(',', start);
            args.push_back(a.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
    return true;
}
// 返回类型宽度的 .j8 表示；nullptr = void（无返回值）。ptr 按 u64 宽度处理。
static Type* dlTypeByName(const std::string& t) {
    if (t == "u8" || t == "i8") return Type::make(TypeKind::U8);
    if (t == "u16" || t == "i16") return Type::make(TypeKind::U16);
    if (t == "u32") return Type::make(TypeKind::U32);
    if (t == "i32") return Type::make(TypeKind::I32);
    if (t == "u64") return Type::make(TypeKind::U64);
    if (t == "i64") return Type::make(TypeKind::I64);
    if (t == "f64") return Type::make(TypeKind::F64);
    if (t == "ptr") return Type::make(TypeKind::U64);
    return nullptr;
}
// 前向声明：autoExternIndex 定义在文件后部
static int autoExternIndex(Sema* sema, const std::string& name);

static Type* commonArithType(Type* a, Type* b) {
    if (!a || !b) return Type::make(TypeKind::U64);
    auto norm = [](Type* t) -> Type* {
        if (t->kind == TypeKind::Bool || t->kind == TypeKind::Char) return Type::make(TypeKind::U8);
        if (t->kind == TypeKind::Ent) return Type::make(TypeKind::U32);
        return t;
    };
    a = norm(a);
    b = norm(b);
    if (a->isFloat() || b->isFloat()) return Type::make(TypeKind::F64);
    if (a->isInt() && b->isInt()) {
        int wa = typeWidth(a), wb = typeWidth(b);
        if (wa == wb) return (a->isSigned() == b->isSigned()) ? a : (a->isSigned() ? b : a);
        return wa > wb ? a : b;
    }
    return Type::make(TypeKind::U64);
}

int CodeGen::tempOffset(FuncInstance* inst, int k) { return inst->tempBase + 8 * k; }

bool CodeGen::needsStructRetCopy(Expr* e) {
    if (!e || !e->type || !e->type->isStruct()) return false;
    if (e->kind != ExprKind::Call && e->kind != ExprKind::MethodCall &&
        e->kind != ExprKind::GenericCall) return false;
    if (!e->resolved) return false;
    if (e->kind == ExprKind::GenericCall) {
        const std::string& n = e->tmplName;
        if (n == "get" || n == "has" || n == "add" || n == "remove" ||
            n == "run" || n == "spawn" || n == "despawn" || n == "alive" ||
            n == "entity_count") return false;
    }
    return true;
}

int CodeGen::structRetBuf(FuncInstance* inst, Expr* e) {
    auto it = inst->structRetBufs.find(e);
    return it == inst->structRetBufs.end() ? -1 : it->second;
}

void CodeGen::planStructRetTemps() {
    for (auto* inst : sema_->instances) {
        if (!inst) continue;
        inst->structRetBase = inst->tempBase + 400;
        inst->structRetBytes = 0;
        inst->structRetBufs.clear();
        inst->structRetPlanned = false;
        auto add = [&](Expr* e) {
            if (!needsStructRetCopy(e)) return;
            const int sz = sema_->sizeOf(e->type);
            if (sz <= 0) return;
            if (!inst->structRetPlanned) {
                inst->structRetPlanned = true;
                inst->structRetBytes = 0;
            }
            const int off = inst->structRetBase + inst->structRetBytes;
            inst->structRetBufs[e] = off;
            inst->structRetBytes += (sz + 7) & ~7;
        };
        std::function<void(Expr*)> we;
        std::function<void(Stmt*)> ws;
        we = [&](Expr* e) {
            if (!e) return;
            if (e->kind == ExprKind::Call || e->kind == ExprKind::MethodCall ||
                e->kind == ExprKind::GenericCall) add(e);
            we(e->lhs.get()); we(e->rhs.get()); we(e->cond.get());
            we(e->thenExpr.get()); we(e->elseExpr.get());
            for (auto& a : e->args) we(a.get());
            we(e->lambdaExpr.get());
            if (e->lambdaBody) ws(e->lambdaBody.get());
        };
        ws = [&](Stmt* s) {
            if (!s) return;
            we(s->cond.get()); we(s->init.get()); we(s->step.get()); we(s->expr.get());
            if (s->varDecl) {
                we(s->varDecl->init.get());
                for (auto& f : s->varDecl->fieldInits) we(f.get());
            }
            if (s->forVar) {
                we(s->forVar->init.get());
                for (auto& f : s->forVar->fieldInits) we(f.get());
            }
            for (auto& b : s->body) ws(b.get());
            ws(s->single.get());
            for (auto& c : s->cases) ws(c.body.get());
            ws(s->defaultBody.get());
            ws(s->catchBody.get());
        };
        ws(inst->compileBody);
        if (inst->structRetPlanned) {
            inst->localBytes = (inst->structRetBase - (inst->retBytes + inst->paramBytes)) +
                               inst->structRetBytes;
        }
    }
}

void CodeGen::emitStructRetCopy(Expr* e, FuncInstance* inst) {
    const int off = structRetBuf(inst, e);
    if (off < 0) return;
    const int sz = sema_->sizeOf(e->type);
    if (sz <= 0) return;
    // 调用前已压入缓冲区地址，调用后栈为 [bufAddr][srcPtr]
    popReg(0, 8);
    popReg(1, 8);
    storeSlot(0, 8, tempOffset(inst, 0));
    storeSlot(1, 8, tempOffset(inst, 1));
    ins(OP_MEMCPY, "1 " + std::to_string(tempOffset(inst, 1)) +
                   " 1 " + std::to_string(tempOffset(inst, 0)) +
                   " " + std::to_string(sz));
    pushReg(1, 8);   // 返回指向调用者帧内稳定副本的指针
}

void CodeGen::collectLabels(Stmt* s, FuncInstance* inst) {
    if (!s) return;
    if (s->kind == StmtKind::Label) {
        if (!gotoLabels_.count(s->jumpLabel))
            gotoLabels_[s->jumpLabel] = newLabel("L_" + s->jumpLabel);
    }
    for (auto& b : s->body) collectLabels(b.get(), inst);
    collectLabels(s->single.get(), inst);
    collectLabels(s->catchBody.get(), inst);
    for (auto& c : s->cases) collectLabels(c.body.get(), inst);
    collectLabels(s->defaultBody.get(), inst);
}

void CodeGen::emitFunction(FuncInstance* inst, int idx, bool counting) {
    curFuncIdx_ = idx;
    gotoLabels_.clear();
    definedLabels_.clear();
    collectLabels(inst->compileBody, inst);
    if (!counting && getenv("J8_DEBUG_LAYOUT")) {
        fprintf(stderr, "[layout %s] retB=%d paramB=%d localB=%d userLocalB=%d tempBase=%d main=%d\n",
                inst->key.c_str(), inst->retBytes, inst->paramBytes, inst->localBytes,
                inst->userLocalBytes, inst->tempBase, (int)inst->isMain);
        for (auto& [id, vs] : inst->slots)
            fprintf(stderr, "    slot %d: name=%s off=%d w=%d param=%d\n", id, vs.name.c_str(), vs.offset, vs.width, (int)vs.isParam);
    }
    if (!counting) {
        em_.comment("=== function " + inst->key + " @ " + std::to_string(codeOff_[idx]) + " ===");
        // -g：函数序言归属到声明行（在声明行下断点可停在入口）
        em_.setLoc(inst->fn ? inst->fn->loc : SourceLoc{});
    }
    emitPrologue(inst);
    em_.clearLoc();
    if (inst->compileBody) {
        if (inst->compileBody->kind == StmtKind::Block) {
            emitStmts(inst->compileBody->body, inst);
        } else {
            emitStmt(inst->compileBody, inst);
        }
    }
    em_.clearLoc();
    emitReturn(inst);   // 兜底返回（不可达时无害）
}

// ---------------- 表达式 ----------------
void CodeGen::emitExpr(Expr* e, FuncInstance* inst) {
    if (!e) return;
    Type* t = e->type;
    switch (e->kind) {
        case ExprKind::IntLit: {
            int w = typeWidth(t);
            if (w <= 0) w = 8;
            pushConst(w, e->intVal);
            break;
        }
        case ExprKind::FloatLit: {
            uint64_t bits;
            std::memcpy(&bits, &e->floatVal, 8);
            pushConst(8, bits);
            break;
        }
        case ExprKind::BoolLit: case ExprKind::CharLit:
            pushConst(1, e->intVal);
            break;
        case ExprKind::NullLit:
            pushConst(8, 0);
            break;
        case ExprKind::StrLit: {
            int rel = stringRelOff_.count(e->strVal) ? stringRelOff_[e->strVal] : 0;
            uint64_t abs = static_cast<uint64_t>(dataStart_) + static_cast<uint64_t>(rel);
            pushReg(kBcBase, 8);
            insT(OP_MOVI, kRegMovi(VmNum::U64), "R1, " + std::to_string(abs));
            pushReg(1, 8);
            insT(OP_ADD, TD_PTR);
            break;
        }
        case ExprKind::FuncAddr: {
            // 统一闭包句柄：返回指向堆上 {u64 fn, u64 env} 16 字节块的 8 字节指针
            const int hSlot = tempOffset(inst, 2);
            const int fnSlot = tempOffset(inst, 11);
            ins(OP_NEW_ARRAY, "16 " + std::to_string(hSlot), "fn handle");
            ins(OP_FUNC_ADDR, std::to_string(e->fnIdx));
            popReg(0, 8);
            storeSlot(0, 8, fnSlot);
            // *(handle + 0) = fn
            loadSlot(1, 8, hSlot);
            storeSlot(1, 8, tempOffset(inst, 12));
            loadSlot(0, 8, fnSlot);
            storePtr(0, 8, tempOffset(inst, 12));

            // 构造 env 指针（无捕获则 0）
            const int envSlot = tempOffset(inst, 4);
            if (!e->closureCaps.empty()) {
                const int envBytes = (int)e->closureCaps.size() * 8;
                ins(OP_NEW_ARRAY, std::to_string(envBytes) + " " + std::to_string(envSlot), "closure env");
                for (auto& c : e->closureCaps) {
                    Expr vr(ExprKind::VarRef, e->loc);
                    vr.name = c.outerName;
                    VarSlot* ov = nullptr;
                    for (auto& [sid3, sl3] : inst->slots)
                        if (sl3.name == c.outerName) { ov = &sl3; break; }
                    vr.type = ov ? ov->type : nullptr;
                    const int w = c.width;
                    emitExpr(&vr, inst);
                    popReg(2, w);
                    storeSlot(2, 8, tempOffset(inst, 13));
                    loadSlot(1, 8, envSlot);
                    pushReg(1, 8);
                    pushConst(8, static_cast<uint64_t>(c.off));
                    insT(OP_ADD, TD_PTR);
                    popReg(1, 8);
                    storeSlot(1, 8, tempOffset(inst, 14));
                    loadSlot(2, 8, tempOffset(inst, 13));
                    storePtr(2, w, tempOffset(inst, 14));
                }
            } else {
                pushConst(8, 0);
                popReg(0, 8);
                storeSlot(0, 8, envSlot);
            }
            // *(handle + 8) = env
            loadSlot(1, 8, hSlot);
            pushReg(1, 8);
            pushConst(8, 8);
            insT(OP_ADD, TD_PTR);
            popReg(1, 8);
            storeSlot(1, 8, tempOffset(inst, 12));
            loadSlot(0, 8, envSlot);
            storePtr(0, 8, tempOffset(inst, 12));

            loadSlot(0, 8, hSlot);
            pushReg(0, 8);
            break;
        }
        case ExprKind::VarRef: {
            VarSlot* vs = findSlot(inst, e->name);
            if (!vs) {
                auto gi = sema_->globals.find(e->name);
                if (gi != sema_->globals.end()) vs = &gi->second;
            }
            if (!vs) { pushConst(8, 0); break; }
            if (vs->isStatic) {
                auto so = staticOff_.find(sema_->globals.count(vs->name) ? ("G::" + vs->name)
                                                                            : (inst->key + "::" + vs->name));
                if (so == staticOff_.end()) { pushConst(8, 0); break; }
                pushStaticsBase(inst);
                pushConst(8, static_cast<uint64_t>(so->second));
                insT(OP_ADD, TD_PTR);
                if (vs->isArray && t->kind == TypeKind::Ptr) {
                    // 全局数组：值是首元素地址（地址已在栈上）
                    break;
                }
                if (t->isStruct()) {
                    // 全局结构体：值也是地址（与本地结构体的 LEA 语义一致）
                    break;
                }
                int w = typeWidth(t);
                if (w <= 0) w = 8;
                popReg(0, 8);
                storeSlot(0, 8, tempOffset(inst, 1));
                loadPtr(0, w, tempOffset(inst, 1));
                pushReg(0, w);
                break;
            }
            if (t->isStruct() || t->kind == TypeKind::Ptr) {
                if (vs->isParam) { loadSlot(0, 8, vs->offset); pushReg(0, 8); }
                else if (t->kind == TypeKind::Ptr && vs->isArray) {
                    // 局部数组：值是首元素地址
                    ins(OP_LEA, "0, " + std::to_string(vs->offset)); em_.pushD(8);
                } else if (t->kind == TypeKind::Ptr) {
                    // 指针变量：值是槽内指针
                    loadSlot(0, 8, vs->offset);
                    pushReg(0, 8);
                } else {
                    // 结构体：值=地址
                    ins(OP_LEA, "0, " + std::to_string(vs->offset)); em_.pushD(8);
                }
            } else if (t->kind == TypeKind::Exist) {
                loadSlot(0, 8, vs->offset); pushReg(0, 8);
                loadSlot(0, 8, vs->offset + 8); pushReg(0, 8);
            } else {
                int w = typeWidth(t);
                if (w <= 0) w = 8;
                loadSlot(0, w, vs->offset);
                pushReg(0, w);
            }
            break;
        }
        case ExprKind::Unary: {
            switch (e->unOp) {
                case UnaryOp::Neg: {
                    // 先压 0，再压操作数，最后相减：避免 pushConst 复用 R0 覆盖 popReg 暂存值
                    int w = typeWidth(t);
                    if (w <= 0) w = 8;
                    pushConst(w, 0);
                    emitExpr(e->lhs.get(), inst);
                    insT(OP_SUB, kSub(vmNum(t)));
                    break;
                }
                case UnaryOp::Pos:
                    emitExpr(e->lhs.get(), inst);
                    break;
                case UnaryOp::Not: {
                    // C 的 !x 就是 (x == 0)：比较结果即为所求，不能再取反
                    emitExpr(e->lhs.get(), inst);
                    Type* lt = e->lhs->type;
                    if (lt->isFloat()) { pushConst(8, 0); insCmp(CMP_EQ, TD_F64); }
                    else if (lt->kind == TypeKind::Ptr) { pushConst(8, 0); insCmp(CMP_EQ, TD_PTR); }
                    else {
                        int w = typeWidth(lt);
                        if (w <= 0) w = 8;
                        pushConst(w, 0);
                        insCmp(CMP_EQ, opCmpEQ(vmNum(lt)));
                    }
                    break;
                }
                case UnaryOp::BitNot: {
                    emitExpr(e->lhs.get(), inst);
                    insT(OP_NOT, kNot(vmNum(t)));
                    break;
                }
                case UnaryOp::Deref: {
                    if (e->lhs->type && e->lhs->type->isFnPtr()) {
                        // 函数指针解引用 = 同一函数地址（C 的函数指示符退化）
                        emitExpr(e->lhs.get(), inst);
                        break;
                    }
                    emitExpr(e->lhs.get(), inst);   // 地址
                    if (!t->isStruct() && t->kind != TypeKind::Exist) {
                        // 值 = load（结构体/存在类型：地址即值）
                        popReg(1, 8);
                        storeSlot(1, 8, tempOffset(inst, 0));
                        int w = typeWidth(t);
                        if (w <= 0) w = 8;
                        loadPtr(0, w, tempOffset(inst, 0));
                        pushReg(0, w);
                    }
                    break;
                }
                case UnaryOp::AddrOf:
                    if (e->lhs->kind == ExprKind::FuncAddr) {
                        // &函数名 = 函数地址本身
                        emitExpr(e->lhs.get(), inst);
                        break;
                    }
                    emitAddress(e->lhs.get(), inst);
                    break;
                case UnaryOp::PreInc: case UnaryOp::PreDec:
                case UnaryOp::PostInc: case UnaryOp::PostDec: {
                    emitIncDec(e, inst);
                    break;
                }
            }
            break;
        }
        case ExprKind::Binary: {
            if (e->binOp == BinaryOp::Comma) {
                // 逗号：左值求值后丢弃，保留右值
                emitExpr(e->lhs.get(), inst);
                const int lw = typeWidth(e->lhs->type);
                if (lw > 0) {
                    ins(OP_STACK_MOVE, std::to_string(lw), "comma discard");
                    em_.popD(lw);
                }
                emitExpr(e->rhs.get(), inst);
                break;
            }
            if (e->binOp == BinaryOp::LogAnd || e->binOp == BinaryOp::LogOr) {
                std::string lCont = newLabel("sc_a");
                std::string lSkip = newLabel("sc_b");
                std::string lEnd = newLabel("sc_end");
                emitBoolFlag(e->lhs.get(), inst);
                if (e->binOp == BinaryOp::LogAnd) {
                    branchOnFlag(lCont, lSkip);
                } else {
                    branchOnFlag(lSkip, lCont);
                }
                label(lCont);
                emitBoolFlag(e->rhs.get(), inst);
                jumpTo(lEnd);
                label(lSkip);
                pushConst(1, e->binOp == BinaryOp::LogAnd ? 0 : 1);
                label(lEnd);
                break;
            }
            if (isComparison(e->binOp)) {
                // 函数指针相等性比较的是 {fn,env} 句柄里的 fn，不是句柄地址：
                // 同一函数每次取址都是新句柄，按地址比会误判不相等。
                const bool bothFnPtr = e->lhs->type && e->lhs->type->isFnPtr() &&
                                       e->rhs->type && e->rhs->type->isFnPtr();
                if (bothFnPtr && (e->binOp == BinaryOp::Eq || e->binOp == BinaryOp::Ne)) {
                    // 左
                    emitExpr(e->lhs.get(), inst);
                    popReg(3, 8);
                    {
                        const std::string lGo = newLabel("fnl_go"), lEnd = newLabel("fnl_end");
                        pushReg(3, 8); pushConst(8, 0);
                        emitCompare(BinaryOp::Ne, Type::make(TypeKind::U64), inst);
                        branchOnFlag(lGo, lEnd);
                        label(lGo);
                        storeSlot(3, 8, tempOffset(inst, 22));
                        loadPtr(3, 8, tempOffset(inst, 22));
                        label(lEnd);
                    }
                    pushReg(3, 8);
                    // 右
                    emitExpr(e->rhs.get(), inst);
                    popReg(3, 8);
                    {
                        const std::string lGo = newLabel("fnr_go"), lEnd = newLabel("fnr_end");
                        pushReg(3, 8); pushConst(8, 0);
                        emitCompare(BinaryOp::Ne, Type::make(TypeKind::U64), inst);
                        branchOnFlag(lGo, lEnd);
                        label(lGo);
                        storeSlot(3, 8, tempOffset(inst, 22));
                        loadPtr(3, 8, tempOffset(inst, 22));
                        label(lEnd);
                    }
                    pushReg(3, 8);
                    emitCompare(e->binOp, Type::make(TypeKind::U64), inst);
                } else {
                    Type* common = commonArithType(e->lhs->type, e->rhs->type);
                    emitExpr(e->lhs.get(), inst);
                    coerceOnStack(e->lhs->type, common, inst);
                    emitExpr(e->rhs.get(), inst);
                    coerceOnStack(e->rhs->type, common, inst);
                    emitCompare(e->binOp, common, inst);
                }
            } else {
                // C 语义指针算术：ptr +/- int 时整数偏移乘以元素宽度
                Type* pt = (e->lhs->type && e->lhs->type->kind == TypeKind::Ptr) ? e->lhs->type : nullptr;
                int step = 1;
                if (pt && pt->pointee) { step = sema_->sizeOf(pt->pointee); if (step <= 0) step = 1; }
                emitExpr(e->lhs.get(), inst);
                coerceOnStack(e->lhs->type, t, inst);
                emitExpr(e->rhs.get(), inst);
                coerceOnStack(e->rhs->type, (pt ? Type::make(TypeKind::U64) : t), inst);
                if (pt && step > 1 && e->rhs->type && e->rhs->type->kind != TypeKind::Ptr) {
                    pushConst(8, (uint64_t)step);
                    insT(OP_MUL, TD_U64);
                    em_.popD(16); em_.pushD(8);
                }
                emitBinaryOp(e->binOp, t, inst);
            }
            break;
        }
        case ExprKind::Ternary: {
            std::string lThen = newLabel("t_then");
            std::string lElse = newLabel("t_else");
            std::string lEnd = newLabel("t_end");
            emitBoolFlag(e->cond.get(), inst);
            branchOnFlag(lThen, lElse);
            label(lThen);
            emitExpr(e->thenExpr.get(), inst);
            coerceOnStack(e->thenExpr->type, t, inst);
            jumpTo(lEnd);
            label(lElse);
            emitExpr(e->elseExpr.get(), inst);
            coerceOnStack(e->elseExpr->type, t, inst);
            label(lEnd);
            break;
        }
        case ExprKind::Index: {
            emitAddress(e, inst);
            if (e->intVal == 0) loadThroughAddress(t, inst);   // 2D 行索引：地址即值
            break;
        }
        case ExprKind::Member: {
            emitAddress(e, inst);
            if (fieldArraySize(e) == 0) loadThroughAddress(t, inst);   // 数组字段：地址即值
            break;
        }
        case ExprKind::Call: {
            const bool src = needsStructRetCopy(e);
            const int boff = src ? structRetBuf(inst, e) : -1;
            if (boff >= 0) { ins(OP_LEA, "0, " + std::to_string(boff)); em_.pushD(8); }
            emitCallExpr(e, inst);
            if (src && boff >= 0) emitStructRetCopy(e, inst);
            break;
        }
        case ExprKind::MethodCall: {
            const bool src = needsStructRetCopy(e);
            const int boff = src ? structRetBuf(inst, e) : -1;
            if (boff >= 0) { ins(OP_LEA, "0, " + std::to_string(boff)); em_.pushD(8); }
            if (e->resolved && e->resolved->isDynamicDispatch) {
                emitDynamicCall(e, inst);
            } else if (e->resolved && e->resolved->callee) {
                emitMethodCall(e->resolved->callee, e->lhs.get(), e->args, inst);
            } else {
                pushConst(8, 0);
            }
            if (src && boff >= 0) emitStructRetCopy(e, inst);
            break;
        }
        case ExprKind::GenericCall: {
            const bool src = needsStructRetCopy(e);
            const int boff = src ? structRetBuf(inst, e) : -1;
            if (boff >= 0) { ins(OP_LEA, "0, " + std::to_string(boff)); em_.pushD(8); }
            const std::string& name = e->tmplName;
            if (name == "get" || name == "has" || name == "add" || name == "remove" ||
                name == "run" || name == "spawn" || name == "despawn" || name == "alive" ||
                name == "entity_count") {
                emitEcs(e, inst, name, e->name);
            } else if (e->resolved && e->resolved->callee) {
                emitStaticCall(e->resolved->callee, e->args, inst);
            } else {
                pushConst(8, 0);
            }
            if (src && boff >= 0) emitStructRetCopy(e, inst);
            break;
        }
        case ExprKind::Cast: {
            emitExpr(e->lhs.get(), inst);
            coerceOnStack(e->lhs->type, t, inst);
            break;
        }
        case ExprKind::Sizeof:
            pushConst(4, e->intVal);
            break;
        case ExprKind::New:
            emitNew(e, inst);
            break;
        case ExprKind::Assign:
            emitAssign(e, inst);
            break;
        case ExprKind::CompoundAssign:
            emitCompoundAssign(e, inst);
            break;
        case ExprKind::IncDec:
            emitIncDec(e, inst);
            break;
        default:
            pushConst(8, 0);
            break;
    }
}

// 通过地址取值（地址在栈顶）
void CodeGen::loadThroughAddress(Type* t, FuncInstance* inst) {
    if (!t) { pushConst(8, 0); return; }
    if (t->isStruct() || t->kind == TypeKind::Void) return;   // 地址即值
    if (t->kind == TypeKind::Exist) {
        // [addr] → [data][vt]
        popReg(1, 8);
        storeSlot(1, 8, tempOffset(inst, 0));
        loadPtr(0, 8, tempOffset(inst, 0));
        pushReg(0, 8);
        // vt = *(addr+8)
        loadSlot(0, 8, tempOffset(inst, 0));
        pushReg(0, 8);
        pushConst(8, 8);
        insT(OP_ADD, TD_PTR);
        popReg(0, 8);
        storeSlot(0, 8, tempOffset(inst, 1));
        loadPtr(0, 8, tempOffset(inst, 1));
        pushReg(0, 8);
        return;
    }
    int w = typeWidth(t);
    if (w <= 0) w = 8;
    popReg(1, 8);
    storeSlot(1, 8, tempOffset(inst, 0));
    loadPtr(0, w, tempOffset(inst, 0));
    pushReg(0, w);
}

// 取地址（压 u64 地址）
void CodeGen::emitAddress(Expr* e, FuncInstance* inst) {
    if (!e) { pushConst(8, 0); return; }
    switch (e->kind) {
        case ExprKind::VarRef: {
            VarSlot* vs = findSlot(inst, e->name);
            if (!vs) {
                auto gi = sema_->globals.find(e->name);
                if (gi != sema_->globals.end()) vs = &gi->second;
            }
            if (!vs) { pushConst(8, 0); break; }
            if (vs->isStatic) {
                auto so = staticOff_.find(sema_->globals.count(vs->name) ? ("G::" + vs->name)
                                                                            : (inst->key + "::" + vs->name));
                if (so == staticOff_.end()) { pushConst(8, 0); break; }
                pushStaticsBase(inst);
                pushConst(8, static_cast<uint64_t>(so->second));
                insT(OP_ADD, TD_PTR);
                break;
            }
            if (e->type && (e->type->isStruct() || e->type->kind == TypeKind::Ptr)) {
                if (e->type->isStruct() && vs->isParam) {
                    // 结构体参数按地址传递：参数值就是结构体地址
                    loadSlot(0, 8, vs->offset); pushReg(0, 8);
                } else {
                    // 指针参数/局部/结构体局部：变量槽的地址
                    ins(OP_LEA, "0, " + std::to_string(vs->offset)); em_.pushD(8);
                }
            } else if (e->type && e->type->kind == TypeKind::Exist) {
                ins(OP_LEA, "0, " + std::to_string(vs->offset)); em_.pushD(8);
            } else {
                ins(OP_LEA, "0, " + std::to_string(vs->offset)); em_.pushD(8);
            }
            break;
        }
        case ExprKind::Member: {
            if (e->compIdx >= 0) {
                // ECS 实体字段：world + dataOff(C) + e*size + fieldOff
                const std::string& compName = sema_->components[e->compIdx]->name;
                auto clIt = sema_->compLayout.find(compName);
                int dataOff = clIt != sema_->compLayout.end() ? clIt->second.dataOff : 0;
                int compSize = clIt != sema_->compLayout.end() ? clIt->second.size : 0;
                Decl* cd = sema_->structs[compName];
                int fieldOff = 0;
                if (cd) {
                    for (auto& f : cd->fields) {
                        if (f.name == e->name) { fieldOff = f.offset; break; }
                    }
                }
                worldAddr(static_cast<uint64_t>(dataOff));
                emitExpr(e->lhs.get(), inst);          // e (ent)
                popReg(0, 4);
                pushReg(0, 8);                          // e as u64
                if (compSize != 1) {
                    pushConst(8, static_cast<uint64_t>(compSize));
                    insT(OP_MUL, TD_U64);
                }
                insT(OP_ADD, TD_PTR);
                if (fieldOff != 0) {
                    pushConst(8, static_cast<uint64_t>(fieldOff));
                    insT(OP_ADD, TD_PTR);
                }
                break;
            }
            // 指针左值：值即地址；结构体左值：取地址。
            // 结构体返回值调用（makeOuter().inner）：调用后已把结构体副本
            // 放在调用者帧内并压入其地址，必须直接取该地址；若走 emitAddress
            // 默认分支会压 0，再加字段偏移后把 `0+off` 当结构体地址传参（段错误）。
            if (e->lhs->type && e->lhs->type->kind == TypeKind::Ptr) {
                emitExpr(e->lhs.get(), inst);
            } else if (e->lhs->kind == ExprKind::Call || e->lhs->kind == ExprKind::MethodCall ||
                       e->lhs->kind == ExprKind::GenericCall) {
                emitExpr(e->lhs.get(), inst);
            } else {
                emitAddress(e->lhs.get(), inst);
            }
            // 结构体字段偏移
            Type* base = e->lhs->type;
            if (base->kind == TypeKind::Ptr && base->pointee &&
                base->pointee->kind == TypeKind::Struct) {
                base = base->pointee;
            }
            if (base->kind == TypeKind::Struct) {
                Decl* sd = sema_->structs[base->name];
                if (sd) {
                    for (auto& f : sd->fields) {
                        if (f.name == e->name) {
                            if (f.offset != 0) {
                                pushConst(8, static_cast<uint64_t>(f.offset));
                                insT(OP_ADD, TD_PTR);
                            }
                            break;
                        }
                    }
                }
            }
            break;
        }
        case ExprKind::Unary:
            if (e->unOp == UnaryOp::Deref) emitExpr(e->lhs.get(), inst);
            else pushConst(8, 0);
            break;
        case ExprKind::Index: {
            if (e->lhs->type && e->lhs->type->kind == TypeKind::Ptr) {
                emitExpr(e->lhs.get(), inst);
            } else {
                emitAddress(e->lhs.get(), inst);
            }
            emitExpr(e->rhs.get(), inst);
            coerceOnStack(e->rhs->type, Type::make(TypeKind::U64), inst);
            Type* elem = e->lhs->type ? e->lhs->type->pointee : nullptr;
            int size = 1;
            if (elem) size = sema_->sizeOf(elem);
            if (e->intVal > 0) size *= static_cast<int>(e->intVal);   // 二维数组：一维索引跨整行
            if (size > 1) {
                pushConst(8, static_cast<uint64_t>(size));
                insT(OP_MUL, TD_U64);
            }
            insT(OP_ADD, TD_PTR);
            break;
        }
        default:
            // 非左值（字面量等）：压 0 兜底
            pushConst(8, 0);
            break;
    }
}

// 条件求值 → u8 0/1
void CodeGen::emitBoolFlag(Expr* e, FuncInstance* inst) {
    if (!e) { pushConst(1, 0); return; }
    if (e->kind == ExprKind::Binary && isComparison(e->binOp)) {
        emitExpr(e, inst);
        return;
    }
    if (e->kind == ExprKind::Unary && (e->unOp == UnaryOp::Not)) {
        emitExpr(e, inst);
        return;
    }
    if (e->kind == ExprKind::Binary &&
        (e->binOp == BinaryOp::LogAnd || e->binOp == BinaryOp::LogOr)) {
        emitExpr(e, inst);
        return;
    }
    emitExpr(e, inst);
    Type* t = e->type;
    if (t && t->isFloat()) {
        pushConst(8, 0);
        insCmp(CMP_EQ, TD_F64);
        emitBoolNot();
    } else if (t && t->kind == TypeKind::Ptr) {
        pushConst(8, 0);
        insCmp(CMP_EQ, TD_PTR);
        emitBoolNot();
    } else if (t && (t->isInt() || t->kind == TypeKind::Ent || t->kind == TypeKind::Bool ||
                     t->kind == TypeKind::Char)) {
        int w = typeWidth(t);
        if (w <= 0) w = 8;
        pushConst(w, 0);
        insCmp(CMP_EQ, opCmpEQ(vmNum(t)));
        emitBoolNot();
    } else {
        em_.popD(8);
        pushConst(1, 0);
    }
}

// ---------------- 运算 ----------------
void CodeGen::emitBoolNot() {
    insT(OP_NOT, kNot(VmNum::U8));        // 直接发射 NOT_U8，避免递归
    pushConst(1, 1);
    insT(OP_AND, kAnd(VmNum::U8));
}

void CodeGen::emitBinaryOp(BinaryOp op, Type* t, FuncInstance* inst) {
    VmNum n = vmNum(t);
    switch (op) {
        case BinaryOp::Add: insT(OP_ADD, kAdd(n)); break;
        case BinaryOp::Sub: insT(OP_SUB, kSub(n)); break;
        case BinaryOp::Mul: insT(OP_MUL, opMul(n)); break;
        case BinaryOp::Div: insT(OP_DIV, opDiv(n)); break;
        case BinaryOp::Mod: insT(OP_REM, opDiv(n)); break;   // 原生 REM（之前展开成 a-(a/b)*b）
        case BinaryOp::Shl: insT(OP_SHL, kShl(n)); break;
        case BinaryOp::Shr: insT(OP_SHR, t->isSigned() ? kShri(n) : kShr(n)); break;
        case BinaryOp::And: insT(OP_AND, kAnd(n)); break;
        case BinaryOp::Or: insT(OP_OR, kOr(n)); break;
        case BinaryOp::Xor: insT(OP_XOR, kXor(n)); break;   // 原生 XOR（之前展开成 (a&~b)|(~a&b)）
        default: break;
    }
    em_.popD(vmW(n) * 2);
    em_.pushD(vmW(n));
}

void CodeGen::emitCompare(BinaryOp op, Type* t, FuncInstance* inst) {
    VmNum n = vmNum(t);
    int w = vmW(n);
    switch (op) {
        case BinaryOp::Lt: insCmp(CMP_LT, opCmpLT(n)); break;
        case BinaryOp::Gt: insCmp(CMP_GT, opCmpGT(n)); break;
        case BinaryOp::Le: insCmp(CMP_GT, opCmpGT(n)); emitBoolNot(); break;
        case BinaryOp::Ge: insCmp(CMP_LT, opCmpLT(n)); emitBoolNot(); break;
        case BinaryOp::Eq: insCmp(CMP_EQ, opCmpEQ(n)); break;
        case BinaryOp::Ne: insCmp(CMP_EQ, opCmpEQ(n)); emitBoolNot(); break;
        default: break;
    }
    em_.popD(w * 2);
    em_.pushD(1);
}

// ---------------- 类型转换（栈上） ----------------
void CodeGen::coerceOnStack(Type* from, Type* to, FuncInstance* inst) {
    if (!from || !to) return;
    if (from->equals(to)) return;
    if (from->kind == TypeKind::Err || to->kind == TypeKind::Err) return;
    if (from->isStruct() && to->isStruct()) return;
    if (from->kind == TypeKind::Exist && to->kind == TypeKind::Exist) return;

    // 具体类型 → 存在类型（boxing：压 vt）
    if (to->kind == TypeKind::Exist) {
        const std::string* typeName = nullptr;
        if (from->isStruct()) typeName = &from->name;
        else if (from->kind == TypeKind::Ptr && from->pointee && from->pointee->isStruct())
            typeName = &from->pointee->name;
        if (typeName) {
            popReg(1, 8);                 // data 地址
            pushReg(1, 8);                // 先留 data
            pushReg(kBcBase, 8);
            auto wi = sema_->witnessIndex.find(to->name + "::" + *typeName);
            int rel = (wi != sema_->witnessIndex.end()) ? sema_->witnesses[wi->second].dataOff : 0;
            uint64_t abs = static_cast<uint64_t>(dataStart_) + static_cast<uint64_t>(rel);
            insT(OP_MOVI, kRegMovi(VmNum::U64), "R1, " + std::to_string(abs));
            pushReg(1, 8);
            insT(OP_ADD, TD_PTR);
            return;
        }
        return;
    }

    // bool/char → u8
    if (from->kind == TypeKind::Bool || from->kind == TypeKind::Char)
        from = Type::make(TypeKind::U8);
    if (to->kind == TypeKind::Bool || to->kind == TypeKind::Char) {
        if (from->kind == TypeKind::U8) return;
        // 数值 → bool：规范化 != 0
        int w = typeWidth(from);
        if (w <= 0) w = 8;
        pushConst(w, 0);
        insCmp(CMP_EQ, opCmpEQ(vmNum(from)));
        emitBoolNot();
        return;
    }

    // 整数 → 指针：零扩展到 8 字节（0 为 null，或显式地址转换）
    if (to->kind == TypeKind::Ptr && (from->isNumeric() || from->kind == TypeKind::Ent)) {
        int wf = from->kind == TypeKind::Ent ? 4 : typeWidth(from);
        if (wf <= 0) wf = 8;
        if (wf < 8) {
            popReg(0, wf);
            pushReg(0, 8);
        }
        return;
    }
    if (from->isNumeric() || from->kind == TypeKind::Ent) {
        if (to->isNumeric() || to->kind == TypeKind::Ent) {
            int wf = from->kind == TypeKind::Ent ? 4 : typeWidth(from);
            int wt = to->kind == TypeKind::Ent ? 4 : typeWidth(to);
            bool ff = from->isFloat();
            bool tf = to->isFloat();
            if (!ff && !tf) {
                if (wf == wt) return;
                if (wf < wt) {
                    popReg(0, wf);
                    if (from->isSigned()) {
                        int shift = (wt - wf) * 8;
                        pushReg(0, wt);
                        pushConst(wt, static_cast<uint64_t>(shift));
                        insT(OP_SHL, kShl(vmNum(to)));
                        popReg(0, wt);
                        pushReg(0, wt);
                        pushConst(wt, static_cast<uint64_t>(shift));
                        insT(OP_SHR, kShri(vmNum(to)));
                    } else {
                        pushReg(0, wt);   // 零扩展
                    }
                } else {
                    popReg(0, wf);
                    pushReg(0, wt);       // 截断
                }
                return;
            }
            if (ff && !tf) {
                if (wt == 4) {
                    insCvt(TD_F64, to->isSigned() ? TD_I32 : TD_U32);
                } else if (wt < 4) {
                    // f64 -> 窄整型(u8/i8/u16/i16)：先转 32 位再截断。
                    // 旧代码走 8 字节 helper，压 8 字节但赋值只 pop wt 字节，
                    // 造成栈错位（局部变量读到 0、结构体字段写入野指针）。
                    insCvt(TD_F64, to->isSigned() ? TD_I32 : TD_U32);
                    coerceOnStack(Type::make(to->isSigned() ? TypeKind::I32 : TypeKind::U32), to, inst);
                } else {
                    callHelper(to->isSigned() ? "__i64_from_f64" : "__u64_from_f64", 8, inst);
                }
                return;
            }
            if (!ff && tf) {
                int w = wf;
                if (w < 4) {
                    coerceOnStack(from, Type::make(from->isSigned() ? TypeKind::I32 : TypeKind::U32), inst);
                    w = 4;
                }
                if (w == 4) {
                    insCvt(from->isSigned() ? TD_I32 : TD_U32, TD_F64);
                } else {
                    callHelper(from->isSigned() ? "__f64_from_i64" : "__f64_from_u64", 8, inst);
                }
                return;
            }
            return;
        }
    }
    // 指针 ↔ u64/ent/指针
    if (from->kind == TypeKind::Ptr && (to->kind == TypeKind::U64 || to->kind == TypeKind::Ptr ||
                                        to->kind == TypeKind::Ent)) return;
    if ((from->kind == TypeKind::U64 || from->kind == TypeKind::Ent) && to->kind == TypeKind::Ptr) return;
    if (from->kind == TypeKind::Ent && to->kind == TypeKind::U32) return;
    if (from->kind == TypeKind::U32 && to->kind == TypeKind::Ent) return;
    // 其他：忽略（sema 已检查）
}

// ---------------- 赋值 / 复合赋值 / ++-- ----------------
int CodeGen::bitWidthOfMember(Expr* e) {
    if (!e || e->kind != ExprKind::Member || e->compIdx >= 0) return 0;
    Type* base = e->lhs ? e->lhs->type : nullptr;
    if (!base) return 0;
    if (base->kind == TypeKind::Ptr && base->pointee) base = base->pointee;
    if (base->kind != TypeKind::Struct) return 0;
    Decl* sd = sema_->structs[base->name];
    if (!sd) return 0;
    for (auto& f : sd->fields)
        if (f.name == e->name) return f.bitWidth;
    return 0;
}

int CodeGen::fieldArraySize(Expr* e) {
    if (!e || e->kind != ExprKind::Member || e->compIdx >= 0) return 0;
    Type* base = e->lhs ? e->lhs->type : nullptr;
    if (!base) return 0;
    if (base->kind == TypeKind::Ptr && base->pointee) base = base->pointee;
    if (base->kind != TypeKind::Struct) return 0;
    Decl* sd = sema_->structs[base->name];
    if (!sd) return 0;
    for (auto& f : sd->fields)
        if (f.name == e->name) return f.arraySize;
    return 0;
}

void CodeGen::pushStaticsBase(FuncInstance* inst) {
    // t->statics：R10 持有 &Thread（main 初始化时由 GET_ADDRS 弹出）
    pushReg(10, 8);
    pushConst(8, 192);                      // kStaticsOff（与 Jadeight2.cpp/vm.h 的 Thread 布局一致）
    insT(OP_ADD, TD_PTR);
    popReg(0, 8);
    storeSlot(0, 8, tempOffset(inst, 0));
    loadPtr(0, 8, tempOffset(inst, 0));
    pushReg(0, 8);
}

void CodeGen::emitAssign(Expr* e, FuncInstance* inst) {
    Type* t = e->type;
    // 标量局部变量直接 STORE mode0：
    // 旧路径是 LEA &x → 求值 → 指针临时槽 → STORE mode1（5 条指令 + 一个指针临时），
    // 对普通标量赋值纯属绕路；直写同时让 JIT 的循环寄存器分配能认领这个槽。
    if (e->lhs && e->lhs->kind == ExprKind::VarRef) {
        VarSlot* vs = findSlot(inst, e->lhs->name);
        if (vs && !vs->isArray && !vs->isStatic && !t->isStruct() && t->kind != TypeKind::Exist &&
            t->kind != TypeKind::Void && !(vs->isParam && t->kind == TypeKind::Ptr)) {
            const int w = typeWidth(t);
            if (w > 0) {
                emitExpr(e->rhs.get(), inst);
                coerceOnStack(e->rhs->type, t, inst);
                popReg(0, w);
                storeSlot(0, w, vs->offset);
                pushReg(0, w);            // 赋值表达式的值
                return;
            }
        }
    }
    emitAddress(e->lhs.get(), inst);       // [addr]
    emitExpr(e->rhs.get(), inst);          // [addr][value]
    coerceOnStack(e->rhs->type, t, inst);
    if (t->isStruct()) {
        // [dst][src] → MEMCPY
        popReg(0, 8);
        storeSlot(0, 8, tempOffset(inst, 0));   // src
        popReg(1, 8);
        storeSlot(1, 8, tempOffset(inst, 1));   // dst
        ins(OP_MEMCPY, "1 " + std::to_string(tempOffset(inst, 1)) +
                       " 1 " + std::to_string(tempOffset(inst, 0)) +
                       " " + std::to_string(sema_->sizeOf(t)));
        pushReg(1, 8);                          // 留 dst
        return;
    }
    if (t->kind == TypeKind::Exist) {
        popReg(0, 8);
        storeSlot(0, 8, tempOffset(inst, 0));   // vt
        popReg(1, 8);
        storeSlot(1, 8, tempOffset(inst, 1));   // data
        popReg(2, 8);
        storeSlot(2, 8, tempOffset(inst, 2));   // box addr
        storePtr(1, 8, tempOffset(inst, 2));    // *(addr) = data
        loadSlot(0, 8, tempOffset(inst, 2));
        pushReg(0, 8);
        pushConst(8, 8);
        insT(OP_ADD, TD_PTR);
        popReg(0, 8);
        storeSlot(0, 8, tempOffset(inst, 3));
        storePtr(0, 8, tempOffset(inst, 3));    // *(addr+8) = vt
        pushReg(2, 8);                          // 留 addr
        return;
    }
    int w = typeWidth(t);
    if (w <= 0) w = 8;
    {   // 位域写入：值先与掩码按位与
        const int bw = bitWidthOfMember(e->lhs.get());
        if (bw > 0 && bw < 64) {
            pushConst(w, (1ull << bw) - 1);
            insT(OP_AND, w == 8 ? TD_U64 : TD_U32);
        }
    }
    popReg(0, w);                               // value
    popReg(1, 8);                               // addr
    storeSlot(1, 8, tempOffset(inst, 0));
    storePtr(0, w, tempOffset(inst, 0));
    pushReg(0, w);                              // 留值
}

void CodeGen::emitCompoundAssign(Expr* e, FuncInstance* inst) {
    Type* t = e->type;
    BinaryOp op;
    switch (e->asOp) {
        case AssignOp::Add: op = BinaryOp::Add; break;
        case AssignOp::Sub: op = BinaryOp::Sub; break;
        case AssignOp::Mul: op = BinaryOp::Mul; break;
        case AssignOp::Div: op = BinaryOp::Div; break;
        case AssignOp::Mod: op = BinaryOp::Mod; break;
        case AssignOp::Shl: op = BinaryOp::Shl; break;
        case AssignOp::Shr: op = BinaryOp::Shr; break;
        case AssignOp::And: op = BinaryOp::And; break;
        case AssignOp::Or: op = BinaryOp::Or; break;
        case AssignOp::Xor: op = BinaryOp::Xor; break;
        default: op = BinaryOp::Add; break;
    }
    if (t->kind == TypeKind::Ptr) {
        // 指针 += 偏移
        emitAddress(e->lhs.get(), inst);
        emitExpr(e->rhs.get(), inst);
        coerceOnStack(e->rhs->type, Type::make(TypeKind::U64), inst);
        insT(OP_ADD, TD_PTR);
        popReg(0, 8);
        popReg(1, 8);
        storeSlot(1, 8, tempOffset(inst, 0));
        storePtr(0, 8, tempOffset(inst, 0));
        pushReg(0, 8);
        return;
    }
    emitAddress(e->lhs.get(), inst);       // [addr]
    emitExpr(e->lhs.get(), inst);          // [addr][old]
    coerceOnStack(e->lhs->type, t, inst);
    emitExpr(e->rhs.get(), inst);          // [addr][old][v]
    coerceOnStack(e->rhs->type, t, inst);
    emitBinaryOp(op, t, inst);             // [addr][new]
    int w = typeWidth(t);
    if (w <= 0) w = 8;
    popReg(0, w);
    popReg(1, 8);
    storeSlot(1, 8, tempOffset(inst, 0));
    storePtr(0, w, tempOffset(inst, 0));
    pushReg(0, w);
}

void CodeGen::emitIncDec(Expr* e, FuncInstance* inst) {
    Type* t = e->type;
    bool inc = (e->unOp == UnaryOp::PreInc || e->unOp == UnaryOp::PostInc);
    bool pre = !e->postfix;
    emitAddress(e->lhs.get(), inst);
    popReg(1, 8);
    storeSlot(1, 8, tempOffset(inst, 0));   // addr
    if (t->kind == TypeKind::Ptr) {
        int step = t->pointee ? sema_->sizeOf(t->pointee) : 1;
        if (step <= 0) step = 1;
        const int addrSlot = tempOffset(inst, 0);
        const int oldSlot = tempOffset(inst, 1);
        loadPtr(0, 8, addrSlot);           // R0 = old（slot 存的是 &p 地址，loadPtr 读 *(槽addrSlot) 即 *(&p)）
        storeSlot(0, 8, oldSlot);          // oldSlot = old 值
        loadPtr(3, 8, addrSlot);           // R3 = old
        pushConst(8, (uint64_t)step);      // 栈压 step
        popReg(4, 8);                      // R4 = step
        pushReg(3, 8); pushReg(4, 8);      // 栈压 [old, step]
        insT(inc ? OP_ADD : OP_SUB, TD_PTR); // [old +/- step]
        popReg(3, 8);                      // R3 = new
        storePtr(3, 8, addrSlot);          // *(&p) = new
        if (pre) pushReg(3, 8);            // 前置：新值
        else loadSlot(2, 8, oldSlot);      // 后置：读旧值
        if (!pre) pushReg(2, 8);
        return;
    }    int w = typeWidth(t);
    if (w <= 0) w = 8;
    loadPtr(0, w, tempOffset(inst, 0));     // R0 = old
    storeSlot(0, w, tempOffset(inst, 1));   // 旧值存 temp1（post 需要，ADD 会覆盖 R0）
    pushReg(0, w);                          // [old]
    pushConst(w, 1);
    if (inc) insT(OP_ADD, kAdd(vmNum(t))); else insT(OP_SUB, kSub(vmNum(t)));   // [new]
    popReg(1, w);
    storePtr(1, w, tempOffset(inst, 0));    // *addr = new
    if (pre) {
        pushReg(1, w);
    } else {
        loadSlot(2, w, tempOffset(inst, 1));   // 后置：旧值
        pushReg(2, w);
    }
}

// ---------------- 调用 ----------------
int CodeGen::instanceIndex(FuncInstance* fi) {
    int idx = -1;
    auto cit = instanceIndexCache_.find(fi);
    if (cit != instanceIndexCache_.end()) {
        idx = cit->second;
    } else {
        auto it = std::find(sema_->instances.begin(), sema_->instances.end(), fi);
        if (it == sema_->instances.end()) return -1;
        idx = static_cast<int>(it - sema_->instances.begin());
        instanceIndexCache_[fi] = idx;
    }
    // 计数遍：记录调用边（instanceIndex 的所有用途都是「要引用这个函数」，多记只会更保守）
    if (counting_ && curFuncIdx_ >= 0 && static_cast<size_t>(curFuncIdx_) < callEdges_.size())
        callEdges_[static_cast<size_t>(curFuncIdx_)].insert(idx);
    return idx;
}

void CodeGen::rebuildInstanceIndexCache() {
    instanceIndexCache_.clear();
    for (size_t i = 0; i < sema_->instances.size(); ++i)
        instanceIndexCache_[sema_->instances[i]] = static_cast<int>(i);
}

void CodeGen::callHelper(const std::string& name, int argWidth, FuncInstance* inst) {
    FuncInstance* h = helper(name);
    if (!h) { pushConst(8, 0); return; }
    int idx = instanceIndex(h);
    // 参数已在栈上（caller 的 sp）：先取出，SCOPE_PUSH 后再放回帧内
    popReg(0, argWidth);
    ins(OP_SCOPE_PUSH, "", "call helper " + name);
    if (h->retBytes > 0) { ins(OP_STACK_ALLOC, std::to_string(h->retBytes), "ret area"); em_.pushD(h->retBytes); }
    pushReg(0, argWidth);
    // 帧基址 X = 当前 sp：CALL 以调用者 sp 作为被调函数帧基址
    const int frameAbove = h->retBytes + h->paramBytes;
    if (frameAbove) { ins(OP_STACK_MOVE, std::to_string(frameAbove), "frame base"); em_.popD(frameAbove); }
    ins(OP_CALL, std::to_string(idx) + ", " + std::to_string(h->retBytes) + ", 0", "call helper " + name);
    if (h->retBytes > 0) {
        int w = h->retType && typeWidth(h->retType) > 0 ? typeWidth(h->retType) : 8;
        loadSlot(0, w, 0);
    }
    ins(OP_SCOPE_POP);
    if (h->retBytes > 0) pushReg(0, h->retBytes);
}

void CodeGen::emitIndirectCall(Expr* e, FuncInstance* inst) {
    ResolvedCall* rc = e->resolved;
    if (rc && rc->indVariadic) { emitIndirectVariadicCall(e, inst); return; }

    // 1) 先求值被调句柄并留在数据栈上（目标可能是链式调用 h(1)(5)，其自身也会写 R4+
    //    和 temp 槽；先压栈保存，后续实参求值/嵌套调用不会覆盖它）
    if (rc->fnSlotGlobal()) {
        auto so = staticOff_.find("G::" + rc->fnPtrGlobal);
        if (so != staticOff_.end()) {
            pushStaticsBase(inst);
            pushConst(8, static_cast<uint64_t>(so->second));
            insT(OP_ADD, TD_PTR);
            popReg(1, 8);
            storeSlot(1, 8, tempOffset(inst, 22));
            loadPtr(3, 8, tempOffset(inst, 22));
        } else {
            pushConst(8, 0);
            popReg(3, 8);
        }
        pushReg(3, 8);
    } else if (rc->fnPtrSlot < 0) {
        emitExpr(e->lhs.get(), inst);
    } else {
        auto it = inst->slots.find(rc->fnPtrSlot);
        if (it == inst->slots.end()) { Diag::error(e->loc, "internal: function pointer slot not found"); pushConst(8, 0); }
        else { loadSlot(3, 8, it->second.offset); pushReg(3, 8); }
    }

    // 2) 求值全部实参并压入数据栈（嵌套闭包/函数调用不会互相覆盖寄存器）
    for (size_t i = 0; i < e->args.size(); ++i) {
        emitExpr(e->args[i].get(), inst);
        Type* pt = (i < rc->indParamTypes.size()) ? rc->indParamTypes[i] : e->args[i]->type;
        if (pt) coerceOnStack(e->args[i]->type, pt, inst);
    }
    for (size_t i = e->args.size(); i-- > 0;) {
        Type* pt = (i < rc->indParamTypes.size()) ? rc->indParamTypes[i] : e->args[i]->type;
        int w = pt ? (pt->isStruct() ? 8 : (pt->kind == TypeKind::Exist ? 16 : typeWidth(pt))) : 8;
        if (w <= 0) w = 8;
        popReg(4 + static_cast<int>(i), w);
    }
    // 3) 取回被调句柄并保存到当前函数帧内的专属临时槽（tempOffset 21，避开 FuncAddr 的 0..18 槽）
    const int hHandleSlot = tempOffset(inst, 21);
    popReg(3, 8);
    storeSlot(3, 8, hHandleSlot);

    // 3) 解引用句柄 {fn, env}，并做 NULL 保护
    std::string lGo1 = newLabel("Lindgo_a"), lSkip1 = newLabel("Lindskip_a"), lEnd1 = newLabel("Lindend_a");
    loadSlot(3, 8, hHandleSlot);
    pushReg(3, 8); pushConst(8, 0);
    emitCompare(BinaryOp::Ne, Type::make(TypeKind::U64), inst);
    branchOnFlag(lGo1, lSkip1);
    label(lGo1);

    loadSlot(3, 8, hHandleSlot);
    pushReg(3, 8); pushConst(8, 8); insT(OP_ADD, TD_PTR); popReg(1, 8);
    storeSlot(1, 8, tempOffset(inst, 22));

    loadPtr(3, 8, hHandleSlot);   // R3 = fn 地址
    pushReg(3, 8); pushConst(8, 0);
    emitCompare(BinaryOp::Ne, Type::make(TypeKind::U64), inst);
    branchOnFlag(lGo1 + "_b", lSkip1);
    label(lGo1 + "_b");

    // 4) 正式调用：压 SCOPE、分配返回区、压 R4+ 实参、对齐帧基址、CALL_IND
    ins(jadeight::OP_CLOSURE_ENV_SLOT, std::to_string(tempOffset(inst, 22)), "set closure env from slot");
    ins(OP_SCOPE_PUSH, "", "call *");
    if (rc->indRetBytes > 0) {
        ins(OP_STACK_ALLOC, std::to_string(rc->indRetBytes), "ret area");
        em_.pushD(rc->indRetBytes);
    }
    for (size_t i = 0; i < e->args.size(); ++i) {
        Type* pt = (i < rc->indParamTypes.size()) ? rc->indParamTypes[i] : e->args[i]->type;
        int w = pt ? (pt->isStruct() ? 8 : (pt->kind == TypeKind::Exist ? 16 : typeWidth(pt))) : 8;
        if (w <= 0) w = 8;
        pushReg(4 + static_cast<int>(i), w);
    }
    const int frameAbove = rc->indRetBytes + rc->indArgBytes;
    if (frameAbove) { ins(OP_STACK_MOVE, std::to_string(frameAbove), "frame base"); em_.popD(frameAbove); }
    ins(OP_CALL_IND, std::to_string(3) + ", " + std::to_string(rc->indRetBytes) + ", 0", "call *");

    int retW = 0;
    if (rc->indRetBytes > 0) {
        Type* rt = rc->indRetType;
        retW = (rt && !rt->isStruct() && rt->kind != TypeKind::Exist) ? (typeWidth(rt) > 0 ? typeWidth(rt) : 8) : 8;
        loadSlot(0, retW, 0);
    }
    ins(OP_SCOPE_POP);
    jumpTo(lEnd1);
    label(lSkip1);
    pushConst(8, 0);
    popReg(0, 8);
    label(lEnd1);
    if (retW > 0) pushReg(0, retW);
}
void CodeGen::emitIndirectVariadicCall(Expr* e, FuncInstance* inst) {
    ResolvedCall* rc = e->resolved;
    const size_t fixedN = rc->indParamTypes.size();
    const size_t extraN = e->args.size() > fixedN ? e->args.size() - fixedN : 0;
    // 目标表达式先求值并压栈（实参求值可能覆盖 R0..R3；链式调用的目标自身也会写寄存器）
    if (rc->fnSlotGlobal()) {
        auto so = staticOff_.find("G::" + rc->fnPtrGlobal);
        if (so != staticOff_.end()) {
            pushStaticsBase(inst);
            pushConst(8, static_cast<uint64_t>(so->second));
            insT(OP_ADD, TD_PTR);
            popReg(1, 8);
            storeSlot(1, 8, tempOffset(inst, 22));
            loadPtr(3, 8, tempOffset(inst, 22));
        } else {
            pushConst(8, 0);
            popReg(3, 8);
        }
        pushReg(3, 8);
    } else if (rc->fnPtrSlot < 0) {
        emitExpr(e->lhs.get(), inst);
    } else {
        auto it = inst->slots.find(rc->fnPtrSlot);
        if (it == inst->slots.end()) {
            Diag::error(e->loc, "internal: function pointer slot not found");
            pushConst(8, 0);
            return;
        }
        loadSlot(3, 8, it->second.offset);
        pushReg(3, 8);
    }

    // 固定实参 → R4+i（与直接变参调用同序）
    for (size_t i = 0; i < fixedN; ++i) {
        emitExpr(e->args[i].get(), inst);
        Type* pt = rc->indParamTypes[i];
        if (pt) coerceOnStack(e->args[i]->type, pt, inst);
        int w = pt ? (pt->isStruct() ? 8 : (pt->kind == TypeKind::Exist ? 16 : typeWidth(pt))) : 8;
        if (w <= 0) w = 8;
        popReg(4 + static_cast<int>(i), w);
    }
    // 额外实参先压栈（保持顺序），再逆序写入堆块
    for (size_t j = 0; j < extraN; ++j) {
        emitExpr(e->args[fixedN + j].get(), inst);
        coerceOnStack(e->args[fixedN + j]->type, Type::make(TypeKind::U64), inst);
        popReg(0, 8);
        pushReg(0, 8);
    }
    const int bslot = tempOffset(inst, 0);
    ins(OP_NEW_ARRAY, std::to_string((extraN + 1) * 8) + " " + std::to_string(bslot), "vararg block");
    for (size_t j = extraN; j-- > 0;) {
        popReg(2, 8);
        loadSlot(1, 8, bslot);
        pushReg(1, 8);
        pushConst(8, 8 + static_cast<uint64_t>(j) * 8);
        insT(OP_ADD, TD_PTR);
        popReg(1, 8);
        storeSlot(1, 8, tempOffset(inst, 1));
        storePtr(2, 8, tempOffset(inst, 1));
    }
    {   // 块首 count
        loadSlot(0, 8, bslot);
        storeSlot(0, 8, tempOffset(inst, 1));
        pushConst(8, static_cast<uint64_t>(extraN));
        popReg(2, 8);
        storePtr(2, 8, tempOffset(inst, 1));
    }
    // 目标句柄在数据栈顶（先于实参求值压入）→ 取进 R3；块指针进 R2
    popReg(3, 8);
    loadSlot(2, 8, bslot);
    const int hvSlot = tempOffset(inst, 21);
    storeSlot(3, 8, hvSlot);
    std::string lGoV = newLabel("Lindgo_v"), lSkipV = newLabel("Lindskip_v"), lEndV = newLabel("Lindend_v");
    loadSlot(3, 8, hvSlot); pushReg(3, 8); pushConst(8, 0);
    emitCompare(BinaryOp::Ne, Type::make(TypeKind::U64), inst);
    branchOnFlag(lGoV, lSkipV);
    label(lGoV);
    loadSlot(3, 8, hvSlot);
    pushReg(3, 8); pushConst(8, 8); insT(OP_ADD, TD_PTR); popReg(1, 8);
    storeSlot(1, 8, tempOffset(inst, 22));
    loadPtr(3, 8, hvSlot);
    pushReg(3, 8); pushConst(8, 0);
    emitCompare(BinaryOp::Ne, Type::make(TypeKind::U64), inst);
    branchOnFlag(lGoV + "_b", lSkipV);
    label(lGoV + "_b");
    ins(jadeight::OP_CLOSURE_ENV_SLOT, std::to_string(tempOffset(inst, 22)), "set closure env from slot");
    ins(OP_SCOPE_PUSH, "", "call * ...");
    if (rc->indRetBytes > 0) {
        ins(OP_STACK_ALLOC, std::to_string(rc->indRetBytes), "ret area");
        em_.pushD(rc->indRetBytes);
    }
    int argBytes = 0;
    for (size_t i = 0; i < fixedN; ++i) {
        Type* pt = rc->indParamTypes[i];
        int w = pt ? (pt->isStruct() ? 8 : (pt->kind == TypeKind::Exist ? 16 : typeWidth(pt))) : 8;
        if (w <= 0) w = 8;
        pushReg(4 + static_cast<int>(i), w);
        argBytes += w;
    }
    pushReg(2, 8);                    // 隐藏 __va
    argBytes += 8;
    const int frameAbove = rc->indRetBytes + argBytes;
    if (frameAbove) { ins(OP_STACK_MOVE, std::to_string(frameAbove), "frame base"); em_.popD(frameAbove); }
    ins(OP_CALL_IND, std::to_string(3) + ", " + std::to_string(rc->indRetBytes) + ", 0", "call *");
    int retW = 0;
    if (rc->indRetBytes > 0) {
        Type* rt = rc->indRetType;
        if (rt && !rt->isStruct() && rt->kind != TypeKind::Exist) {
            retW = typeWidth(rt);
            if (retW <= 0) retW = 8;
            loadSlot(0, retW, 0);
        } else {
            retW = 8;
            loadSlot(0, 8, 0);
        }
    }
    ins(OP_SCOPE_POP);
    if (retW > 0) { jumpTo(lEndV); }
    jumpTo(lEndV);
    label(lSkipV);
    pushConst(8, 0);
    popReg(0, 8);
    label(lEndV);
    if (retW > 0) pushReg(0, retW);
}

void CodeGen::emitVariadicCall(FuncInstance* callee, std::vector<ExprPtr>& args, FuncInstance* inst) {
    const size_t fixedN = callee->paramTypes.size() - 1;   // 不含隐藏 __va
    const size_t extraN = args.size() > fixedN ? args.size() - fixedN : 0;
    // 1) 固定实参 → R4+i
    for (size_t i = 0; i < fixedN; ++i) {
        emitExpr(args[i].get(), inst);
        coerceOnStack(args[i]->type, callee->paramTypes[i], inst);
        Type* pt = callee->paramTypes[i];
        int w = pt->isStruct() ? 8 : (pt->kind == TypeKind::Exist ? 16 : typeWidth(pt));
        if (w <= 0) w = 8;
        popReg(4 + static_cast<int>(i), w);
    }
    // 2) 额外实参先压栈（避免与堆块指针的临时槽冲突）
    for (size_t j = 0; j < extraN; ++j) {
        emitExpr(args[fixedN + j].get(), inst);
        coerceOnStack(args[fixedN + j]->type, Type::make(TypeKind::U64), inst);
        popReg(0, 8);
        pushReg(0, 8);
    }
    // 3) 堆块：[count][extra...]
    const int bslot = tempOffset(inst, 0);          // 帧内只有 6 个 temp 槽（0..5）
    ins(OP_NEW_ARRAY, std::to_string((extraN + 1) * 8) + " " + std::to_string(bslot), "vararg block");
    for (size_t j = extraN; j-- > 0;) {   // 逆序弹出，写入块内
        popReg(2, 8);                     // 实参值 → R2（不占 temp）
        loadSlot(1, 8, bslot);            // 块指针
        pushReg(1, 8);
        pushConst(8, 8 + static_cast<uint64_t>(j) * 8);
        insT(OP_ADD, TD_PTR);
        popReg(1, 8);
        storeSlot(1, 8, tempOffset(inst, 1));   // 地址 → temp1
        storePtr(2, 8, tempOffset(inst, 1));
    }
    {   // count（块首 8 字节）
        loadSlot(0, 8, bslot);
        storeSlot(0, 8, tempOffset(inst, 1));
        pushConst(8, static_cast<uint64_t>(extraN));
        popReg(2, 8);
        storePtr(2, 8, tempOffset(inst, 1));
    }
    // 4) 调用窗口：固定参数 + __va 块指针
    // 注意：SCOPE_PUSH 之后帧基址改变，必须在压栈前把块指针取进寄存器
    loadSlot(3, 8, bslot);
    ins(OP_SCOPE_PUSH, "", "call " + callee->key);
    if (callee->retBytes > 0) {
        ins(OP_STACK_ALLOC, std::to_string(callee->retBytes), "ret area");
        em_.pushD(callee->retBytes);
    }
    for (size_t i = 0; i < fixedN; ++i) {
        Type* pt = callee->paramTypes[i];
        int w = pt->isStruct() ? 8 : (pt->kind == TypeKind::Exist ? 16 : typeWidth(pt));
        if (w <= 0) w = 8;
        pushReg(4 + static_cast<int>(i), w);
    }
    pushReg(3, 8);                        // __va（压栈前取自帧槽的块指针）
    const int pushedBytes = callee->paramBytes;   // 含 __va（8B）
    const int frameAbove = callee->retBytes + pushedBytes;
    if (frameAbove) { ins(OP_STACK_MOVE, std::to_string(frameAbove), "frame base"); em_.popD(frameAbove); }
    ins(OP_CALL, std::to_string(instanceIndex(callee)) + ", " + std::to_string(callee->retBytes) + ", 0", "call " + callee->key);
    // 读返回值到寄存器（在调用作用域内），SCOPE_POP 还原 sp/scope 后再压回表达式栈
    int rw = 0;
    if (callee->retBytes > 0) {
        Type* rt = callee->retType;
        if (rt->isStruct()) { loadSlot(0, 8, 0); }
        else if (rt->kind == TypeKind::Exist) { loadSlot(1, 8, 0); loadSlot(0, 8, 8); }
        else {
            rw = typeWidth(rt);
            if (rw <= 0) rw = 8;
            loadSlot(0, rw, 0);
        }
    }
    ins(OP_SCOPE_POP);
    if (callee->retBytes > 0) {
        Type* rt = callee->retType;
        if (rt->isStruct()) pushReg(0, 8);
        else if (rt->kind == TypeKind::Exist) { pushReg(1, 8); pushReg(0, 8); }
        else pushReg(0, rw);
    }
}

void CodeGen::emitStaticCall(FuncInstance* callee, std::vector<ExprPtr>& args, FuncInstance* inst) {
    int idx = instanceIndex(callee);
    if (callee->fn && callee->fn->isVariadic) {
        emitVariadicCall(callee, args, inst);
        return;
    }
    if (args.size() > 8) {
        Diag::error({0, 0}, "internal: too many arguments (>8)");
        return;
    }
    // 参数在 SCOPE_PUSH 前求值：先全部压栈（嵌套调用不会互相覆盖 R4+），再逆序弹入 R4+i
    for (size_t i = 0; i < args.size(); ++i) {
        emitExpr(args[i].get(), inst);
        if (i < callee->paramTypes.size()) coerceOnStack(args[i]->type, callee->paramTypes[i], inst);
        else coerceOnStack(args[i]->type, Type::make(TypeKind::U64), inst);
    }
    for (size_t i = args.size(); i-- > 0;) {
        int w = 8;
        if (i < callee->paramTypes.size()) {
            Type* pt = callee->paramTypes[i];
            w = pt->isStruct() ? 8 : (pt->kind == TypeKind::Exist ? 16 : typeWidth(pt));
        }
        if (w <= 0) w = 8;
        popReg(4 + static_cast<int>(i), w);
    }
    ins(OP_SCOPE_PUSH, "", "call " + callee->key);
    if (callee->retBytes > 0) {
        ins(OP_STACK_ALLOC, std::to_string(callee->retBytes), "ret area");
        em_.pushD(callee->retBytes);
    }
    for (size_t i = 0; i < args.size(); ++i) {
        int w = 8;
        if (i < callee->paramTypes.size()) {
            Type* pt = callee->paramTypes[i];
            w = pt->isStruct() ? 8 : (pt->kind == TypeKind::Exist ? 16 : typeWidth(pt));
        }
        if (w <= 0) w = 8;
        pushReg(4 + static_cast<int>(i), w);
    }
    // 帧基址 X：CALL 用「调用者 CALL 时的 sp」当被调函数帧基址，故先把 sp 收回 X。
    // ret 区在 [X, X+retBytes)，参数在 [X+retBytes, …)，与 v2 的内存布局完全一致。
    int pushedBytes = callee->paramBytes;
    for (size_t i = callee->paramTypes.size(); i < args.size(); ++i) pushedBytes += 8;
    const int frameAbove = callee->retBytes + pushedBytes;
    if (frameAbove) { ins(OP_STACK_MOVE, std::to_string(frameAbove), "frame base"); em_.popD(frameAbove); }
    ins(OP_CALL, std::to_string(idx) + ", " + std::to_string(callee->retBytes) + ", 0", "call " + callee->key);
    // 读返回值到寄存器（v3 的 RET 已把 sp/scope 还原，此处 sp 就是 X）
    if (callee->retBytes > 0) {
        if (callee->retType->isStruct()) {
            loadSlot(0, 8, 0);
        } else if (callee->retType->kind == TypeKind::Exist) {
            loadSlot(1, 8, 0);   // data
            loadSlot(0, 8, 8);   // vt
        } else {
            int w = typeWidth(callee->retType);
            if (w <= 0) w = 8;
            loadSlot(0, w, 0);
        }
    }
    ins(OP_SCOPE_POP);   // sp 恢复到调用前位置
    if (callee->retBytes > 0) {
        if (callee->retType->isStruct()) {
            pushReg(0, 8);
        } else if (callee->retType->kind == TypeKind::Exist) {
            pushReg(1, 8);       // data
            pushReg(0, 8);       // vt（在栈顶）
        } else {
            int w = typeWidth(callee->retType);
            if (w <= 0) w = 8;
            pushReg(0, w);
        }
    }
}

// 对象地址（方法调用的 this）
void CodeGen::emitObjectAddress(Expr* obj, FuncInstance* inst) {
    if (!obj) { pushConst(8, 0); return; }
    if (obj->type && obj->type->kind == TypeKind::Ptr) {
        emitExpr(obj, inst);
    } else {
        emitAddress(obj, inst);
    }
}

// 静态方法调用（obj.method(args)）
void CodeGen::emitMethodCall(FuncInstance* callee, Expr* obj, std::vector<ExprPtr>& args, FuncInstance* inst) {
    int idx = instanceIndex(callee);
    if (args.size() + 1 > 8) {
        Diag::error({0, 0}, "internal: too many arguments (>7)");
        return;
    }
    // this + 参数在 SCOPE_PUSH 前求值（调用者 base）
    emitObjectAddress(obj, inst);
    popReg(4, 8);
    for (size_t i = 0; i < args.size(); ++i) {
        emitExpr(args[i].get(), inst);
        if (i + 1 < callee->paramTypes.size()) {
            coerceOnStack(args[i]->type, callee->paramTypes[i + 1], inst);
        }
        Type* pt = callee->paramTypes[i + 1];
        int w = pt->isStruct() ? 8 : (pt->kind == TypeKind::Exist ? 16 : typeWidth(pt));
        if (w <= 0) w = 8;
        popReg(5 + static_cast<int>(i), w);
    }
    ins(OP_SCOPE_PUSH, "", "method " + callee->key);
    if (callee->retBytes > 0) {
        ins(OP_STACK_ALLOC, std::to_string(callee->retBytes), "ret area");
        em_.pushD(callee->retBytes);
    }
    pushReg(4, 8);
    for (size_t i = 0; i < args.size(); ++i) {
        Type* pt = callee->paramTypes[i + 1];
        int w = pt->isStruct() ? 8 : (pt->kind == TypeKind::Exist ? 16 : typeWidth(pt));
        if (w <= 0) w = 8;
        pushReg(5 + static_cast<int>(i), w);
    }
    const int frameAbove = callee->retBytes + callee->paramBytes;
    if (frameAbove) { ins(OP_STACK_MOVE, std::to_string(frameAbove), "frame base"); em_.popD(frameAbove); }
    ins(OP_CALL, std::to_string(idx) + ", " + std::to_string(callee->retBytes) + ", 0", "call " + callee->key);
    // 读返回值到寄存器（SCOPE_POP 会重置 sp）
    if (callee->retBytes > 0) {
        if (callee->retType->isStruct()) {
            loadSlot(0, 8, 0);
        } else if (callee->retType->kind == TypeKind::Exist) {
            loadSlot(1, 8, 0);   // data
            loadSlot(0, 8, 8);   // vt
        } else {
            int w = typeWidth(callee->retType);
            if (w <= 0) w = 8;
            loadSlot(0, w, 0);
        }
    }
    ins(OP_SCOPE_POP);   // sp 恢复到调用前位置
    // 压回返回值
    if (callee->retBytes > 0) {
        if (callee->retType->isStruct()) {
            pushReg(0, 8);
        } else if (callee->retType->kind == TypeKind::Exist) {
            pushReg(1, 8);       // data
            pushReg(0, 8);       // vt（在栈顶）
        } else {
            int w = typeWidth(callee->retType);
            if (w <= 0) w = 8;
            pushReg(0, w);
        }
    }
}

// 动态派发：存在类型方法调用
void CodeGen::emitDynamicCall(Expr* e, FuncInstance* inst) {
    // lhs 是盒：data 槽 / vt 槽
    Expr* obj = e->lhs.get();
    int dataOff = 0, vtOff = 8;
    VarSlot* vs = nullptr;
    if (obj->kind == ExprKind::VarRef) {
        vs = findSlot(inst, obj->name);
    }
    int mIdx = e->resolved ? e->resolved->witnessMethodIndex : 0;
    // 协议方法参数类型（用于参数强制转换）
    std::vector<Type*> protoParamTypes;
    {
        auto pit = sema_->protocols.find(e->resolved ? e->resolved->protoName : "");
        if (pit != sema_->protocols.end()) {
            for (auto& m : pit->second->methods) {
                if (m.index == mIdx) {
                    for (size_t i = 1; i < m.params.size(); ++i) {
                        protoParamTypes.push_back(sema_->resolveType(m.params[i].typeName));
                    }
                    break;
                }
            }
        }
    }
    Type* rt = e->type;
    int retBytes = 0;
    if (rt && rt->isStruct()) retBytes = 8;
    else if (rt && rt->kind == TypeKind::Exist) retBytes = 16;
    else if (rt) { retBytes = typeWidth(rt); if (retBytes < 0) retBytes = 0; }

    if (vs) {
        // === 调用者作用域内（SCOPE_PUSH 之前）：取盒 + 求值参数 ===
        // this（data 指针）→ R3；vt → temp0；方法偏移 → R2
        loadSlot(3, 8, vs->offset + dataOff);
        loadSlot(1, 8, vs->offset + vtOff);
        storeSlot(1, 8, tempOffset(inst, 0));       // temp0 = vt
        loadSlot(0, 8, tempOffset(inst, 0));
        pushReg(0, 8);
        pushConst(8, static_cast<uint64_t>(mIdx) * 4);
        insT(OP_ADD, TD_PTR);
        popReg(0, 8);
        storeSlot(0, 8, tempOffset(inst, 1));       // temp1 = vt+mIdx*4
        loadPtr(2, 4, tempOffset(inst, 1));         // R2 = 方法偏移
        // 方法参数 → R5+i（与静态调用一致：压栈前求值，用调用者的 base）
        if (e->args.size() > 7) {
            Diag::error({0, 0}, "internal: too many dynamic arguments (>7)");
        }
        for (size_t i = 0; i < e->args.size(); ++i) {
            emitExpr(e->args[i].get(), inst);
            if (i < protoParamTypes.size()) {
                coerceOnStack(e->args[i]->type, protoParamTypes[i], inst);
            }
            Type* at = (i < protoParamTypes.size()) ? protoParamTypes[i] : e->args[i]->type;
            int w = at->isStruct() ? 8 : (at->kind == TypeKind::Exist ? 16 : typeWidth(at));
            if (w <= 0) w = 8;
            popReg(5 + static_cast<int>(i), w);
        }
        // === 新作用域：压 this + 参数 + 调用 ===
        ins(OP_SCOPE_PUSH, "", "dynamic dispatch " + std::string(e->name));
        if (retBytes > 0) {
            ins(OP_STACK_ALLOC, std::to_string(retBytes), "ret area");
            em_.pushD(retBytes);
        }
        pushReg(3, 8);   // this（data 指针）
        for (size_t i = 0; i < e->args.size(); ++i) {
            Type* at = (i < protoParamTypes.size()) ? protoParamTypes[i] : e->args[i]->type;
            int w = at->isStruct() ? 8 : (at->kind == TypeKind::Exist ? 16 : typeWidth(at));
            if (w <= 0) w = 8;
            pushReg(5 + static_cast<int>(i), w);
        }
        // 帧基址 X：先收 sp，再把目标绝对地址压顶；CALL_IND 弹掉它，sp 恰好回到 X
        int argBytesAll = 8;
        for (size_t i = 0; i < e->args.size(); ++i) {
            Type* at = (i < protoParamTypes.size()) ? protoParamTypes[i] : e->args[i]->type;
            argBytesAll += at->isStruct() ? 8 : (at->kind == TypeKind::Exist ? 16 : typeWidth(at));
        }
        // target = bcBase + off → R3（先算到寄存器，免得压栈压进帧里）
        insT(OP_PUSH_REG, kRegPush(VmNum::U64), "R12");
        em_.pushD(8);
        pushReg(2, 8);
        insT(OP_ADD, TD_U64);
        em_.popD(8);
        popReg(3, 8);
        // sp 收回帧基址 X，再 CALL_IND（目标从寄存器取，不占栈）
        ins(OP_STACK_MOVE, std::to_string(retBytes + argBytesAll), "frame base");
        em_.popD(retBytes + argBytesAll);
        ins(OP_CALL_IND, "R3, " + std::to_string(retBytes) + ", 0", "dynamic dispatch");
        // 返回值读取到寄存器（SCOPE_POP 会重置 sp）
        if (rt && rt->isStruct()) {
            loadSlot(0, 8, 0);
        } else if (rt && rt->kind == TypeKind::Exist) {
            loadSlot(1, 8, 0);   // data
            loadSlot(0, 8, 8);   // vt
        } else if (rt) {
            int w = typeWidth(rt);
            if (w <= 0) w = 8;
            loadSlot(0, w, 0);
        }
        // 弹出 ret 区 + 参数 + this（参数按协议参数类型宽度）
        int argBytes = 8;
        for (size_t i = 0; i < e->args.size(); ++i) {
            Type* at = (i < protoParamTypes.size()) ? protoParamTypes[i] : e->args[i]->type;
            argBytes += at->isStruct() ? 8 : (at->kind == TypeKind::Exist ? 16 : typeWidth(at));
        }
        ins(OP_SCOPE_POP);   // sp 恢复到调用前位置（帧由 CALL_IND/RET 还原）
        // 压回返回值
        if (rt && rt->isStruct()) {
            pushReg(0, 8);
        } else if (rt && rt->kind == TypeKind::Exist) {
            pushReg(1, 8);       // data
            pushReg(0, 8);       // vt（在栈顶）
        } else if (rt) {
            int w = typeWidth(rt);
            if (w <= 0) w = 8;
            pushReg(0, w);
        }
    } else {
        pushConst(8, 0);
    }
}

void CodeGen::emitExternCall(Expr* e, FuncInstance* inst) {
    ResolvedCall* rc = e->resolved;
    int idx = rc ? rc->externIndex : 0;
    Decl* d = sema_->externs[idx];
    // 可移植产物里的库可能整组不可用（没有匹配的平台构建、下载也失败）→ 运行期抛异常。
    // 这里不在 try 里就提示一句，但仍然照常编译（用户要的就是"提示但通过"）。
    if (gOpts.portableLibs && tryDepth_ == 0 && !em_.counting) {
        Diag::warn(e->loc, "extern '" + d->name + "' 来自可移植库：库不可用时会抛异常，"
                           "此处不在 try/catch 中（仍然编译）");
    }
    int argBytes = 0;
    std::vector<Type*> argTypes;
    for (auto& tn : d->externTypes) argTypes.push_back(sema_->resolveType(tn));
    int retBytes = 0;
    Type* rt = sema_->resolveType(d->externRetType);
    retBytes = typeWidth(rt);
    if (retBytes < 0) retBytes = 0;
    if (retBytes > 8) retBytes = 8;

    if (e->args.size() > 8) {
        // >8 个实参放不进 R4..R11：不推调用作用域，直接在表达式栈顶构造 [ret][args] 连续窗口
        int argBytesAll2 = 0;
        for (size_t i = 0; i < e->args.size() && i < argTypes.size(); ++i) {
            int w = typeWidth(argTypes[i]);
            if (w <= 0) w = 8;
            argBytesAll2 += w;
        }
        const int frameBytes = inst->retBytes + inst->paramBytes + inst->localBytes;
        const int baseOff = frameBytes + em_.depth;
        if (retBytes > 0) {
            ins(OP_STACK_ALLOC, std::to_string(retBytes), "extern ret area");
            em_.pushD(retBytes);
        }
        const int argsOff = baseOff + retBytes;
        for (size_t i = 0; i < e->args.size() && i < argTypes.size(); ++i) {
            emitExpr(e->args[i].get(), inst);
            coerceOnStack(e->args[i]->type, argTypes[i], inst);
        }
        // >8 实参窗口：[ret][args...]（baseOff 是 ret 区，argsOff = baseOff + retBytes）。
        // EXTERN_CALL 的第二个操作数是「实参区」基址，必须传 argsOff；retOff 才是 baseOff。
        ins(OP_EXTERN_CALL, std::to_string(idx) + " " + std::to_string(argsOff) + " " + std::to_string(baseOff));
        if (retBytes > 0) loadSlot(0, retBytes, baseOff);
        ins(OP_STACK_MOVE, std::to_string(argBytesAll2 + retBytes), "pop extern frame");
        em_.popD(argBytesAll2 + retBytes);
        if (retBytes > 0) pushReg(0, retBytes);
        return;
    }
    // 调用者作用域内求值参数 → R4+i（SCOPE_PUSH 后基址已变）
    for (size_t i = 0; i < e->args.size() && i < argTypes.size(); ++i) {
        emitExpr(e->args[i].get(), inst);
        coerceOnStack(e->args[i]->type, argTypes[i], inst);
        int w = typeWidth(argTypes[i]);
        if (w <= 0) w = 8;
        argBytes += w;
        popReg(4 + static_cast<int>(i), w);
    }
    ins(OP_SCOPE_PUSH, "", "extern " + d->name);
    for (size_t i = 0; i < e->args.size() && i < argTypes.size(); ++i) {
        int w = typeWidth(argTypes[i]);
        if (w <= 0) w = 8;
        pushReg(4 + static_cast<int>(i), w);
    }
    if (retBytes > 0) {
        ins(OP_STACK_ALLOC, std::to_string(retBytes), "extern ret area");
        em_.pushD(retBytes);
    }
    ins(OP_EXTERN_CALL, std::to_string(idx) + " 0 " + std::to_string(argBytes));
    // 返回值取到寄存器（SCOPE_POP 会重置 sp）
    if (retBytes > 0) {
        loadSlot(0, retBytes, argBytes);
    }
    ins(OP_STACK_MOVE, std::to_string(argBytes + retBytes), "pop extern frame");
    em_.popD(argBytes + retBytes);
    ins(OP_SCOPE_POP);   // sp 恢复到调用前位置
    if (retBytes > 0) {
        pushReg(0, retBytes);
    }
}

void CodeGen::emitCallExpr(Expr* e, FuncInstance* inst) {
    ResolvedCall* rc = e->resolved;
    if (rc && rc->isIndirect) { emitIndirectCall(e, inst); return; }
    const std::string& name = e->callee;
    // ECS 无模板调用
    if (name == "spawn" || name == "despawn" || name == "alive" || name == "entity_count") {
        emitEcs(e, inst, name, "");
        return;
    }
    // 可变参数：va_arg(i[, T]) → 读 [R15 + paramBytes + i*8]
    if (name == "va_arg") {
        auto* idxE = e->args[0].get();
        // 块布局：[count][arg0][arg1]...；__va 是隐藏参数（u64）
        VarSlot* va = findSlot(inst, "__va");
        if (!va) {
            Diag::error(e->loc, "va_arg 只能用在可变参数函数里");
            pushConst(8, 0);
            return;
        }
        loadSlot(0, 8, va->offset);
        pushReg(0, 8);
        emitExpr(idxE, inst);
        coerceOnStack(idxE->type, Type::make(TypeKind::U64), inst);
        pushConst(8, 8);
        insT(OP_MUL, TD_U64);
        pushConst(8, 8);                       // 跳过 [count]
        insT(OP_ADD, TD_U64);
        insT(OP_ADD, TD_PTR);
        popReg(0, 8);
        storeSlot(0, 8, tempOffset(inst, 0));
        loadPtr(0, 8, tempOffset(inst, 0));
        Type* rt = e->type;
        int w = rt ? typeWidth(rt) : 8;
        if (w <= 0 || w > 8) w = 8;
        pushReg(0, w);
        return;
    }
    if (name == "__ptext") {
        emitExpr(e->args[0].get(), inst);
        callHelper("__print_str", 8, inst);     // 文本直打（无换行）
        return;
    }
    if (name == "__pval") {
        Type* t = e->args[0]->type;
        emitExpr(e->args[0].get(), inst);
        if (!t) return;
        switch (t->kind) {
            case TypeKind::Char: insT(OP_COUT, TD_U8, ""); em_.popD(1); return;
            case TypeKind::Bool: callHelper("__print_bool", 1, inst); return;
            case TypeKind::U8: popReg(0, 1); pushReg(0, 4); insT(OP_COUT, TD_U32, ""); em_.popD(4); return;
            case TypeKind::U16: popReg(0, 2); pushReg(0, 4); insT(OP_COUT, TD_U32, ""); em_.popD(4); return;
            case TypeKind::U32: case TypeKind::Ent: insT(OP_COUT, TD_U32, ""); em_.popD(4); return;
            case TypeKind::I8: case TypeKind::I16: case TypeKind::I32: case TypeKind::I64:
                coerceOnStack(t, Type::make(TypeKind::I64), inst);
                callHelper("__print_i64", 8, inst); return;
            case TypeKind::U64: insT(OP_COUT, TD_U64, ""); em_.popD(8); return;
            case TypeKind::F64:
                coerceOnStack(t, Type::make(TypeKind::F64), inst);
                callHelper("__print_f64", 8, inst); return;
            case TypeKind::Ptr: {
                Type* p = t->pointee;
                if (p && (p->kind == TypeKind::U8 || p->kind == TypeKind::Char)) callHelper("__print_str", 8, inst);
                else callHelper("__print_u64", 8, inst);
                return;
            }
            default: em_.popD(8); return;
        }
    }
    if (name == "__pfp") {
        FuncInstance* h = helper("__pfp");
        if (!h) return;
        // 两个实参全部求值完再 pop 到 R4/R5：之前先 pop 到 R4 再 emitExpr(arg1)，
        // arg1 若含函数调用（如 TX_calcMul(...)）会改写 R4，导致 prec 变成垃圾值、__pfp 死循环。
        emitExpr(e->args[0].get(), inst);              // prec
        coerceOnStack(e->args[0]->type, Type::make(TypeKind::U64), inst);
        emitExpr(e->args[1].get(), inst);              // v（f64 位模式 8 字节）
        coerceOnStack(e->args[1]->type, Type::make(TypeKind::F64), inst);
        popReg(5, 8);
        popReg(4, 8);
        ins(OP_SCOPE_PUSH, "", "call helper __pfp");
        pushReg(4, 8);
        pushReg(5, 8);
        ins(OP_STACK_MOVE, "16", "frame base");
        em_.popD(16);
        ins(OP_CALL, std::to_string(instanceIndex(h)) + ", 0, 0", "call helper __pfp");
        ins(OP_SCOPE_POP);   // 漏掉会让 scopeDepth 永久 +1，SCOPE_BASE 漂移到当前 sp，后续局部变量/参数全错位
        return;
    }
    if (name == "__pwdec") {
        // 双参 helper：R4/R5 传参（callHelper 只支持单寄存器，这里手写调用序列）
        FuncInstance* h = helper("__pwdec");
        if (!h) return;
        emitExpr(e->args[0].get(), inst);
        coerceOnStack(e->args[0]->type, Type::make(TypeKind::U64), inst);
        emitExpr(e->args[1].get(), inst);
        coerceOnStack(e->args[1]->type, Type::make(TypeKind::U64), inst);
        popReg(5, 8);
        popReg(4, 8);
        ins(OP_SCOPE_PUSH, "", "call helper __pwdec");
        pushReg(4, 8);
        pushReg(5, 8);
        ins(OP_STACK_MOVE, "16", "frame base");
        em_.popD(16);
        ins(OP_CALL, std::to_string(instanceIndex(h)) + ", 0, 0", "call helper __pwdec");
        ins(OP_SCOPE_POP);
        return;
    }
    if (name == "__poct") {
        emitExpr(e->args[0].get(), inst);
        coerceOnStack(e->args[0]->type, Type::make(TypeKind::U64), inst);
        callHelper("__print_oct", 8, inst);
        return;
    }
    if (name == "__phex") {
        emitExpr(e->args[0].get(), inst);
        coerceOnStack(e->args[0]->type, Type::make(TypeKind::U64), inst);
        callHelper("__print_hex", 8, inst);
        return;
    }
    // 内建
    if (name == "print") {
        for (auto& a : e->args) emitPrint(a.get(), inst);
        return;
    }
    if (name == "printc") {
        emitExpr(e->args[0].get(), inst);
        coerceOnStack(e->args[0]->type, Type::make(TypeKind::U8), inst);
        insT(OP_COUT, TD_U8, "", "printc");
        em_.popD(1);
        return;
    }
    if (name == "sqrt" || name == "log") {
        Type* at = e->args[0]->type;
        emitExpr(e->args[0].get(), inst);
        coerceOnStack(at, Type::make(TypeKind::F64), inst);
        insT(name == "sqrt" ? OP_SQRT : OP_LOG, TD_F64);
        return;
    }
    if (name == "getsystem") {
        // GET_SYSTEM：压入 u64（低16位=平台，次16位=架构）
        ins(OP_GET_SYSTEM, "", "getsystem");
        em_.pushD(8);
        return;
    }
    if (name == "dl_reg") {
        // ISA 约定（与手写 .jasm 夹具一致）：DL_REG 的 fnOff 槽存函数指针，
        // sigOff 是签名串在帧内的首地址（字符串字节本身）。故把签名字面量逐字节
        // 压进调用作用域，再把它在帧内的偏移传给 DL_REG。
        emitExpr(e->args[0].get(), inst);
        coerceOnStack(e->args[0]->type, Type::make(TypeKind::U64), inst);
        popReg(4, 8);
        if (e->args.size() < 2 || e->args[1]->kind != ExprKind::StrLit) {
            Diag::error(e->loc, "dl_reg signature must be a string literal");
            pushConst(8, 0);
            return;
        }
        const std::string& sig = e->args[1]->strVal;
        const int sigOff = 8;
        const int outOff = sigOff + static_cast<int>(sig.size()) + 1;
        ins(OP_SCOPE_PUSH, "", "dl_reg");
        pushReg(4, 8);                          // base+0: fn
        for (unsigned char c : sig) pushConst(1, c);   // base+8..: 签名字节
        pushConst(1, 0);                        // NUL
        ins(OP_STACK_ALLOC, "8", "dl_reg out");
        em_.pushD(8);
        ins(OP_DL_REG, "0 " + std::to_string(sigOff) + " " + std::to_string(outOff), "dl_reg");
        loadSlot(0, 4, outOff);
        const int frameTotal = outOff + 8;
        ins(OP_STACK_MOVE, std::to_string(frameTotal), "pop dl_reg frame");
        em_.popD(frameTotal);
        ins(OP_SCOPE_POP);
        pushReg(0, 4);                          // 结果 u32
        return;
    }
    if (name == "dl_call") {
        // dl_call(idx, sigLiteral, args...)：签名串决定参数/返回值布局（编译期解析）。
        // 参数先在调用者作用域求值到 R4..，再 SCOPE_PUSH 压栈（idx→base+0，值参数→base+8..）
        std::string retName;
        std::vector<std::string> argNames;
        if (e->args.size() < 2 || e->args[1]->kind != ExprKind::StrLit ||
            !dlParseSig(e->args[1]->strVal, retName, argNames)) {
            pushConst(8, 0);
            return;
        }
        Type* retT = dlTypeByName(retName);
        int retBytes = retT ? typeWidth(retT) : 0;
        if (retBytes < 0) retBytes = 0;
        if (retBytes > 8) retBytes = 8;
        emitExpr(e->args[0].get(), inst);                       // idx → R4
        coerceOnStack(e->args[0]->type, Type::make(TypeKind::U32), inst);
        popReg(4, 4);
        size_t n = std::min<size_t>(e->args.size() - 2, argNames.size());
        int argBytes = 0;
        for (size_t i = 0; i < n; ++i) {
            Type* at = dlTypeByName(argNames[i]);
            int w = typeWidth(at ? at : Type::make(TypeKind::U64));
            emitExpr(e->args[i + 2].get(), inst);
            coerceOnStack(e->args[i + 2]->type, at ? at : Type::make(TypeKind::U64), inst);
            popReg(5 + static_cast<int>(i), w);
            argBytes += w;
        }
        ins(OP_SCOPE_PUSH, "", "dl_call");
        pushReg(4, 4);                                          // idx → base+0
        for (size_t i = 0; i < n; ++i) {
            Type* at = dlTypeByName(argNames[i]);
            int w = typeWidth(at ? at : Type::make(TypeKind::U64));
            pushReg(5 + static_cast<int>(i), w);
        }
        if (retBytes > 0) { ins(OP_STACK_ALLOC, std::to_string(retBytes), "dl ret"); em_.pushD(retBytes); }
        // 布局：idx(4B, base+0) → 参数(base+4..) → 返回值(base+4+argBytes)
        ins(OP_DL_CALL, "0 4 " + std::to_string(4 + argBytes));
        if (retBytes > 0) loadSlot(0, retBytes, 4 + argBytes);
        ins(OP_STACK_MOVE, std::to_string(8 + argBytes + retBytes), "pop dl frame");
        em_.popD(8 + argBytes + retBytes);
        ins(OP_SCOPE_POP);
        if (retBytes > 0) pushReg(0, retBytes);
        return;
    }
    if (name == "dload") {
        // dload("x.so") → dlopen("lib/x.so", RTLD_NOW)：动态链接默认根目录 = lib/
        int idx = autoExternIndex(sema_, "dlopen");
        if (idx < 0) { pushConst(8, 0); return; }
        emitExpr(e->args[0].get(), inst);   // "lib/x.so" 地址（sema 已拼接前缀）→ R4
        popReg(4, 8);
        pushConst(4, 2);                    // RTLD_NOW → R5
        popReg(5, 4);
        ins(OP_SCOPE_PUSH, "", "dload");
        pushReg(4, 8);                      // base+0: 路径（8B）
        pushReg(5, 4);                      // base+8: 标志（4B）
        ins(OP_STACK_ALLOC, "8", "dlopen ret");
        em_.pushD(8);
        ins(OP_EXTERN_CALL, std::to_string(idx) + " 0 12"); // argBytes = 8+4
        loadSlot(0, 8, 12);
        ins(OP_STACK_MOVE, "20");
        em_.popD(20);
        ins(OP_SCOPE_POP);
        pushReg(0, 8);
        em_.pushD(8);
        return;
    }
    if (name == "memcpy") {
        // 走 extern memcpy
        externMemcpy(e, inst);
        return;
    }
    if (name == "free") {
        externFree(e, inst);
        return;
    }
    if (name == "bytecode_base") {
        pushReg(kBcBase, 8);
        return;
    }
    if (name == "manager_addr") {
        ins(OP_GET_ADDRS);
        insT(OP_POP_REG, kRegPop(VmNum::U64), "R0", "mgr");
        insT(OP_POP_REG, kRegPop(VmNum::U64), "R1");
        insT(OP_POP_REG, kRegPop(VmNum::U64), "R2");
        insT(OP_POP_REG, kRegPop(VmNum::U64), "R3");
        pushReg(0, 8);
        return;
    }
    if (name.rfind("atomic_", 0) == 0) {
        bool is64 = name.find("u64") != std::string::npos;
        int w = is64 ? 8 : 4;
        Type* wt = is64 ? Type::make(TypeKind::U64) : Type::make(TypeKind::U32);
        emitExpr(e->args[0].get(), inst);
        popReg(1, 8);
        storeSlot(1, 8, tempOffset(inst, 0));
        // 值参数必须 coerce 到目标宽度：字面量压 4 字节（u32），u64 指令 popReg(0,8)
        // 会多弹 4 字节导致栈错位（历史 bug：42 被写成 42<<32）
        if (name.find("atomic_load") == 0) {
            insT(OP_ATOMIC_LOAD, is64 ? TD_U64 : TD_U32,
                "R0, 1, " + std::to_string(tempOffset(inst, 0)));
            pushReg(0, w);
        } else if (name.find("atomic_store") == 0) {
            emitExpr(e->args[1].get(), inst);
            coerceOnStack(e->args[1]->type, wt, inst);
            popReg(0, w);
            insT(OP_ATOMIC_STORE, is64 ? TD_U64 : TD_U32,
                "R0, 1, " + std::to_string(tempOffset(inst, 0)));
        } else if (name.find("atomic_xchg") == 0) {
            emitExpr(e->args[1].get(), inst);
            coerceOnStack(e->args[1]->type, wt, inst);
            popReg(0, w);
            insT(OP_ATOMIC_XCHG, is64 ? TD_U64 : TD_U32,
                "R0, 1, " + std::to_string(tempOffset(inst, 0)));
            pushReg(0, w);
        } else if (name.find("atomic_add") == 0) {
            emitExpr(e->args[1].get(), inst);
            coerceOnStack(e->args[1]->type, wt, inst);
            popReg(0, w);
            insT(OP_ATOMIC_ADD, is64 ? TD_U64 : TD_U32,
                "R0, 1, " + std::to_string(tempOffset(inst, 0)));
            pushReg(0, w);
        } else if (name.find("atomic_cas") == 0) {
            // CAS(ptr, expected, desired)：desired → R3；expected 最后压栈
            // （VM 的 CAS 从栈顶弹 expected。注意 desired 不能放 R0：
            //  后续 expected 的 coerceOnStack 用 R0 中转会覆盖它）
            emitExpr(e->args[2].get(), inst);
            coerceOnStack(e->args[2]->type, wt, inst);
            popReg(3, w);
            emitExpr(e->args[1].get(), inst);
            coerceOnStack(e->args[1]->type, wt, inst);
            // 栈顶 = expected（w 字节）；指令弹 expected、压 U8 标志
            insT(OP_ATOMIC_CAS, is64 ? TD_U64 : TD_U32,
                "R3, 1, " + std::to_string(tempOffset(inst, 0)));
            em_.popD(w);
            em_.pushD(1);
            popReg(0, 1);      // 标志 → R0
            pushReg(0, 1);     // 结果 bool
        }
        return;
    }
    // 其余：extern 或普通函数
    if (rc && rc->isExtern) {
        emitExternCall(e, inst);
        return;
    }
    if (rc && rc->callee) {
        emitStaticCall(rc->callee, e->args, inst);
        return;
    }
    pushConst(8, 0);
}

// extern memcpy / free / malloc 辅助（编译器自动注册的 extern）
static int autoExternIndex(Sema* sema, const std::string& name) {
    for (size_t i = 0; i < sema->externs.size(); ++i) {
        if (sema->externs[i]->name == name) return static_cast<int>(i);
    }
    return -1;
}

void CodeGen::externMemcpy(Expr* e, FuncInstance* inst) {
    int idx = autoExternIndex(sema_, "memcpy");
    if (idx < 0) { pushConst(8, 0); return; }
    // 参数先在调用者作用域求值到 R4..R6，再 SCOPE_PUSH 后压栈：
    // 否则 mode0 加载会用新作用域基址读到错误槽位
    int n = static_cast<int>(std::min<size_t>(e->args.size(), 3));
    for (int i = 0; i < n; ++i) {
        emitExpr(e->args[i].get(), inst);
        coerceOnStack(e->args[i]->type, Type::make(TypeKind::U64), inst);
        popReg(4 + i, 8);
    }
    ins(OP_SCOPE_PUSH, "", "extern memcpy");
    for (int i = 0; i < n; ++i) pushReg(4 + i, 8);
    ins(OP_EXTERN_CALL, std::to_string(idx) + " 0 24");
    ins(OP_STACK_MOVE, "24");
    em_.popD(24);
    ins(OP_SCOPE_POP);
    pushReg(4, 8);      // C 语义：memcpy 返回目标指针（第一个实参）
}

void CodeGen::externFree(Expr* e, FuncInstance* inst) {
    int idx = autoExternIndex(sema_, "free");
    if (idx < 0) { pushConst(8, 0); return; }
    // 同 externMemcpy：先求值参数到 R4，再 SCOPE_PUSH 压栈
    emitExpr(e->args[0].get(), inst);
    coerceOnStack(e->args[0]->type, Type::make(TypeKind::U64), inst);
    popReg(4, 8);
    ins(OP_SCOPE_PUSH, "", "extern free");
    pushReg(4, 8);
    ins(OP_EXTERN_CALL, std::to_string(idx) + " 0 8");
    ins(OP_STACK_MOVE, "8");
    em_.popD(8);
    ins(OP_SCOPE_POP);
}

void CodeGen::emitNew(Expr* e, FuncInstance* inst) {
    int idx = autoExternIndex(sema_, "malloc");
    if (idx < 0) { pushConst(8, 0); return; }
    int elemSize = sema_->sizeOf(sema_->resolveType(e->name));
    if (elemSize <= 0) elemSize = 1;
    ins(OP_SCOPE_PUSH, "", "new " + e->name + "[]");
    emitExpr(e->rhs.get(), inst);
    coerceOnStack(e->rhs->type, Type::make(TypeKind::U64), inst);
    if (elemSize != 1) {
        pushConst(8, static_cast<uint64_t>(elemSize));
        insT(OP_MUL, TD_U64);
    }
    ins(OP_EXTERN_CALL, std::to_string(idx) + " 0 8");
    loadSlot(0, 8, 8);
    pushReg(0, 8);
    ins(OP_STACK_MOVE, "16");
    em_.popD(16);
    ins(OP_SCOPE_POP);
}

// ---------------- print ----------------
void CodeGen::emitPrint(Expr* a, FuncInstance* inst) {
    Type* t = a->type;
    emitExpr(a, inst);
    if (!t) return;
    bool printed = true;
    switch (t->kind) {
        case TypeKind::Char:
            insT(OP_COUT, TD_U8, "", "print char");
            em_.popD(1);
            break;
        case TypeKind::Bool:
            // true/false 文本（helper：b ? "true" : "false"）
            callHelper("__print_bool", 1, inst);
            break;
        case TypeKind::U8:
            popReg(0, 1);
            pushReg(0, 4);
            insT(OP_COUT, TD_U32, "", "print u8");
            em_.popD(4);
            break;
        case TypeKind::U16:
            popReg(0, 2);
            pushReg(0, 4);
            insT(OP_COUT, TD_U32, "", "print u16");
            em_.popD(4);
            break;
        case TypeKind::U32: case TypeKind::Ent:
            insT(OP_COUT, TD_U32, "", "print u32");
            em_.popD(4);
            break;
        case TypeKind::U64:
            callHelper("__print_u64", 8, inst);
            break;
        case TypeKind::I8: case TypeKind::I16: case TypeKind::I32: case TypeKind::I64:
            coerceOnStack(t, Type::make(TypeKind::I64), inst);
            callHelper("__print_i64", 8, inst);
            break;
        case TypeKind::F64:
            callHelper("__print_f64", 8, inst);
            break;
        case TypeKind::Ptr: {
            Type* p = t->pointee;
            if (p && (p->kind == TypeKind::U8 || p->kind == TypeKind::Char)) {
                callHelper("__print_str", 8, inst);
            } else {
                callHelper("__print_u64", 8, inst);
            }
            break;
        }
        case TypeKind::Struct:
            Diag::error(a->loc, "cannot print struct '" + t->name + "' directly");
            em_.popD(8);
            printed = false;
            break;
        default:
            em_.popD(8);
            printed = false;
            break;
    }
    // print 统一补换行：COUT 本身只输出值/字符（printc 因此可以拼字符串）
    if (printed) {
        pushConst(1, '\n');
        insT(OP_COUT, TD_U8, "", "print newline");
        em_.popD(1);
    }
}

// ---------------- ECS ----------------
void CodeGen::worldAddr(uint64_t off) {
    pushReg(kWorld, 8);
    pushConst(8, off);
    insT(OP_ADD, TD_PTR);
}

void CodeGen::emitEcs(Expr* e, FuncInstance* inst, const std::string& name, const std::string& tmpl) {
    auto t0 = tempOffset(inst, 0), t1 = tempOffset(inst, 1), t2 = tempOffset(inst, 2);
    auto t3 = tempOffset(inst, 3), t4 = tempOffset(inst, 4);

    if (name == "spawn") {
        worldAddr(0);
        popReg(1, 8);
        storeSlot(1, 8, t0);
        loadPtr(2, 4, t0);                    // R2 = count（R0 被 worldAddr 占用；branch 破坏 R0/R1）
        worldAddr(4);
        popReg(1, 8);
        storeSlot(1, 8, t0);
        loadPtr(3, 4, t0);                    // R3 = cap
        // count >= cap → 错误
        pushReg(2, 4);
        pushReg(3, 4);
        insCmp(CMP_LT, TD_U32);                   // count < cap
        emitBoolNot();                 // count >= cap
        std::string lOk = newLabel("spawn_ok");
        std::string lFull = newLabel("spawn_full");
        branchOnFlag(lOk, lFull);
        label(lFull);
        // 打印错误并退出
        {
            // 字符串地址
            int rel = 0;
            for (auto& [s, r] : stringRelOff_) {
                if (s == "world full") { rel = r; break; }
            }
            pushReg(kBcBase, 8);
            insT(OP_MOVI, kRegMovi(VmNum::U64), "R1, " + std::to_string(static_cast<uint64_t>(dataStart_) + rel));
            pushReg(1, 8);
            insT(OP_ADD, TD_PTR);
            callHelper("__print_str", 8, inst);
            ins(OP_HALT);
        }
        label(lOk);
        // *(u32*)world = count + 1（R2 = 旧 count 存活）
        pushReg(2, 4);                        // 旧 count（返回值）
        pushReg(2, 4);
        pushConst(4, 1);
        insT(OP_ADD, TD_U32);
        popReg(2, 4);                         // R2 = count+1
        worldAddr(0);
        popReg(1, 8);
        storeSlot(1, 8, t0);
        storePtr(2, 4, t0);                   // *(world) = count+1
        // 栈上保留旧 count（ent 返回值）
        return;
    }
    if (name == "entity_count") {
        worldAddr(0);
        popReg(1, 8);
        storeSlot(1, 8, t0);
        loadPtr(0, 4, t0);
        pushReg(0, 4);
        return;
    }
    if (name == "alive") {
        emitExpr(e->args[0].get(), inst);
        popReg(3, 4);                          // e → R3（worldAddr 破坏 R0）
        worldAddr(0);
        popReg(1, 8);
        storeSlot(1, 8, t0);
        loadPtr(1, 4, t0);                     // R1 = count
        pushReg(3, 4);
        pushReg(1, 4);
        insCmp(CMP_LT, TD_U32);                    // e < count
        return;
    }
    if (name == "despawn") {
        emitExpr(e->args[0].get(), inst);
        popReg(3, 4);                          // e → R3
        worldAddr(0);
        popReg(1, 8);
        storeSlot(1, 8, t0);
        loadPtr(1, 4, t0);                     // R1 = count
        // if (e+1 == count) count = e
        pushReg(3, 4);
        pushConst(4, 1);
        insT(OP_ADD, TD_U32);
        popReg(2, 4);                          // R2 = e+1
        pushReg(2, 4);
        pushReg(1, 4);
        insCmp(CMP_EQ, TD_U32);
        std::string lLast = newLabel("dsp_last");
        std::string lNot = newLabel("dsp_not");
        branchOnFlag(lLast, lNot);
        label(lLast);
        worldAddr(0);
        popReg(1, 8);
        storeSlot(1, 8, t0);
        storePtr(3, 4, t0);                    // count = e
        label(lNot);
        // 清所有组件的 bitset[e] = 0
        for (Decl* cd : sema_->components) {
            auto clIt = sema_->compLayout.find(cd->name);
            int bitsetOff = clIt != sema_->compLayout.end() ? clIt->second.bitsetOff : 0;
            worldAddr(static_cast<uint64_t>(bitsetOff));   // [addr]
            pushReg(3, 8);                     // [addr][e]
            insT(OP_ADD, TD_PTR);                   // [addr+e]
            popReg(1, 8);
            storeSlot(1, 8, t0);
            insT(OP_MOVI, kRegMovi(VmNum::U8), "R2, 0");
            storePtr(2, 1, t0);
        }
        return;
    }
    // 组件相关（run 除外：tmpl 是系统名而非组件名，必须先放行到 run 分支）
    auto compIt = sema_->compLayout.find(tmpl);
    if (name != "run" && compIt == sema_->compLayout.end()) { pushConst(8, 0); return; }
    const Sema::CompLayout& cl = compIt->second;
    if (name == "has" || name == "remove") {
        emitExpr(e->args[0].get(), inst);
        popReg(3, 4);                          // e → R3
        worldAddr(static_cast<uint64_t>(cl.bitsetOff));   // [addr]
        pushReg(3, 8);                         // [addr][e]
        insT(OP_ADD, TD_PTR);                       // [addr+e]
        popReg(1, 8);
        storeSlot(1, 8, t0);
        if (name == "has") {
            loadPtr(1, 1, t0);
            pushReg(1, 1);
        } else {
            insT(OP_MOVI, kRegMovi(VmNum::U8), "R2, 0");
            storePtr(2, 1, t0);
        }
        return;
    }
    if (name == "get") {
        emitExpr(e->args[0].get(), inst);
        popReg(3, 4);                          // e → R3
        worldAddr(static_cast<uint64_t>(cl.bitsetOff));   // [addr]
        pushReg(3, 8);                         // [addr][e]
        insT(OP_ADD, TD_PTR);                       // [addr+e]
        popReg(1, 8);
        storeSlot(1, 8, t0);
        loadPtr(1, 1, t0);                     // presence
        pushReg(1, 1);
        std::string lHave = newLabel("get_have");
        std::string lNone = newLabel("get_none");
        branchOnFlag(lHave, lNone);
        label(lHave);
        worldAddr(static_cast<uint64_t>(cl.dataOff));     // [addr]
        pushReg(3, 8);                         // [addr][e]
        if (cl.size != 1) {
            pushConst(8, static_cast<uint64_t>(cl.size));
            insT(OP_MUL, TD_U64);                   // [addr][e*size]
        }
        insT(OP_ADD, TD_PTR);                       // [addr+e*size]
        std::string lEnd = newLabel("get_end");
        jumpTo(lEnd);
        label(lNone);
        pushConst(8, 0);
        label(lEnd);
        return;
    }
    if (name == "add") {
        emitExpr(e->args[0].get(), inst);
        popReg(3, 4);                          // e → R3
        // bitset[e] = 1
        worldAddr(static_cast<uint64_t>(cl.bitsetOff));   // [addr]
        pushReg(3, 8);                         // [addr][e]
        insT(OP_ADD, TD_PTR);                       // [addr+e]
        popReg(1, 8);
        storeSlot(1, 8, t0);
        insT(OP_MOVI, kRegMovi(VmNum::U8), "R2, 1");
        storePtr(2, 1, t0);
        // base = world + dataOff + e*size → t1
        worldAddr(static_cast<uint64_t>(cl.dataOff));     // [addr]
        pushReg(3, 8);                         // [addr][e]
        if (cl.size != 1) {
            pushConst(8, static_cast<uint64_t>(cl.size));
            insT(OP_MUL, TD_U64);                   // [addr][e*size]
        }
        insT(OP_ADD, TD_PTR);                       // [addr+e*size]
        popReg(1, 8);
        storeSlot(1, 8, t1);
        // 逆序写入字段
        Decl* cd = sema_->structs[tmpl];
        if (cd) {
            for (int i = static_cast<int>(cd->fields.size()) - 1; i >= 0; --i) {
                size_t ai = static_cast<size_t>(i) + 1;
                if (ai >= e->args.size()) continue;
                Type* ft = sema_->resolveType(cd->fields[i].typeName);
                emitExpr(e->args[ai].get(), inst);
                coerceOnStack(e->args[ai]->type, ft, inst);
                int w = typeWidth(ft);
                if (w <= 0) w = 8;
                popReg(3, w);                  // value → R3（pushConst 会破坏 R0）
                loadSlot(1, 8, t1);
                pushReg(1, 8);
                if (cd->fields[i].offset != 0) {
                    pushConst(8, static_cast<uint64_t>(cd->fields[i].offset));
                    insT(OP_ADD, TD_PTR);
                }
                popReg(1, 8);
                storeSlot(1, 8, t2);
                storePtr(3, w, t2);
            }
        }
        return;
    }
    if (name == "run") {
        // 系统迭代
        Decl* sys = sema_->systems[tmpl];
        if (!sys) { pushConst(8, 0); return; }
        FuncInstance* upd = sema_->getInstance("sys_" + tmpl + "_update", {});
        int updIdx = upd ? instanceIndex(upd) : -1;
        int updOff = (em_.counting || !upd) ? 0 : codeOff_[updIdx];
        // count → t3, e → t4
        worldAddr(0);
        popReg(1, 8);
        storeSlot(1, 8, t0);
        loadPtr(0, 4, t0);
        storeSlot(0, 4, t3);
        insT(OP_MOVI, kRegMovi(VmNum::U32), "R0, 0");
        storeSlot(0, 4, t4);
        std::string lTop = newLabel("run_top");
        std::string lBody = newLabel("run_body");
        std::string lEnd = newLabel("run_end");
        label(lTop);
        loadSlot(0, 4, t4);
        loadSlot(1, 4, t3);
        pushReg(0, 4);
        pushReg(1, 4);
        insCmp(CMP_LT, TD_U32);
        branchOnFlag(lBody, lEnd);
        label(lBody);
        // 检查组件存在（lSkip 必须在循环外定义并 label：branchOnFlag 用 operator[] 查表，
        // 未记录的 label 会解析成 0 → 跳回函数开头）
        std::string lSkip = newLabel("run_skip");
        for (const std::string& cn : sys->componentNames) {
            auto clIt = sema_->compLayout.find(cn);
            int bitsetOff = clIt != sema_->compLayout.end() ? clIt->second.bitsetOff : 0;
            loadSlot(1, 4, t4);                // e → R1（worldAddr 只破坏 R0）
            worldAddr(static_cast<uint64_t>(bitsetOff));   // [addr]
            pushReg(1, 8);                     // [addr][e]
            insT(OP_ADD, TD_PTR);                   // [addr+e]
            popReg(2, 8);
            storeSlot(2, 8, t0);
            loadPtr(1, 1, t0);
            pushReg(1, 1);
            std::string lHas = newLabel("run_has");
            branchOnFlag(lHas, lSkip);
            label(lHas);
        }
        // 调用 update(e)（e 在 SCOPE_PUSH 前取出，避免基址错位）
        // v3 约定：sp 收回帧基址 X 后 CALL；update(ent) 的 retBytes=0、paramBytes=4
        loadSlot(4, 4, t4);                    // R4 = e
        if (upd) {
            ins(OP_SCOPE_PUSH, "", "run " + tmpl);
            pushReg(4, 4);                         // 参数 e 落在 [X, X+4)
            ins(OP_STACK_MOVE, "4", "frame base");
            em_.popD(4);
            ins(OP_CALL, std::to_string(updIdx) + ", 0, 0", "sys_" + tmpl + "_update(e)");
            ins(OP_SCOPE_POP);
        }
        (void)updOff;
        std::string lSkip2 = newLabel("run_skip2");
        jumpTo(lSkip2);
        label(lSkip);
        label(lSkip2);
        // e++
        loadSlot(0, 4, t4);
        pushReg(0, 4);
        pushConst(4, 1);
        insT(OP_ADD, TD_U32);
        popReg(0, 4);
        storeSlot(0, 4, t4);
        jumpTo(lTop);
        label(lEnd);
        return;
    }
    pushConst(8, 0);
}

