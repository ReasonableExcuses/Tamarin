// ir_builder.cpp - AST to Tamarin IR lowering implementation.

#include "tamarin/ir/ir_builder.h"
#include "tamarin/driver/module_graph.h"
#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace tamarin::ir {

using namespace ast;

// Saves and clears all per-function lowering state while synthesizing outlined bodies
// (async workers, parallel-for workers, enum destructors, lambdas, and thunks).
struct IRBuilder::OutlinedFunctionScope {
    IRBuilder& b;
    IRFunction* prevFunction = nullptr;
    BasicBlock* prevBlock = nullptr;
    ValueId prevThisValue = InvalidValue;
    const sema::Type* prevRecord = nullptr;
    bool prevMethodConst = false;
    std::vector<std::unordered_map<std::string, Binding>> prevScopeStack;
    std::vector<std::vector<CleanupItem>> prevCleanupScopes;
    std::vector<LoopTarget> prevLoopStack;
    std::vector<ValueId> prevRegionSlots;
    std::vector<ValueId> prevTaskScopeStack;
    bool prevIsAsync = false;
    ValueId prevAsyncResultPtr = InvalidValue;
    const sema::Type* prevAsyncRetTy = nullptr;

    explicit OutlinedFunctionScope(IRBuilder& builder)
        : b(builder),
          prevFunction(builder.currentFunction_),
          prevBlock(builder.currentBlock_),
          prevThisValue(builder.currentThisValue_),
          prevRecord(builder.currentRecord_),
          prevMethodConst(builder.isCurrentMethodConst_),
          prevScopeStack(std::move(builder.scopeStack_)),
          prevCleanupScopes(std::move(builder.cleanupScopes_)),
          prevLoopStack(std::move(builder.loopStack_)),
          prevRegionSlots(std::move(builder.activeRegionSlots_)),
          prevTaskScopeStack(std::move(builder.taskScopeStack_)),
          prevIsAsync(builder.isCurrentFunctionAsync_),
          prevAsyncResultPtr(builder.currentAsyncResultPtr_),
          prevAsyncRetTy(builder.currentAsyncUnderlyingRetTy_) {
        builder.currentFunction_ = nullptr;
        builder.currentBlock_ = nullptr;
        builder.currentThisValue_ = InvalidValue;
        builder.currentRecord_ = nullptr;
        builder.isCurrentMethodConst_ = false;
        builder.scopeStack_.clear();
        builder.cleanupScopes_.clear();
        builder.loopStack_.clear();
        builder.activeRegionSlots_.clear();
        builder.taskScopeStack_.clear();
        builder.isCurrentFunctionAsync_ = false;
        builder.currentAsyncResultPtr_ = InvalidValue;
        builder.currentAsyncUnderlyingRetTy_ = nullptr;
    }

    ~OutlinedFunctionScope() {
        b.currentFunction_ = prevFunction;
        b.currentBlock_ = prevBlock;
        b.currentThisValue_ = prevThisValue;
        b.currentRecord_ = prevRecord;
        b.isCurrentMethodConst_ = prevMethodConst;
        b.scopeStack_ = std::move(prevScopeStack);
        b.cleanupScopes_ = std::move(prevCleanupScopes);
        b.loopStack_ = std::move(prevLoopStack);
        b.activeRegionSlots_ = std::move(prevRegionSlots);
        b.taskScopeStack_ = std::move(prevTaskScopeStack);
        b.isCurrentFunctionAsync_ = prevIsAsync;
        b.currentAsyncResultPtr_ = prevAsyncResultPtr;
        b.currentAsyncUnderlyingRetTy_ = prevAsyncRetTy;
    }

    OutlinedFunctionScope(const OutlinedFunctionScope&) = delete;
    OutlinedFunctionScope& operator=(const OutlinedFunctionScope&) = delete;
};

IRBuilder::IRBuilder(sema::TypeChecker& checker)
    : checker_(checker) {}

ValueId IRBuilder::nextValueId() {
    return nextValueId_++;
}

std::string IRBuilder::nextLabel(const std::string& prefix) {
    return prefix + "_" + std::to_string(nextLabelId_++);
}

void IRBuilder::setInsertBlock(BasicBlock* block) {
    currentBlock_ = block;
}

bool IRBuilder::isBlockTerminated(const BasicBlock* block) const noexcept {
    return block && block->hasTerminator();
}

bool IRBuilder::isCurrentBlockTerminated() const noexcept {
    return isBlockTerminated(currentBlock_);
}

int64_t IRBuilder::registerStringLiteral(const std::string& str) {
    if (!currentModule_) return 0;
    auto it = stringLiteralIndex_.find(str);
    if (it != stringLiteralIndex_.end()) {
        return it->second;
    }
    int64_t idx = static_cast<int64_t>(currentModule_->stringLiterals.size());
    currentModule_->stringLiterals.push_back(str);
    stringLiteralIndex_.emplace(str, idx);
    return idx;
}

Instruction& IRBuilder::emit(Opcode op, const sema::Type* type) {
    Instruction inst;
    inst.opcode = op;
    inst.result = nextValueId();
    inst.type   = type;
    return emit(std::move(inst));
}

Instruction& IRBuilder::emit(Instruction inst) {
    if (inst.line == 0 && currentLine_ > 0) {
        inst.line = currentLine_;
        inst.column = currentColumn_;
    }
    if (currentBlock_ && !currentBlock_->hasTerminator()) {
        currentBlock_->instructions.push_back(std::move(inst));
        return currentBlock_->instructions.back();
    }
    deadInst_ = std::move(inst);
    return deadInst_;
}

ValueId IRBuilder::emitIntConstant(int64_t val, const sema::Type* ty) {
    Instruction c;
    c.opcode = Opcode::IConst;
    c.result = nextValueId();
    c.intImm = val;
    c.type   = ty ? ty : checker_.context().getI32();
    emit(c);
    return c.result;
}

ValueId IRBuilder::emitFloatConstant(double val, const sema::Type* ty) {
    Instruction c;
    c.opcode   = Opcode::FConst;
    c.result   = nextValueId();
    c.floatImm = val;
    c.type     = ty ? ty : checker_.context().getF64();
    emit(c);
    return c.result;
}

ValueId IRBuilder::emitBoolConstant(bool val) {
    Instruction c;
    c.opcode = Opcode::BoolConst;
    c.result = nextValueId();
    c.intImm = val ? 1 : 0;
    c.type   = checker_.context().getBool();
    emit(c);
    return c.result;
}

ValueId IRBuilder::createDropFlag(bool initialAlive) {
    Instruction dfAlloca;
    dfAlloca.opcode = Opcode::Alloca;
    dfAlloca.result = nextValueId();
    dfAlloca.type   = checker_.context().getBool();
    emit(dfAlloca);

    Instruction dfStore;
    dfStore.opcode = Opcode::Store;
    dfStore.op1    = dfAlloca.result;
    dfStore.op2    = emitBoolConstant(initialAlive);
    emit(dfStore);
    return dfAlloca.result;
}

void IRBuilder::registerParamCleanup(const std::string& name, Binding& binding) {
    if (!binding.type || binding.type->isReference() || cleanupScopes_.empty()) return;
    if (!binding.type->hasNonTrivialDestructor()) return;
    ensureDestructor(binding.type);
    binding.dropFlag = createDropFlag(true);
    cleanupScopes_.back().push_back(CleanupItem{
        .kind     = CleanupKind::Destructor,
        .ptr      = binding.ptr,
        .type     = binding.type,
        .varName  = name,
        .dropFlag = binding.dropFlag,
    });
}

ValueId IRBuilder::emitScalarIncDec(ValueId oldVal, const sema::Type* scalarTy, ast::UnaryOp op) {
    bool isInc = (op == UnaryOp::PreInc || op == UnaryOp::PostInc);
    if (scalarTy && scalarTy->isPointer()) {
        ValueId stepVal = emitIntConstant(isInc ? 1 : -1, checker_.context().getI64());
        Instruction gep;
        gep.opcode = Opcode::GetArrayElemPtr;
        gep.result = nextValueId();
        gep.op1    = oldVal;
        gep.op2    = stepVal;
        gep.type   = scalarTy->elementType ? scalarTy->elementType : checker_.context().getI8();
        emit(gep);
        return gep.result;
    }
    if (scalarTy && scalarTy->isFloat()) {
        Instruction one;
        one.opcode   = Opcode::FConst;
        one.result   = nextValueId();
        one.floatImm = 1.0;
        one.type     = scalarTy;
        emit(one);

        Instruction bin;
        bin.opcode = isInc ? Opcode::FAdd : Opcode::FSub;
        bin.result = nextValueId();
        bin.op1    = oldVal;
        bin.op2    = one.result;
        bin.type   = scalarTy;
        emit(bin);
        return bin.result;
    }
    const sema::Type* intTy = scalarTy ? scalarTy : checker_.context().getI32();
    Instruction one;
    one.opcode = Opcode::IConst;
    one.result = nextValueId();
    one.intImm = 1;
    one.type   = intTy;
    emit(one);

    Instruction bin;
    bin.opcode = isInc ? Opcode::Add : Opcode::Sub;
    bin.result = nextValueId();
    bin.op1    = oldVal;
    bin.op2    = one.result;
    bin.type   = intTy;
    emit(bin);
    return bin.result;
}

ValueId IRBuilder::ensureArrayView(ValueId val, const sema::Type* semanticTy) {
    if (!semanticTy) return val;
    if (semanticTy->isReference()) semanticTy = semanticTy->elementType;
    if (!semanticTy || semanticTy->isArrayView()) return val;
    if (!semanticTy->isArray()) return val;

    const sema::Type* elemTy = semanticTy->elementType ? semanticTy->elementType : checker_.context().getI32();
    const Instruction* defInst = nullptr;
    const sema::Type* defTy = nullptr;
    if (currentFunction_) {
        for (const auto& p : currentFunction_->params) {
            if (p.valueId == val) {
                defTy = p.type;
                break;
            }
        }
        if (!defTy) {
            for (const auto& blk : currentFunction_->blocks) {
                for (const auto& inst : blk->instructions) {
                    if (inst.result == val) {
                        defInst = &inst;
                        defTy = inst.type;
                        break;
                    }
                }
                if (defInst) break;
            }
        }
    }

    if ((defTy && defTy->isArrayView()) ||
        (defInst && (defInst->opcode == Opcode::MakeView || defInst->opcode == Opcode::StringConst))) {
        return val;
    }

    int64_t len = semanticTy->arraySize > 0 ? semanticTy->arraySize : 0;
    ValueId basePtr = InvalidValue;
    if ((defTy && defTy->isReference()) ||
        (defInst && (defInst->opcode == Opcode::Alloca ||
                     defInst->opcode == Opcode::ArrayAlloc ||
                     defInst->opcode == Opcode::SoAArrayAlloc ||
                     defInst->opcode == Opcode::RegionAlloc ||
                     defInst->opcode == Opcode::GlobalPtr ||
                     defInst->opcode == Opcode::GetFieldPtr ||
                     defInst->opcode == Opcode::GetArrayElemPtr ||
                     defInst->opcode == Opcode::SlabGet))) {
        basePtr = val;
    } else {
        Instruction slot;
        slot.opcode = Opcode::Alloca;
        slot.result = nextValueId();
        slot.type   = semanticTy;
        emit(slot);

        Instruction st;
        st.opcode = Opcode::Store;
        st.op1    = slot.result;
        st.op2    = val;
        emit(st);
        basePtr = slot.result;
    }

    Instruction mv;
    mv.opcode = Opcode::MakeView;
    mv.result = nextValueId();
    mv.op1    = basePtr;
    mv.op2    = emitIntConstant(len, checker_.context().getI64());
    mv.type   = checker_.context().getArrayView(elemTy);
    emit(mv);
    return mv.result;
}

void IRBuilder::emitDestroyValue(ValueId ptr, const sema::Type* ty) {
    if (ptr == InvalidValue || !ty || !currentBlock_ || isCurrentBlockTerminated()) return;

    if (ty->isTask()) {
        Instruction loadTask;
        loadTask.opcode = Opcode::Load;
        loadTask.result = nextValueId();
        loadTask.op1    = ptr;
        loadTask.type   = ty;
        emit(loadTask);

        Instruction freeInst;
        freeInst.opcode = Opcode::AsyncTaskFree;
        freeInst.op1    = loadTask.result;
        emit(freeInst);
        return;
    }

    if (!ty->hasNonTrivialDestructor()) return;

    if (ty->isArray()) {
        if (!ty->elementType || ty->arraySize <= 0) return;
        for (int64_t k = ty->arraySize - 1; k >= 0; --k) {
            ValueId idxConst = emitIntConstant(k, checker_.context().getUsize());
            Instruction gep;
            gep.opcode = Opcode::GetArrayElemPtr;
            gep.result = nextValueId();
            gep.op1    = ptr;
            gep.op2    = idxConst;
            gep.type   = ty->elementType;
            emit(gep);

            emitDestroyValue(gep.result, ty->elementType);
        }
        return;
    }

    std::string dtorName = ty->destructorName();
    if (dtorName.empty()) return;
    ensureDestructor(ty);

    Instruction call;
    call.opcode   = Opcode::Call;
    call.type     = checker_.context().getVoid();
    call.result   = InvalidValue;
    call.strImm   = std::move(dtorName);
    call.callArgs = { ptr };
    emit(call);
}

void IRBuilder::pushScope() {
    scopeStack_.emplace_back();
    cleanupScopes_.emplace_back();
}

// Unwinds defer and RAII entries in LIFO order down to targetScopeDepth (0 on return).
// Entries with a runtime dropFlag emit a conditional drop and clear the flag to avoid double-free.
void IRBuilder::emitCleanupsUpTo(size_t targetScopeDepth) {
    if (!currentBlock_ || isCurrentBlockTerminated()) return;
    for (size_t i = cleanupScopes_.size(); i > targetScopeDepth; --i) {
        size_t count = cleanupScopes_[i - 1].size();
        for (size_t k = count; k > 0; --k) {
            CleanupItem item = cleanupScopes_[i - 1][k - 1];
            if (!currentBlock_ || isCurrentBlockTerminated()) return;

            if (item.dropFlag == InvalidValue && item.isMoved) {
                continue;
            }

            if (item.kind == CleanupKind::Defer) {
                if (item.deferStmt) {
                    lowerStmt(const_cast<ast::Stmt&>(*item.deferStmt));
                }
                continue;
            }
            if (item.kind == CleanupKind::RegionDestroy) {
                Instruction rd;
                rd.opcode = Opcode::RegionDestroy;
                rd.op1 = item.ptr;
                emit(rd);
            } else if (item.kind == CleanupKind::SlabDestroy) {
                Instruction sd;
                sd.opcode = Opcode::SlabDestroy;
                sd.op1 = item.ptr;
                if (item.type && item.type->elementType && item.type->elementType->hasNonTrivialDestructor()) {
                    sd.strImm = item.type->elementType->destructorName();
                    ensureDestructor(item.type->elementType);
                }
                emit(sd);
            } else if (item.kind == CleanupKind::TaskScopeEnd) {
                Instruction endInst;
                endInst.opcode = Opcode::TaskScopeEnd;
                endInst.op1 = item.ptr;
                emit(endInst);
            } else if ((item.kind == CleanupKind::TaskFree && item.type && item.type->isTask()) ||
                       (item.type && item.type->hasNonTrivialDestructor())) {
                if (item.dropFlag != InvalidValue && currentFunction_) {
                    Instruction loadFlag;
                    loadFlag.opcode = Opcode::Load;
                    loadFlag.result = nextValueId();
                    loadFlag.op1    = item.dropFlag;
                    loadFlag.type   = checker_.context().getBool();
                    emit(loadFlag);

                    auto dropBlock = currentFunction_->createBlock(nextLabel("drop_alive"));
                    auto skipBlock = currentFunction_->createBlock(nextLabel("drop_skip"));

                    Instruction br;
                    br.opcode = Opcode::Branch;
                    br.op1 = loadFlag.result;
                    br.label1 = dropBlock->label;
                    br.label2 = skipBlock->label;
                    emit(br);

                    setInsertBlock(dropBlock);
                    emitDestroyValue(item.ptr, item.type);

                    Instruction dfStore;
                    dfStore.opcode = Opcode::Store;
                    dfStore.op1    = item.dropFlag;
                    dfStore.op2    = emitBoolConstant(false);
                    emit(dfStore);

                    Instruction jmp;
                    jmp.opcode = Opcode::Jump;
                    jmp.label1 = skipBlock->label;
                    emit(jmp);

                    setInsertBlock(skipBlock);
                } else {
                    emitDestroyValue(item.ptr, item.type);
                }
            }
        }
    }
}

void IRBuilder::popScope() {
    if (!cleanupScopes_.empty()) {
        emitCleanupsUpTo(cleanupScopes_.size() - 1);
        cleanupScopes_.pop_back();
    }
    if (!scopeStack_.empty()) {
        scopeStack_.pop_back();
    }
}

void IRBuilder::setBinding(const std::string& name, Binding binding) {
    if (!scopeStack_.empty()) {
        scopeStack_.back()[name] = std::move(binding);
    }
}

const Binding* IRBuilder::lookupBinding(const std::string& name) const {
    for (auto it = scopeStack_.rbegin(); it != scopeStack_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            return &found->second;
        }
    }
    return nullptr;
}

Binding* IRBuilder::lookupBindingMut(const std::string& name) {
    for (auto it = scopeStack_.rbegin(); it != scopeStack_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            return &found->second;
        }
    }
    return nullptr;
}

ValueId IRBuilder::getVar(const std::string& name) {
    auto* b = lookupBinding(name);
    return b ? b->ptr : InvalidValue;
}

const sema::Type* IRBuilder::getVarType(const std::string& name) {
    auto* b = lookupBinding(name);
    return b ? b->type : nullptr;
}

ValueId IRBuilder::emitCastIfNeeded(ValueId val, const sema::Type* fromTy, const sema::Type* toTy) {
    if (!fromTy || !toTy || *fromTy == *toTy) {
        return val;
    }
    if (fromTy->isArray() && toTy->isArrayView() && *fromTy->elementType == *toTy->elementType) {
        return val;
    }
    if ((fromTy->isArrayView() || fromTy->isArray()) && toTy->isPointer()) {
        Instruction zeroConst;
        zeroConst.opcode = Opcode::IConst;
        zeroConst.result = nextValueId();
        zeroConst.intImm = 0;
        zeroConst.type   = checker_.context().getI64();
        emit(zeroConst);

        Instruction gep;
        gep.opcode = Opcode::GetArrayElemPtr;
        gep.result = nextValueId();
        gep.op1    = val;
        gep.op2    = zeroConst.result;
        gep.type   = (fromTy->elementType) ? fromTy->elementType : checker_.context().getU8();
        emit(gep);
        return gep.result;
    }
    if (fromTy->isRecord() && toTy->isRecord() && fromTy->inheritsFrom(toTy)) {
        Instruction srcAlloca;
        srcAlloca.opcode = Opcode::Alloca;
        srcAlloca.result = nextValueId();
        srcAlloca.type   = fromTy;
        emit(srcAlloca);

        Instruction srcStore;
        srcStore.opcode = Opcode::Store;
        srcStore.op1    = srcAlloca.result;
        srcStore.op2    = val;
        emit(srcStore);

        Instruction dstAlloca;
        dstAlloca.opcode = Opcode::Alloca;
        dstAlloca.result = nextValueId();
        dstAlloca.type   = toTy;
        emit(dstAlloca);

        for (size_t i = 0; i < toTy->structFields.size(); ++i) {
            const auto& f = toTy->structFields[i];
            if (f.name == "_vptr" && toTy->isPolymorphic) {
                Instruction gv;
                gv.opcode = Opcode::GetVTablePtr;
                gv.result = nextValueId();
                gv.strImm = toTy->structName;
                gv.type   = checker_.context().getReference(checker_.context().getI8());
                emit(gv);

                Instruction gfpDst;
                gfpDst.opcode = Opcode::GetFieldPtr;
                gfpDst.result = nextValueId();
                gfpDst.op1    = dstAlloca.result;
                gfpDst.intImm = static_cast<int64_t>(i);
                gfpDst.type   = gv.type;
                gfpDst.strImm = toTy->structName;
                emit(gfpDst);

                Instruction st;
                st.opcode = Opcode::Store;
                st.op1    = gfpDst.result;
                st.op2    = gv.result;
                emit(st);
                continue;
            }
            if (!f.type) continue;

            Instruction gfpSrc;
            gfpSrc.opcode = Opcode::GetFieldPtr;
            gfpSrc.result = nextValueId();
            gfpSrc.op1    = srcAlloca.result;
            gfpSrc.intImm = static_cast<int64_t>(i);
            gfpSrc.type   = f.type;
            gfpSrc.strImm = fromTy->structName;
            emit(gfpSrc);

            Instruction loadF;
            loadF.opcode = Opcode::Load;
            loadF.result = nextValueId();
            loadF.op1    = gfpSrc.result;
            loadF.type   = f.type;
            emit(loadF);

            Instruction gfpDst;
            gfpDst.opcode = Opcode::GetFieldPtr;
            gfpDst.result = nextValueId();
            gfpDst.op1    = dstAlloca.result;
            gfpDst.intImm = static_cast<int64_t>(i);
            gfpDst.type   = f.type;
            gfpDst.strImm = toTy->structName;
            emit(gfpDst);

            Instruction stF;
            stF.opcode = Opcode::Store;
            stF.op1    = gfpDst.result;
            stF.op2    = loadF.result;
            emit(stF);
        }

        Instruction loadBase;
        loadBase.opcode = Opcode::Load;
        loadBase.result = nextValueId();
        loadBase.op1    = dstAlloca.result;
        loadBase.type   = toTy;
        emit(loadBase);
        return loadBase.result;
    }
    Instruction castInst;
    castInst.opcode = Opcode::Cast;
    castInst.result = nextValueId();
    castInst.op1    = val;
    castInst.type   = toTy;
    emit(castInst);
    return castInst.result;
}

// Module building.

bool IRBuilder::evalFloatConstExpr(const Expr& expr, double& outVal) const {
    switch (expr.kind) {
        case ExprKind::FloatLiteral:
            outVal = static_cast<const FloatLiteralExpr&>(expr).value;
            return true;
        case ExprKind::IntLiteral:
            outVal = static_cast<double>(static_cast<const IntLiteralExpr&>(expr).value);
            return true;
        case ExprKind::Unary: {
            const auto& u = static_cast<const UnaryExpr&>(expr);
            if (!u.operand) return false;
            double inner = 0.0;
            if (!evalFloatConstExpr(*u.operand, inner)) return false;
            if (u.op == UnaryOp::Neg) { outVal = -inner; return true; }
            return false;
        }
        case ExprKind::Binary: {
            const auto& b = static_cast<const BinaryExpr&>(expr);
            if (!b.lhs || !b.rhs) return false;
            double l = 0.0, r = 0.0;
            if (!evalFloatConstExpr(*b.lhs, l) || !evalFloatConstExpr(*b.rhs, r)) return false;
            switch (b.op) {
                case BinaryOp::Add: outVal = l + r; return true;
                case BinaryOp::Sub: outVal = l - r; return true;
                case BinaryOp::Mul: outVal = l * r; return true;
                case BinaryOp::Div:
                    if (r == 0.0) return false;
                    outVal = l / r;
                    return true;
                default: return false;
            }
        }
        case ExprKind::Cast: {
            const auto& c = static_cast<const CastExpr&>(expr);
            return c.operand && evalFloatConstExpr(*c.operand, outVal);
        }
        case ExprKind::Identifier: {
            const auto& id = static_cast<const IdentifierExpr&>(expr);
            auto git = globals_.find(id.name);
            if (git != globals_.end() && git->second.isConst) {
                if (git->second.isFloatInit) {
                    outVal = git->second.floatInitialValue;
                    return true;
                }
                if (git->second.type && git->second.type->isInteger()) {
                    outVal = static_cast<double>(git->second.initialValue);
                    return true;
                }
            }
            auto res = checker_.evalIntConstExpr(expr);
            if (res.isConst && !res.overflow && !res.divByZero) {
                outVal = static_cast<double>(res.value);
                return true;
            }
            return false;
        }
        default: {
            auto res = checker_.evalIntConstExpr(expr);
            if (res.isConst && !res.overflow && !res.divByZero) {
                outVal = static_cast<double>(res.value);
                return true;
            }
            return false;
        }
    }
}

bool IRBuilder::evalStringConstExpr(const Expr& expr, std::string& outVal) const {
    if (expr.kind == ExprKind::StringLiteral) {
        outVal = static_cast<const StringLiteralExpr&>(expr).value;
        return true;
    }
    if (expr.kind == ExprKind::Identifier) {
        const auto& id = static_cast<const IdentifierExpr&>(expr);
        auto git = globals_.find(id.name);
        if (git != globals_.end() && git->second.isConst && git->second.hasStringInitializer) {
            outVal = git->second.stringInitialValue;
            return true;
        }
    }
    return false;
}

void IRBuilder::collectModuleGlobals(Program& prog, IRModule& mod) {
    auto initScalarGlobal = [&](IRGlobal& g, Expr* initExpr) {
        if (!initExpr) return;
        if (g.type && g.type->isFloat()) {
            double fVal = 0.0;
            if (evalFloatConstExpr(*initExpr, fVal)) {
                g.floatInitialValue = fVal;
                g.isFloatInit = true;
            }
            return;
        }
        std::string sVal;
        if (evalStringConstExpr(*initExpr, sVal)) {
            g.stringInitialValue = sVal;
            g.hasStringInitializer = true;
            registerStringLiteral(sVal);
            return;
        }
        if (initExpr->kind == ExprKind::BoolLiteral) {
            g.initialValue = static_cast<const BoolLiteralExpr&>(*initExpr).value ? 1 : 0;
            return;
        }
        auto res = checker_.evalIntConstExpr(*initExpr);
        if (res.isConst && !res.overflow && !res.divByZero) {
            g.initialValue = res.value;
        }
    };

    for (auto& decl : prog.decls) {
        if (decl->kind == DeclKind::Var) {
            auto& gv = static_cast<GlobalVarDecl&>(*decl);
            if (globals_.count(gv.name)) continue;
            auto sym = checker_.findSymbol(gv.name, gv.loc);
            const sema::Type* varTy = sym ? sym->type : (gv.type ? checker_.resolveType(*gv.type) : nullptr);
            int64_t arrSz = gv.evaluatedArraySize;
            if (arrSz < 0 && varTy && varTy->isArray()) arrSz = varTy->arraySize;

            IRGlobal g;
            g.name = gv.name;
            g.type = varTy;
            g.isArray = varTy ? varTy->isArray() : (gv.isArray && arrSz >= 0);
            g.arraySize = arrSz > 0 ? arrSz : 0;
            g.isConst = gv.isConst;
            g.isExtern = gv.isExtern;
            g.linkage = gv.linkage;
            if (gv.initializer) {
                if (g.isArray && gv.initializer->kind == ExprKind::ArrayInit) {
                    auto& aInit = static_cast<ArrayInitExpr&>(*gv.initializer);
                    const sema::Type* elemTy = (varTy && varTy->elementType) ? varTy->elementType : nullptr;
                    if (elemTy && elemTy->isFloat()) {
                        g.isFloatInit = true;
                        for (auto& elem : aInit.elements) {
                            double fVal = 0.0;
                            g.floatArrayInitializers.push_back(
                                (elem && evalFloatConstExpr(*elem, fVal)) ? fVal : 0.0);
                        }
                    } else {
                        for (auto& elem : aInit.elements) {
                            if (elem && elem->kind == ExprKind::BoolLiteral) {
                                g.arrayInitializers.push_back(
                                    static_cast<const BoolLiteralExpr&>(*elem).value ? 1 : 0);
                            } else {
                                auto res = checker_.evalIntConstExpr(*elem);
                                g.arrayInitializers.push_back(
                                    (res.isConst && !res.overflow && !res.divByZero) ? res.value : 0);
                            }
                        }
                    }
                } else if (g.isArray) {
                    std::string sVal;
                    if (evalStringConstExpr(*gv.initializer, sVal)) {
                        g.stringInitialValue = sVal;
                        g.hasStringInitializer = true;
                        int64_t fillLen = g.arraySize > 0 ? g.arraySize : static_cast<int64_t>(sVal.size());
                        g.arraySize = fillLen;
                        for (int64_t k = 0; k < fillLen; ++k) {
                            int64_t ch = (k < static_cast<int64_t>(sVal.size()))
                                             ? static_cast<int64_t>(static_cast<unsigned char>(sVal[static_cast<size_t>(k)]))
                                             : 0;
                            g.arrayInitializers.push_back(ch);
                        }
                    }
                } else {
                    initScalarGlobal(g, gv.initializer.get());
                }
            }
            mod.globals.push_back(g);
            globals_[gv.name] = g;
        } else if (decl->kind == DeclKind::Const) {
            auto& cd = static_cast<ConstDecl&>(*decl);
            if (globals_.count(cd.name)) continue;
            auto sym = checker_.findSymbol(cd.name, cd.loc);
            IRGlobal g;
            g.name = cd.name;
            g.type = sym ? sym->type : (cd.type ? checker_.resolveType(*cd.type) : nullptr);
            g.isConst = true;
            g.isArray = g.type && g.type->isArray();
            if (g.isArray && g.type) g.arraySize = g.type->arraySize > 0 ? g.type->arraySize : 0;
            initScalarGlobal(g, cd.value.get());
            mod.globals.push_back(g);
            globals_[cd.name] = g;
        }
    }
}

std::unique_ptr<IRModule> IRBuilder::buildModule(Program& prog, const std::string& moduleName) {
    auto mod = std::make_unique<IRModule>();
    mod->name = moduleName;
    currentModule_ = mod.get();
    stringLiteralIndex_.clear();
    emittedEnumDestructors_.clear();
    createdThunks_.clear();

    // Collect globals and types before lowering bodies so forward references resolve cleanly.
    globals_.clear();
    collectModuleGlobals(prog, *mod);

    for (auto& decl : prog.decls) {
        if (decl->kind == DeclKind::Struct) {
            auto& sd = static_cast<StructDecl&>(*decl);
            if (!sd.typeParams.empty()) continue; // Skip unmonomorphized template
            auto recTy = checker_.context().findRecord(sd.name);
            if (recTy) {
                mod->recordTypes.push_back(recTy);
            }
        }
    }
    mod->enumTypes = checker_.context().getEnumTypes();

    // Lower record constructors, destructors, and methods before free functions.
    for (auto& decl : prog.decls) {
        if (decl->kind == DeclKind::Struct) {
            auto& sd = static_cast<StructDecl&>(*decl);
            if (!sd.typeParams.empty()) continue; // Skip unmonomorphized template
            for (size_t i = 0; i < sd.constructors.size(); ++i) {
                lowerConstructor(sd, sd.constructors[i], i);
            }
            auto recTy = checker_.context().findRecord(sd.name);
            if (sd.destructor) {
                lowerDestructor(sd, sd.destructor.get());
            } else if (recTy && recTy->hasNonTrivialDestructor()) {
                lowerDestructor(sd, nullptr);
            }
            for (auto& m : sd.methods) {
                if (m.hasDeferredError) continue;
                lowerMethod(sd, m);
            }
        }
    }

    // Lower free functions.
    for (auto& decl : prog.decls) {
        if (decl->kind == DeclKind::Function) {
            auto& fn = static_cast<FunctionDecl&>(*decl);
            if (!fn.typeParams.empty()) continue; // Skip unmonomorphized template
            lowerFunction(fn);
        }
    }

    // Synthesize destructors for enums with non-trivial payloads.
    for (const auto* eTy : mod->enumTypes) {
        if (eTy && eTy->hasNonTrivialDestructor()) {
            lowerEnumDestructor(eTy);
        }
    }

    currentModule_ = nullptr;
    return mod;
}

std::unique_ptr<IRModule> IRBuilder::buildProgram(
    const std::vector<std::shared_ptr<driver::Module>>& modules,
    const std::string& programName) {
    auto mod = std::make_unique<IRModule>();
    mod->name = programName;
    currentModule_ = mod.get();
    stringLiteralIndex_.clear();
    emittedEnumDestructors_.clear();
    createdThunks_.clear();

    // Multi-module ordering: gather globals and types across all modules first so cross-module
    // references resolve while switching module scope per AST.
    globals_.clear();
    for (const auto& m : modules) {
        if (!m || !m->ast) continue;
        checker_.setCurrentModuleScope(checker_.getModuleScope(m->id.logicalName));
        collectModuleGlobals(*m->ast, *mod);
    }

    mod->recordTypes = checker_.context().getRecordTypes();
    mod->enumTypes = checker_.context().getEnumTypes();

    // Lower record special members and methods (deduplicated across modules via loweredStructs).
    std::unordered_set<std::string> loweredStructs;
    for (const auto& m : modules) {
        if (!m || !m->ast) continue;
        checker_.setCurrentModuleScope(checker_.getModuleScope(m->id.logicalName));
        for (auto& decl : m->ast->decls) {
            if (decl->kind == DeclKind::Struct) {
                auto& sd = static_cast<StructDecl&>(*decl);
                if (!sd.typeParams.empty()) continue; // Skip unmonomorphized template
                if (!loweredStructs.insert(sd.name).second) continue;
                for (size_t i = 0; i < sd.constructors.size(); ++i) {
                    lowerConstructor(sd, sd.constructors[i], i);
                }
                auto recTy = checker_.context().findRecord(sd.name);
                if (sd.destructor) {
                    lowerDestructor(sd, sd.destructor.get());
                } else if (recTy && recTy->hasNonTrivialDestructor()) {
                    lowerDestructor(sd, nullptr);
                }
                for (auto& meth : sd.methods) {
                    lowerMethod(sd, meth);
                }
            }
        }
    }

    // Lower free functions across all modules.
    for (const auto& m : modules) {
        if (!m || !m->ast) continue;
        checker_.setCurrentModuleScope(checker_.getModuleScope(m->id.logicalName));
        for (auto& decl : m->ast->decls) {
            if (decl->kind == DeclKind::Function) {
                auto& fn = static_cast<FunctionDecl&>(*decl);
                if (!fn.typeParams.empty()) continue; // Skip unmonomorphized template
                lowerFunction(fn);
            }
        }
    }

    // Synthesize destructors for enums with non-trivial payloads.
    for (const auto* eTy : mod->enumTypes) {
        if (eTy && eTy->hasNonTrivialDestructor()) {
            lowerEnumDestructor(eTy);
        }
    }

    currentModule_ = nullptr;
    return mod;
}

// OOP lowering: methods, constructors, and destructors.

void IRBuilder::lowerMethod(StructDecl& sd, MethodDecl& m) {
    if (!m.body) return; // Pure virtual or declaration only

    auto recTy = checker_.context().findRecord(sd.name);
    auto retTy = checker_.resolveType(*m.returnType);
    std::string fnName = sema::mangleMethodName(sd.name, m.name, m.params.size());
    auto thisTy = checker_.context().getReference(recTy, m.isConst);

    std::vector<const sema::Type*> paramTypes;
    for (auto& p : m.params) {
        auto elemTy = checker_.resolveType(*p.type);
        const sema::Type* pTy = p.isArray ? checker_.context().getArrayView(elemTy) : elemTy;
        paramTypes.push_back(pTy);
    }

    if (m.isAsync) {
        std::string workerName = "__tamarin_async_worker_" + fnName;
        auto voidTy = checker_.context().getVoid();
        auto workerFn = currentModule_->createFunction(workerName, voidTy);
        workerFn->isLinkOnceODR = true;

        std::vector<const sema::Type*> ctxFieldTypes;
        ctxFieldTypes.push_back(thisTy);
        for (const auto* pTy : paramTypes) {
            ctxFieldTypes.push_back(pTy);
        }
        const sema::Type* ctxTupleTy = checker_.context().getTuple(ctxFieldTypes);

        ValueId ctxVal = nextValueId();
        ValueId resVal = nextValueId();
        const sema::Type* ctxPtrTy = checker_.context().getReference(ctxTupleTy, false);
        const sema::Type* resPtrTy = retTy->isVoid()
            ? checker_.context().getReference(checker_.context().getI8(), false)
            : checker_.context().getReference(retTy, false);
        workerFn->params.push_back(IRParam{"__ctx", ctxPtrTy, ctxVal});
        workerFn->params.push_back(IRParam{"__result", resPtrTy, resVal});

        // Async lowering splits the method into a worker(__ctx, __result) and a dispatcher
        // that packs this+args into __ctx and returns AsyncTaskCreate.
        {
            OutlinedFunctionScope workerScope(*this);
            currentFunction_ = workerFn;
            currentRecord_ = recTy;
            isCurrentMethodConst_ = m.isConst;
            pushScope();

            auto workerEntry = workerFn->createBlock("entry");
            setInsertBlock(workerEntry);

            // Unpack 'this' (field 0 of __ctx)
            Instruction thisGfp;
            thisGfp.opcode = Opcode::GetFieldPtr;
            thisGfp.result = nextValueId();
            thisGfp.op1    = ctxVal;
            thisGfp.intImm = 0;
            thisGfp.type   = thisTy;
            emit(thisGfp);

            Instruction thisLoad;
            thisLoad.opcode = Opcode::Load;
            thisLoad.result = nextValueId();
            thisLoad.op1    = thisGfp.result;
            thisLoad.type   = thisTy;
            emit(thisLoad);
            currentThisValue_ = thisLoad.result;

            // Unpack parameters (fields 1..N of __ctx)
            for (size_t i = 0; i < m.params.size(); ++i) {
                auto& p = m.params[i];
                const sema::Type* pTy = paramTypes[i];

                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1    = ctxVal;
                gfp.intImm = static_cast<int64_t>(i + 1);
                gfp.type   = pTy;
                emit(gfp);

                Instruction loadInst;
                loadInst.opcode = Opcode::Load;
                loadInst.result = nextValueId();
                loadInst.op1    = gfp.result;
                loadInst.type   = pTy;
                emit(loadInst);

                Instruction allocaInst;
                allocaInst.opcode = Opcode::Alloca;
                allocaInst.result = nextValueId();
                allocaInst.type   = pTy;
                emit(allocaInst);

                Instruction storeInst;
                storeInst.opcode = Opcode::Store;
                storeInst.op1    = allocaInst.result;
                storeInst.op2    = loadInst.result;
                emit(storeInst);

                Binding b;
                b.ptr = allocaInst.result;
                b.type = pTy;
                b.isConst = p.isConst;
                b.isParameter = true;
                if (p.isArray) {
                    Instruction getLenInst;
                    getLenInst.opcode = Opcode::GetLen;
                    getLenInst.result = nextValueId();
                    getLenInst.op1    = loadInst.result;
                    getLenInst.type   = checker_.context().getUsize();
                    emit(getLenInst);
                    b.arrayLenValueId = getLenInst.result;
                }
                registerParamCleanup(p.name, b);
                setBinding(p.name, std::move(b));
            }

            isCurrentFunctionAsync_ = true;
            currentAsyncResultPtr_ = resVal;
            currentAsyncUnderlyingRetTy_ = retTy;

            lowerBlock(*m.body);

            if (currentBlock_ && !isCurrentBlockTerminated()) {
                emitCleanupsUpTo(0);
                Instruction retInst;
                retInst.opcode = Opcode::Return;
                retInst.op1    = InvalidValue;
                emit(retInst);
            }
            popScope();
        }

        // Dispatcher method returning Task<retTy>
        auto taskRetTy = checker_.context().getTask(retTy);
        auto irFn = currentModule_->createFunction(fnName, taskRetTy);
        irFn->isLinkOnceODR = (fnName.find("__") != std::string::npos);

        OutlinedFunctionScope dispScope(*this);
        currentFunction_ = irFn;
        pushScope();
        auto dispEntry = irFn->createBlock("entry");
        setInsertBlock(dispEntry);

        ValueId thisParamVal = nextValueId();
        irFn->params.push_back(IRParam{
            .name = "this",
            .type = thisTy,
            .valueId = thisParamVal,
        });

        std::vector<ValueId> dispParamVals;
        dispParamVals.push_back(thisParamVal);
        for (size_t i = 0; i < m.params.size(); ++i) {
            auto& p = m.params[i];
            const sema::Type* pTy = paramTypes[i];
            ValueId pVal = nextValueId();
            irFn->params.push_back(IRParam{
                .name = p.name,
                .type = pTy,
                .valueId = pVal,
            });
            dispParamVals.push_back(pVal);
        }

        int64_t ctxSize = static_cast<int64_t>(ctxTupleTy->size());
        Instruction ctxAlloca;
        ctxAlloca.opcode = Opcode::Alloca;
        ctxAlloca.result = nextValueId();
        ctxAlloca.type   = ctxTupleTy;
        emit(ctxAlloca);

        for (size_t i = 0; i < dispParamVals.size(); ++i) {
            Instruction gfp;
            gfp.opcode = Opcode::GetFieldPtr;
            gfp.result = nextValueId();
            gfp.op1    = ctxAlloca.result;
            gfp.intImm = static_cast<int64_t>(i);
            gfp.type   = ctxFieldTypes[i];
            emit(gfp);

            Instruction st;
            st.opcode = Opcode::Store;
            st.op1    = gfp.result;
            st.op2    = dispParamVals[i];
            emit(st);
        }

        int64_t resSize = retTy->isVoid() ? 0 : static_cast<int64_t>(retTy->size());
        ValueId ctxSzConst = emitIntConstant(ctxSize, checker_.context().getI64());
        ValueId resSzConst = emitIntConstant(resSize, checker_.context().getI64());

        Instruction createInst;
        createInst.opcode = Opcode::AsyncTaskCreate;
        createInst.result = nextValueId();
        createInst.op1    = ctxAlloca.result;
        createInst.op2    = ctxSzConst;
        createInst.op3    = resSzConst;
        createInst.strImm = workerName;
        createInst.type   = taskRetTy;
        emit(createInst);

        Instruction retInst;
        retInst.opcode = Opcode::Return;
        retInst.op1    = createInst.result;
        emit(retInst);

        popScope();
        return;
    }

    auto irFn = currentModule_->createFunction(fnName, retTy);
    irFn->isLinkOnceODR = (fnName.find("__") != std::string::npos);
    currentFunction_ = irFn;
    currentRecord_ = recTy;
    isCurrentMethodConst_ = m.isConst;

    pushScope();

    auto entryBlock = irFn->createBlock("entry");
    setInsertBlock(entryBlock);

    // Param 0 is 'this'
    thisTy = checker_.context().getReference(recTy, m.isConst);
    ValueId thisParamVal = nextValueId();
    irFn->params.push_back(IRParam{
        .name = "this",
        .type = thisTy,
        .valueId = thisParamVal,
    });

    Instruction thisAlloca;
    thisAlloca.opcode = Opcode::Alloca;
    thisAlloca.result = nextValueId();
    thisAlloca.type = thisTy;
    emit(thisAlloca);

    Instruction thisStore;
    thisStore.opcode = Opcode::Store;
    thisStore.op1 = thisAlloca.result;
    thisStore.op2 = thisParamVal;
    emit(thisStore);

    currentThisValue_ = thisParamVal;

    // Remaining parameters
    for (auto& p : m.params) {
        auto elemTy = checker_.resolveType(*p.type);
        const sema::Type* paramTy = elemTy;
        if (p.isArray) {
            paramTy = checker_.context().getArrayView(elemTy);
        }

        ValueId pVal = nextValueId();
        irFn->params.push_back(IRParam{
            .name = p.name,
            .type = paramTy,
            .valueId = pVal,
        });

        Instruction allocaInst;
        allocaInst.opcode = Opcode::Alloca;
        allocaInst.result = nextValueId();
        allocaInst.type = paramTy;
        emit(allocaInst);

        Instruction storeInst;
        storeInst.opcode = Opcode::Store;
        storeInst.op1 = allocaInst.result;
        storeInst.op2 = pVal;
        emit(storeInst);

        Binding b;
        b.ptr = allocaInst.result;
        b.type = paramTy;
        b.isConst = p.isConst;
        b.isParameter = true;

        if (p.isArray) {
            Instruction getLenInst;
            getLenInst.opcode = Opcode::GetLen;
            getLenInst.result = nextValueId();
            getLenInst.op1 = pVal;
            getLenInst.type = checker_.context().getUsize();
            emit(getLenInst);
            b.arrayLenValueId = getLenInst.result;
        }

        registerParamCleanup(p.name, b);
        setBinding(p.name, std::move(b));
    }

    if (m.body) {
        lowerBlock(*m.body);
    }

    if (currentBlock_ && !isCurrentBlockTerminated()) {
        if (retTy->isVoid()) {
            emitCleanupsUpTo(0);
            Instruction retInst;
            retInst.opcode = Opcode::Return;
            retInst.op1 = InvalidValue;
            emit(retInst);
        }
    }

    popScope();
    currentThisValue_ = InvalidValue;
    currentRecord_ = nullptr;
    isCurrentMethodConst_ = false;
    currentFunction_ = nullptr;
}

bool IRBuilder::needsDefaultConstruction(const sema::Type* type) const {
    if (!type) return false;
    if (type->isRecord()) {
        if (type->isPolymorphic) return true;
        for (const auto& c : type->constructors) {
            if (c.paramTypes.empty()) return true;
        }
        if (type->baseClass && needsDefaultConstruction(type->baseClass)) return true;
        for (const auto& f : type->structFields) {
            if (f.name == "_vptr") continue;
            if (!f.type || f.type->isReference()) continue;
            if (needsDefaultConstruction(f.type)) return true;
        }
    } else if (type->isArray()) {
        return needsDefaultConstruction(type->elementType);
    }
    return false;
}

void IRBuilder::constructDefaultObject(ValueId objPtr, const sema::Type* type) {
    if (!type || !currentBlock_ || isCurrentBlockTerminated()) return;
    if (type->isRecord()) {
        // If the record has a user-defined default constructor, call it.
        bool calledUserCtor = false;
        for (const auto& c : type->constructors) {
            if (c.paramTypes.empty()) {
                std::string ctorName = type->constructors.size() == 1
                    ? (type->structName + "_" + type->structName)
                    : (type->structName + "_" + type->structName + "_0");
                Instruction callCtor;
                callCtor.opcode = Opcode::Call;
                callCtor.type   = checker_.context().getVoid();
                callCtor.strImm = ctorName;
                callCtor.callArgs = { objPtr };
                emit(callCtor);
                calledUserCtor = true;
                break;
            }
        }
        if (!calledUserCtor) {
            // Implicit aggregate construction order: base class, _vptr, then member subobjects.
            if (type->baseClass && needsDefaultConstruction(type->baseClass)) {
                constructDefaultObject(objPtr, type->baseClass);
            }
            if (type->isPolymorphic) {
                Instruction gv;
                gv.opcode = Opcode::GetVTablePtr;
                gv.result = nextValueId();
                gv.strImm = type->structName;
                gv.type   = checker_.context().getReference(checker_.context().getI8());
                emit(gv);

                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1    = objPtr;
                gfp.intImm = 0;
                gfp.type   = gv.type;
                gfp.strImm = type->structName;
                emit(gfp);

                Instruction st;
                st.opcode = Opcode::Store;
                st.op1    = gfp.result;
                st.op2    = gv.result;
                emit(st);
            }
            // Member subobjects in declaration order.
            size_t baseFieldCount = type->baseClass ? type->baseClass->structFields.size() : 0;
            for (size_t i = baseFieldCount; i < type->structFields.size(); ++i) {
                const auto& f = type->structFields[i];
                if (f.name == "_vptr") continue;
                if (!f.type || f.type->isReference()) continue;
                if (needsDefaultConstruction(f.type)) {
                    Instruction gfp;
                    gfp.opcode = Opcode::GetFieldPtr;
                    gfp.result = nextValueId();
                    gfp.op1    = objPtr;
                    gfp.intImm = static_cast<int64_t>(i);
                    gfp.type   = checker_.context().getReference(f.type);
                    gfp.strImm = type->structName;
                    emit(gfp);

                    constructDefaultObject(gfp.result, f.type);
                }
            }
        }
    } else if (type->isArray()) {
        constructArrayElements(objPtr, type->elementType, 0, type->arraySize);
    }
}

void IRBuilder::constructArrayElements(ValueId arrayBasePtr, const sema::Type* elemTy, int64_t startIndex, int64_t count) {
    if (!elemTy || count <= 0 || !currentBlock_ || isCurrentBlockTerminated()) return;
    for (int64_t i = startIndex; i < startIndex + count; ++i) {
        Instruction idxConst;
        idxConst.opcode = Opcode::IConst;
        idxConst.result = nextValueId();
        idxConst.type   = checker_.context().getUsize();
        idxConst.intImm = i;
        emit(idxConst);

        Instruction gep;
        gep.opcode = Opcode::GetArrayElemPtr;
        gep.result = nextValueId();
        gep.op1    = arrayBasePtr;
        gep.op2    = idxConst.result;
        gep.type   = elemTy;
        emit(gep);

        constructDefaultObject(gep.result, elemTy);
    }
}

void IRBuilder::lowerConstructor(StructDecl& sd, ConstructorDecl& c, size_t ctorIdx) {
    (void)ctorIdx;
    if (!c.body) return;

    auto recTy = checker_.context().findRecord(sd.name);
    auto voidTy = checker_.context().getVoid();
    std::string fnName = sd.constructors.size() == 1
        ? (sd.name + "_" + sd.name)
        : (sd.name + "_" + sd.name + "_" + std::to_string(c.params.size()));

    auto irFn = currentModule_->createFunction(fnName, voidTy);
    irFn->isLinkOnceODR = (fnName.find("__") != std::string::npos);
    currentFunction_ = irFn;
    currentRecord_ = recTy;
    isCurrentMethodConst_ = false;

    pushScope();

    auto entryBlock = irFn->createBlock("entry");
    setInsertBlock(entryBlock);

    // Param 0 is 'this'
    auto thisTy = checker_.context().getReference(recTy, false);
    ValueId thisParamVal = nextValueId();
    irFn->params.push_back(IRParam{
        .name = "this",
        .type = thisTy,
        .valueId = thisParamVal,
    });

    Instruction thisAlloca;
    thisAlloca.opcode = Opcode::Alloca;
    thisAlloca.result = nextValueId();
    thisAlloca.type = thisTy;
    emit(thisAlloca);

    Instruction thisStore;
    thisStore.opcode = Opcode::Store;
    thisStore.op1 = thisAlloca.result;
    thisStore.op2 = thisParamVal;
    emit(thisStore);

    currentThisValue_ = thisParamVal;

    // Remaining parameters
    for (auto& p : c.params) {
        auto elemTy = checker_.resolveType(*p.type);
        const sema::Type* paramTy = elemTy;
        if (p.isArray) {
            paramTy = checker_.context().getArrayView(elemTy);
        }

        ValueId pVal = nextValueId();
        irFn->params.push_back(IRParam{
            .name = p.name,
            .type = paramTy,
            .valueId = pVal,
        });

        Instruction allocaInst;
        allocaInst.opcode = Opcode::Alloca;
        allocaInst.result = nextValueId();
        allocaInst.type = paramTy;
        emit(allocaInst);

        Instruction storeInst;
        storeInst.opcode = Opcode::Store;
        storeInst.op1 = allocaInst.result;
        storeInst.op2 = pVal;
        emit(storeInst);

        Binding b;
        b.ptr = allocaInst.result;
        b.type = paramTy;
        b.isConst = p.isConst;
        b.isParameter = true;
        if (p.isArray) {
            Instruction getLenInst;
            getLenInst.opcode = Opcode::GetLen;
            getLenInst.result = nextValueId();
            getLenInst.op1 = pVal;
            getLenInst.type = checker_.context().getUsize();
            emit(getLenInst);
            b.arrayLenValueId = getLenInst.result;
        }
        registerParamCleanup(p.name, b);
        setBinding(p.name, std::move(b));
    }

    // Construction order: base class (0-arg ctor or implicit), _vptr, member subobjects, then body.
    if (recTy && recTy->baseClass) {
        bool calledBaseCtor = false;
        for (const auto& bc : recTy->baseClass->constructors) {
            if (bc.paramTypes.empty()) {
                std::string baseCtor = recTy->baseClass->constructors.size() == 1
                    ? (recTy->baseClass->structName + "_" + recTy->baseClass->structName)
                    : (recTy->baseClass->structName + "_" + recTy->baseClass->structName + "_0");
                Instruction callBase;
                callBase.opcode = Opcode::Call;
                callBase.strImm = baseCtor;
                callBase.callArgs = { thisParamVal };
                emit(callBase);
                calledBaseCtor = true;
                break;
            }
        }
        if (!calledBaseCtor && needsDefaultConstruction(recTy->baseClass)) {
            constructDefaultObject(thisParamVal, recTy->baseClass);
        }
    }

    // Initialize _vptr to this class's vtable if polymorphic.
    if (recTy && recTy->isPolymorphic) {
        Instruction gv;
        gv.opcode = Opcode::GetVTablePtr;
        gv.result = nextValueId();
        gv.strImm = sd.name;
        gv.type = checker_.context().getReference(checker_.context().getI8());
        emit(gv);

        Instruction gfp;
        gfp.opcode = Opcode::GetFieldPtr;
        gfp.result = nextValueId();
        gfp.op1 = thisParamVal;
        gfp.intImm = 0; // field 0 is _vptr
        gfp.type = gv.type;
        gfp.strImm = sd.name;
        emit(gfp);

        Instruction st;
        st.opcode = Opcode::Store;
        st.op1 = gfp.result;
        st.op2 = gv.result;
        emit(st);
    }

    // Construct non-trivial member subobjects in declaration order.
    if (recTy) {
        size_t baseFieldCount = recTy->baseClass ? recTy->baseClass->structFields.size() : 0;
        for (size_t i = baseFieldCount; i < recTy->structFields.size(); ++i) {
            const auto& f = recTy->structFields[i];
            if (f.name == "_vptr") continue;
            if (!f.type || f.type->isReference()) continue;
            if (needsDefaultConstruction(f.type)) {
                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1    = thisParamVal;
                gfp.intImm = static_cast<int64_t>(i);
                gfp.type   = checker_.context().getReference(f.type);
                gfp.strImm = recTy->structName;
                emit(gfp);

                constructDefaultObject(gfp.result, f.type);
            }
        }
    }

    // Lower user constructor body.
    if (c.body) {
        lowerBlock(*c.body);
    }

    if (currentBlock_ && !isCurrentBlockTerminated()) {
        emitCleanupsUpTo(0);
        Instruction retInst;
        retInst.opcode = Opcode::Return;
        retInst.op1 = InvalidValue;
        emit(retInst);
    }

    popScope();
    currentThisValue_ = InvalidValue;
    currentRecord_ = nullptr;
    currentFunction_ = nullptr;
}

void IRBuilder::lowerDestructor(StructDecl& sd, DestructorDecl* d) {
    auto recTy = checker_.context().findRecord(sd.name);
    auto voidTy = checker_.context().getVoid();
    std::string fnName = recTy ? recTy->destructorName() : (sd.name + "_destructor");

    auto irFn = currentModule_->createFunction(fnName, voidTy);
    irFn->isLinkOnceODR = (fnName.find("__") != std::string::npos);
    currentFunction_ = irFn;
    currentRecord_ = recTy;
    isCurrentMethodConst_ = false;

    pushScope();

    auto entryBlock = irFn->createBlock("entry");
    setInsertBlock(entryBlock);

    // Param 0 is 'this'
    auto thisTy = checker_.context().getReference(recTy, false);
    ValueId thisParamVal = nextValueId();
    irFn->params.push_back(IRParam{
        .name = "this",
        .type = thisTy,
        .valueId = thisParamVal,
    });

    Instruction thisAlloca;
    thisAlloca.opcode = Opcode::Alloca;
    thisAlloca.result = nextValueId();
    thisAlloca.type = thisTy;
    emit(thisAlloca);

    Instruction thisStore;
    thisStore.opcode = Opcode::Store;
    thisStore.op1 = thisAlloca.result;
    thisStore.op2 = thisParamVal;
    emit(thisStore);

    currentThisValue_ = thisParamVal;

    // Reverse destruction order: user body, non-trivial members (reverse declaration), then base.
    if (d && d->body) {
        lowerBlock(*d->body);
    }

    if (recTy) {
        size_t baseFieldCount = recTy->baseClass ? recTy->baseClass->structFields.size() : 0;
        for (size_t i = recTy->structFields.size(); i > baseFieldCount; --i) {
            size_t idx = i - 1;
            const auto& f = recTy->structFields[idx];
            if (f.name == "_vptr") continue;
            if (f.type && !f.type->isReference() && f.type->hasNonTrivialDestructor()) {
                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1 = thisParamVal;
                gfp.intImm = static_cast<int64_t>(idx);
                gfp.type = checker_.context().getReference(f.type);
                gfp.strImm = recTy->structName;
                emit(gfp);

                emitDestroyValue(gfp.result, f.type);
            }
        }
    }

    // Call base destructor last if non-trivial.
    if (recTy && recTy->baseClass && recTy->baseClass->hasNonTrivialDestructor()) {
        ensureDestructor(recTy->baseClass);
        Instruction callBase;
        callBase.opcode = Opcode::Call;
        callBase.type   = voidTy;
        callBase.result = InvalidValue;
        callBase.strImm = recTy->baseClass->destructorName();
        callBase.callArgs = { thisParamVal };
        emit(callBase);
    }

    if (currentBlock_ && !isCurrentBlockTerminated()) {
        Instruction retInst;
        retInst.opcode = Opcode::Return;
        retInst.op1 = InvalidValue;
        emit(retInst);
    }

    popScope();
    currentThisValue_ = InvalidValue;
    currentRecord_ = nullptr;
    currentFunction_ = nullptr;
}

void IRBuilder::ensureDestructor(const sema::Type* ty) {
    if (!ty || !ty->hasNonTrivialDestructor()) return;
    if (ty->isEnum()) {
        lowerEnumDestructor(ty);
    }
}

void IRBuilder::lowerEnumDestructor(const sema::Type* eTy) {
    if (!eTy || !eTy->isEnum() || !eTy->hasNonTrivialDestructor() || !currentModule_) return;
    std::string fnName = eTy->destructorName();
    if (emittedEnumDestructors_.count(fnName)) return;
    emittedEnumDestructors_.insert(fnName);

    auto voidTy = checker_.context().getVoid();
    auto irFn = currentModule_->createFunction(fnName, voidTy);
    irFn->isLinkOnceODR = true;

    OutlinedFunctionScope outlined(*this);
    currentFunction_ = irFn;

    pushScope();

    auto entryBlock = irFn->createBlock("entry");
    auto exitBlock = irFn->createBlock("exit");
    setInsertBlock(entryBlock);

    auto thisTy = checker_.context().getReference(eTy, false);
    ValueId thisParamVal = nextValueId();
    irFn->params.push_back(IRParam{
        .name = "this",
        .type = thisTy,
        .valueId = thisParamVal,
    });

    Instruction thisAlloca;
    thisAlloca.opcode = Opcode::Alloca;
    thisAlloca.result = nextValueId();
    thisAlloca.type = thisTy;
    emit(thisAlloca);

    Instruction thisStore;
    thisStore.opcode = Opcode::Store;
    thisStore.op1 = thisAlloca.result;
    thisStore.op2 = thisParamVal;
    emit(thisStore);

    currentThisValue_ = thisParamVal;

    // Enum layout: leading discriminant tag (TagGet) followed by variant payloads starting at
    // aligned byte offset 0 (passed via VariantPayloadPtr.intImm2).
    Instruction tagInst;
    tagInst.opcode = Opcode::TagGet;
    tagInst.result = nextValueId();
    tagInst.op1    = thisParamVal;
    tagInst.type   = checker_.context().getI32();
    emit(tagInst);
    ValueId tagVal = tagInst.result;

    std::vector<std::pair<int64_t, std::string>> switchCases;
    std::vector<std::pair<BasicBlock*, size_t>> variantBlocks;

    for (size_t i = 0; i < eTy->enumVariants.size(); ++i) {
        const auto& v = eTy->enumVariants[i];
        bool hasNonTrivialPayload = false;
        for (const auto* pTy : v.payloadTypes) {
            if (pTy && pTy->hasNonTrivialDestructor()) {
                hasNonTrivialPayload = true;
                break;
            }
        }
        if (hasNonTrivialPayload) {
            auto vb = irFn->createBlock("case_variant_" + std::to_string(i));
            switchCases.push_back({ static_cast<int64_t>(i), vb->label });
            variantBlocks.push_back({ vb, i });
        }
    }

    if (switchCases.empty()) {
        Instruction ret;
        ret.opcode = Opcode::Return;
        ret.op1 = InvalidValue;
        emit(ret);

        popScope();
        return;
    }

    Instruction sw;
    sw.opcode = Opcode::Switch;
    sw.op1 = tagVal;
    sw.label1 = exitBlock->label;
    sw.switchCases = std::move(switchCases);
    emit(sw);

    for (const auto& [vb, varIdx] : variantBlocks) {
        setInsertBlock(vb);
        const auto& v = eTy->enumVariants[varIdx];
        int64_t currentOffset = 0;
        for (size_t k = 0; k < v.payloadTypes.size(); ++k) {
            const auto* pTy = v.payloadTypes[k];
            if (!pTy) continue;
            size_t a = pTy->alignment();
            if (a == 0) a = 1;
            currentOffset = (currentOffset + a - 1) & ~(a - 1);

            if (pTy->hasNonTrivialDestructor()) {
                ensureDestructor(pTy);

                Instruction gfp;
                gfp.opcode = Opcode::VariantPayloadPtr;
                gfp.result = nextValueId();
                gfp.op1    = thisParamVal;
                gfp.intImm = static_cast<int64_t>(k);
                gfp.intImm2 = currentOffset;
                gfp.type   = eTy;
                emit(gfp);

                emitDestroyValue(gfp.result, pTy);
            }

            currentOffset += pTy->size();
        }

        Instruction jmp;
        jmp.opcode = Opcode::Jump;
        jmp.label1 = exitBlock->label;
        emit(jmp);
    }

    setInsertBlock(exitBlock);
    Instruction ret;
    ret.opcode = Opcode::Return;
    ret.op1 = InvalidValue;
    emit(ret);

    popScope();
}

void IRBuilder::markVariableMoved(const std::string& name) {
    if (name.empty()) return;
    const Binding* b = lookupBinding(name);
    if (!b) return;

    if (b->dropFlag != InvalidValue) {
        if (currentBlock_ && !isCurrentBlockTerminated()) {
            Instruction dfStore;
            dfStore.opcode = Opcode::Store;
            dfStore.op1    = b->dropFlag;
            dfStore.op2    = emitBoolConstant(false);
            emit(dfStore);
        }
        return;
    }

    for (auto& scope : cleanupScopes_) {
        for (auto& item : scope) {
            if (item.ptr == b->ptr) {
                item.isMoved = true;
            }
        }
    }
}

void IRBuilder::markVariableReassigned(const std::string& name, ValueId ptr, const sema::Type* ty) {
    if (!ty || (!ty->hasNonTrivialDestructor() && !ty->isTask()) || !currentBlock_ || isCurrentBlockTerminated()) {
        return;
    }
    ensureDestructor(ty);
    const Binding* b = lookupBinding(name);
    ValueId dfPtr = (b && b->ptr == ptr) ? b->dropFlag : InvalidValue;
    if (dfPtr != InvalidValue) {
        Instruction loadFlag;
        loadFlag.opcode = Opcode::Load;
        loadFlag.result = nextValueId();
        loadFlag.op1    = dfPtr;
        loadFlag.type   = checker_.context().getBool();
        emit(loadFlag);

        auto dropBlock = currentFunction_->createBlock(nextLabel("reassign_drop"));
        auto skipBlock = currentFunction_->createBlock(nextLabel("reassign_skip"));

        Instruction br;
        br.opcode = Opcode::Branch;
        br.op1 = loadFlag.result;
        br.label1 = dropBlock->label;
        br.label2 = skipBlock->label;
        emit(br);

        setInsertBlock(dropBlock);
        emitDestroyValue(ptr, ty);

        Instruction jmp;
        jmp.opcode = Opcode::Jump;
        jmp.label1 = skipBlock->label;
        emit(jmp);

        setInsertBlock(skipBlock);

        Instruction dfStore;
        dfStore.opcode = Opcode::Store;
        dfStore.op1    = dfPtr;
        dfStore.op2    = emitBoolConstant(true);
        emit(dfStore);
        return;
    }

    emitDestroyValue(ptr, ty);
    if (b && b->ptr == ptr) {
        for (auto& scope : cleanupScopes_) {
            for (auto& item : scope) {
                if (item.ptr == ptr) {
                    item.isMoved = false;
                }
            }
        }
    }
}

// Function lowering.

void IRBuilder::lowerFunction(FunctionDecl& fn) {
    auto retTy = checker_.resolveType(*fn.returnType);
    auto irFn = currentModule_->createFunction(fn.name, retTy);
    irFn->isNoInline = fn.isNoInline;
    irFn->isAlwaysInline = fn.isAlwaysInline;
    irFn->isPublic = fn.isPublic;
    irFn->isLinkOnceODR = (fn.name.find("__") != std::string::npos);
    irFn->isExtern = fn.isExtern;
    irFn->linkage = fn.linkage;
    irFn->isExported = fn.isExported;
    irFn->isVariadic = fn.isVariadic;
    irFn->isStatic = fn.isStatic;
    irFn->line = fn.loc.line;
    irFn->column = fn.loc.column;
    uint32_t prevLine = currentLine_;
    uint32_t prevCol = currentColumn_;
    currentLine_ = fn.loc.line;
    currentColumn_ = fn.loc.column;
    struct FnLocRestore {
        uint32_t& curL;
        uint32_t& curC;
        uint32_t oldL;
        uint32_t oldC;
        ~FnLocRestore() { curL = oldL; curC = oldC; }
    } locGuard{currentLine_, currentColumn_, prevLine, prevCol};

    if (!fn.body) {
        for (auto& p : fn.params) {
            auto elemTy = checker_.resolveType(*p.type);
            const sema::Type* paramTy = elemTy;
            if (p.isArray) {
                paramTy = checker_.context().getArrayView(elemTy);
            }
            irFn->params.push_back(IRParam{
                .name    = p.name,
                .type    = paramTy,
                .valueId = InvalidValue,
            });
        }
        return;
    }

    if (fn.isAsync) {
        // Outline worker function: void __tamarin_async_worker_<name>(ptr %ctx, ptr %result)
        std::string workerName = "__tamarin_async_worker_" + fn.name;
        auto voidTy = checker_.context().getVoid();
        auto workerFn = currentModule_->createFunction(workerName, voidTy);
        workerFn->isLinkOnceODR = true;

        std::vector<const sema::Type*> paramTypes;
        for (auto& p : fn.params) {
            auto elemTy = checker_.resolveType(*p.type);
            const sema::Type* pTy = elemTy;
            if (p.isArray) pTy = checker_.context().getArrayView(elemTy);
            paramTypes.push_back(pTy);
        }
        const sema::Type* ctxTupleTy = checker_.context().getTuple(paramTypes);

        ValueId ctxVal = nextValueId();
        ValueId resVal = nextValueId();
        const sema::Type* ctxPtrTy = checker_.context().getReference(ctxTupleTy, false);
        const sema::Type* resPtrTy = retTy->isVoid()
            ? checker_.context().getReference(checker_.context().getI8(), false)
            : checker_.context().getReference(retTy, false);
        workerFn->params.push_back(IRParam{"__ctx", ctxPtrTy, ctxVal});
        workerFn->params.push_back(IRParam{"__result", resPtrTy, resVal});

        // Async lowering splits fn into a worker(__ctx, __result) and a dispatcher returning Task<T>.
        {
            OutlinedFunctionScope workerScope(*this);
            currentFunction_ = workerFn;
            pushScope();
            auto workerEntry = workerFn->createBlock("entry");
            setInsertBlock(workerEntry);

            // Unpack parameters from ctx tuple
            for (size_t i = 0; i < fn.params.size(); ++i) {
                auto& p = fn.params[i];
                const sema::Type* pTy = paramTypes[i];

                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1 = ctxVal;
                gfp.intImm = static_cast<int64_t>(i);
                gfp.type = pTy;
                emit(gfp);

                Instruction loadInst;
                loadInst.opcode = Opcode::Load;
                loadInst.result = nextValueId();
                loadInst.op1 = gfp.result;
                loadInst.type = pTy;
                emit(loadInst);

                Instruction allocaInst;
                allocaInst.opcode = Opcode::Alloca;
                allocaInst.result = nextValueId();
                allocaInst.type = pTy;
                emit(allocaInst);

                Instruction storeInst;
                storeInst.opcode = Opcode::Store;
                storeInst.op1 = allocaInst.result;
                storeInst.op2 = loadInst.result;
                emit(storeInst);

                Binding b;
                b.ptr = allocaInst.result;
                b.type = pTy;
                b.isConst = p.isConst;
                b.isParameter = true;

                if (p.isArray) {
                    Instruction getLenInst;
                    getLenInst.opcode = Opcode::GetLen;
                    getLenInst.result = nextValueId();
                    getLenInst.op1 = loadInst.result;
                    getLenInst.type = checker_.context().getUsize();
                    emit(getLenInst);
                    b.arrayLenValueId = getLenInst.result;
                }

                registerParamCleanup(p.name, b);
                setBinding(p.name, std::move(b));
            }

            isCurrentFunctionAsync_ = true;
            currentAsyncResultPtr_ = resVal;
            currentAsyncUnderlyingRetTy_ = retTy;

            lowerBlock(*fn.body);

            if (currentBlock_ && !isCurrentBlockTerminated()) {
                emitCleanupsUpTo(0);
                Instruction retInst;
                retInst.opcode = Opcode::Return;
                retInst.op1 = InvalidValue;
                emit(retInst);
            }

            popScope();
        }

        // Now lower the main dispatcher function irFn (e.g. fn.name) which returns Task<retTy>
        OutlinedFunctionScope dispScope(*this);
        currentFunction_ = irFn;
        irFn->returnType = checker_.context().getTask(retTy);
        pushScope();
        auto dispEntry = irFn->createBlock("entry");
        setInsertBlock(dispEntry);

        std::vector<ValueId> dispParamVals;
        for (size_t i = 0; i < fn.params.size(); ++i) {
            auto& p = fn.params[i];
            const sema::Type* pTy = paramTypes[i];
            ValueId pVal = nextValueId();
            irFn->params.push_back(IRParam{
                .name = p.name,
                .type = pTy,
                .valueId = pVal,
            });
            dispParamVals.push_back(pVal);
        }

        ValueId ctxAllocaVal = InvalidValue;
        int64_t ctxSize = 0;
        if (!fn.params.empty()) {
            ctxSize = static_cast<int64_t>(ctxTupleTy->size());
            Instruction allocaInst;
            allocaInst.opcode = Opcode::Alloca;
            allocaInst.result = nextValueId();
            allocaInst.type = ctxTupleTy;
            emit(allocaInst);
            ctxAllocaVal = allocaInst.result;

            for (size_t i = 0; i < fn.params.size(); ++i) {
                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1 = ctxAllocaVal;
                gfp.intImm = static_cast<int64_t>(i);
                gfp.type = paramTypes[i];
                emit(gfp);

                Instruction storeInst;
                storeInst.opcode = Opcode::Store;
                storeInst.op1 = gfp.result;
                storeInst.op2 = dispParamVals[i];
                emit(storeInst);
            }
        }

        int64_t resSize = retTy->isVoid() ? 0 : static_cast<int64_t>(retTy->size());

        Instruction ctxSzConst;
        ctxSzConst.opcode = Opcode::IConst;
        ctxSzConst.result = nextValueId();
        ctxSzConst.intImm = ctxSize;
        ctxSzConst.type = checker_.context().getI64();
        emit(ctxSzConst);

        Instruction resSzConst;
        resSzConst.opcode = Opcode::IConst;
        resSzConst.result = nextValueId();
        resSzConst.intImm = resSize;
        resSzConst.type = checker_.context().getI64();
        emit(resSzConst);

        Instruction createInst;
        createInst.opcode = Opcode::AsyncTaskCreate;
        createInst.result = nextValueId();
        createInst.op1 = ctxAllocaVal;
        createInst.op2 = ctxSzConst.result;
        createInst.op3 = resSzConst.result;
        createInst.strImm = workerName;
        createInst.type = irFn->returnType;
        emit(createInst);

        Instruction retInst;
        retInst.opcode = Opcode::Return;
        retInst.op1 = createInst.result;
        emit(retInst);

        popScope();
        currentFunction_ = nullptr;
        currentBlock_ = nullptr;
        return;
    }

    currentFunction_ = irFn;

    pushScope();

    auto entryBlock = irFn->createBlock("entry");
    setInsertBlock(entryBlock);

    // Set up parameters
    for (auto& p : fn.params) {
        auto elemTy = checker_.resolveType(*p.type);
        const sema::Type* paramTy = elemTy;

        if (p.isArray) {
            paramTy = checker_.context().getArrayView(elemTy);
        }

        ValueId paramVal = nextValueId();
        irFn->params.push_back(IRParam{
            .name    = p.name,
            .type    = paramTy,
            .valueId = paramVal,
        });

        // Allocate local variable on stack to hold parameter
        Instruction allocaInst;
        allocaInst.opcode = Opcode::Alloca;
        allocaInst.result = nextValueId();
        allocaInst.type   = paramTy;
        emit(allocaInst);

        // Store parameter value into local alloca
        Instruction storeInst;
        storeInst.opcode = Opcode::Store;
        storeInst.op1    = allocaInst.result; // ptr
        storeInst.op2    = paramVal;          // val
        emit(storeInst);

        Binding b;
        b.ptr = allocaInst.result;
        b.type = paramTy;
        b.isConst = p.isConst;
        b.isParameter = true;

        // If parameter is an array view, also record its length
        if (p.isArray) {
            Instruction getLenInst;
            getLenInst.opcode = Opcode::GetLen;
            getLenInst.result = nextValueId();
            getLenInst.op1    = paramVal;
            getLenInst.type   = checker_.context().getUsize();
            emit(getLenInst);
            b.arrayLenValueId = getLenInst.result;
        }

        registerParamCleanup(p.name, b);
        setBinding(p.name, std::move(b));
    }

    if (fn.body) {
        lowerBlock(*fn.body);
    }

    // Ensure entry/exit block ends with return for void functions.
    // Never insert arbitrary zero-valued returns to conceal missing return paths.
    if (currentBlock_ && !isCurrentBlockTerminated()) {
        if (retTy->isVoid()) {
            emitCleanupsUpTo(0);
            Instruction retInst;
            retInst.opcode = Opcode::Return;
            retInst.op1    = InvalidValue;
            emit(retInst);
        }
    }

    popScope();
    currentFunction_ = nullptr;
}

// Statement lowering.

void IRBuilder::lowerStmt(Stmt& stmt) {
    if (!currentBlock_ || isCurrentBlockTerminated()) {
        return;
    }
    if (++stmtDepth_ > MAX_STMT_DEPTH) {
        --stmtDepth_;
        return;
    }
    struct StmtDepthScope {
        int& d;
        ~StmtDepthScope() { --d; }
    } scope{stmtDepth_};

    uint32_t prevLine = currentLine_;
    uint32_t prevCol = currentColumn_;
    if (stmt.loc.line > 0) {
        currentLine_ = stmt.loc.line;
        currentColumn_ = stmt.loc.column;
    }
    struct StmtLocRestore {
        uint32_t& curL;
        uint32_t& curC;
        uint32_t oldL;
        uint32_t oldC;
        ~StmtLocRestore() { curL = oldL; curC = oldC; }
    } locGuard{currentLine_, currentColumn_, prevLine, prevCol};

    switch (stmt.kind) {
        case StmtKind::Block:    lowerBlock(static_cast<BlockStmt&>(stmt)); break;
        case StmtKind::VarDecl:  lowerVarDecl(static_cast<VarDeclStmt&>(stmt)); break;
        case StmtKind::DestructureVarDecl: lowerDestructureVarDecl(static_cast<DestructureVarDeclStmt&>(stmt)); break;
        case StmtKind::Expr: {
            auto& e = static_cast<ExprStmt&>(stmt);
            if (e.expr) lowerExpr(*e.expr);
            break;
        }
        case StmtKind::Return:   lowerReturn(static_cast<ReturnStmt&>(stmt)); break;
        case StmtKind::If:       lowerIf(static_cast<IfStmt&>(stmt)); break;
        case StmtKind::While:    lowerWhile(static_cast<WhileStmt&>(stmt)); break;
        case StmtKind::For:      lowerFor(static_cast<ForStmt&>(stmt)); break;
        case StmtKind::Break: {
            if (!loopStack_.empty() && currentBlock_ && !isCurrentBlockTerminated()) {
                loopStack_.back().hasBreak = true;
                // Unwind scopes opened inside the innermost loop/switch before jumping out.
                emitCleanupsUpTo(loopStack_.back().scopeDepth);
                Instruction jmp;
                jmp.opcode = Opcode::Jump;
                jmp.label1 = loopStack_.back().breakLabel;
                emit(jmp);
                currentBlock_ = nullptr;
            }
            break;
        }
        case StmtKind::Continue: {
            for (auto it = loopStack_.rbegin(); it != loopStack_.rend(); ++it) {
                // Skip enclosing switches so continue targets the nearest loop and unwinds to its depth.
                if (!it->isSwitch && currentBlock_ && !isCurrentBlockTerminated()) {
                    emitCleanupsUpTo(it->scopeDepth);
                    Instruction jmp;
                    jmp.opcode = Opcode::Jump;
                    jmp.label1 = it->continueLabel;
                    emit(jmp);
                    currentBlock_ = nullptr;
                    break;
                }
            }
            break;
        }
        case StmtKind::Defer: {
            auto& df = static_cast<DeferStmt&>(stmt);
            // Registered in the current cleanup scope so emitCleanupsUpTo runs it LIFO on any exit.
            if (df.body && !cleanupScopes_.empty()) {
                CleanupItem item;
                item.kind = CleanupKind::Defer;
                item.deferStmt = df.body.get();
                cleanupScopes_.back().push_back(std::move(item));
            }
            break;
        }
        case StmtKind::Switch:
            lowerSwitchStmt(static_cast<SwitchStmt&>(stmt));
            break;
        case StmtKind::Region:
            lowerRegion(static_cast<RegionStmt&>(stmt));
            break;
        case StmtKind::Match:
            lowerMatchStmt(static_cast<MatchStmt&>(stmt));
            break;
        case StmtKind::ParallelFor:
            lowerParallelFor(static_cast<ParallelForStmt&>(stmt));
            break;
        case StmtKind::TaskScope:
            lowerTaskScope(static_cast<TaskScopeStmt&>(stmt));
            break;
        case StmtKind::Spawn:
            lowerSpawn(static_cast<SpawnStmt&>(stmt));
            break;
        case StmtKind::Select:
            lowerSelect(static_cast<SelectStmt&>(stmt));
            break;
    }
}

void IRBuilder::lowerBlock(BlockStmt& block) {
    pushScope();
    for (auto& s : block.stmts) {
        if (!currentBlock_ || isCurrentBlockTerminated()) {
            break; // Remaining statements are unreachable dead code
        }
        lowerStmt(*s);
    }
    popScope();
}

void IRBuilder::lowerRegion(RegionStmt& stmt) {
    pushScope();

    // Allocate the region control block on the stack and initialize it with constant capacity.
    Instruction allocaInst;
    allocaInst.opcode = Opcode::Alloca;
    allocaInst.result = nextValueId();
    allocaInst.strImm = "__tamarin_region";
    emit(allocaInst);

    int64_t capacity = 65536;
    if (stmt.capacityExpr) {
        auto eval = checker_.evalIntConstExpr(*stmt.capacityExpr);
        if (eval.isConst && !eval.overflow && eval.value > 0) {
            capacity = eval.value;
        }
    }

    Instruction initInst;
    initInst.opcode = Opcode::RegionInit;
    initInst.op1    = allocaInst.result;
    initInst.intImm = capacity;
    emit(initInst);

    // Register RegionDestroy on the region scope so return/break/continue/fallthrough all reclaim it.
    cleanupScopes_.back().push_back(CleanupItem{
        .kind = CleanupKind::RegionDestroy,
        .ptr  = allocaInst.result
    });

    // activeRegionSlots_ directs inner allocations to this region for the duration of the body.
    activeRegionSlots_.push_back(allocaInst.result);

    if (stmt.body) {
        for (auto& s : stmt.body->stmts) {
            if (!currentBlock_ || isCurrentBlockTerminated()) break;
            lowerStmt(*s);
        }
    }

    activeRegionSlots_.pop_back();
    popScope();
}

ValueId IRBuilder::emitEqualityComparison(ValueId lhs,
                                            const sema::Type* lhsTy,
                                            ValueId rhs,
                                            const sema::Type* rhsTy,
                                            bool isNotEq) {
    auto boolTy = checker_.context().getBool();
    if (lhsTy && lhsTy->isReference() && !lhsTy->isPointer()) {
        lhsTy = lhsTy->elementType;
    }
    if (rhsTy && rhsTy->isReference() && !rhsTy->isPointer()) {
        rhsTy = rhsTy->elementType;
    }

    const sema::Type* effTy = lhsTy ? lhsTy : rhsTy;
    if (!effTy) {
        Instruction cmp;
        cmp.opcode = isNotEq ? Opcode::ICmpNe : Opcode::ICmpEq;
        cmp.result = nextValueId();
        cmp.op1 = lhs;
        cmp.op2 = rhs;
        cmp.type = boolTy;
        emit(cmp);
        return cmp.result;
    }

    // Integer, Bool, Pointer, Handle, Task, Function
    if (effTy->isInteger() || effTy->isBool() || effTy->isPointer() ||
        effTy->isHandle() || effTy->isTask()) {
        if (lhsTy && rhsTy && *lhsTy != *rhsTy) {
            if (effTy->isPointer()) {
                rhs = emitCastIfNeeded(rhs, rhsTy, effTy);
            } else if (rhsTy->isPointer()) {
                lhs = emitCastIfNeeded(lhs, lhsTy, rhsTy);
            } else {
                const sema::Type* commonTy = checker_.context().getCommonArithmeticType(lhsTy, rhsTy);
                lhs = emitCastIfNeeded(lhs, lhsTy, commonTy);
                rhs = emitCastIfNeeded(rhs, rhsTy, commonTy);
            }
        }
        Instruction cmp;
        cmp.opcode = isNotEq ? Opcode::ICmpNe : Opcode::ICmpEq;
        cmp.result = nextValueId();
        cmp.op1 = lhs;
        cmp.op2 = rhs;
        cmp.type = boolTy;
        emit(cmp);
        return cmp.result;
    }

    if (effTy->isFloat()) {
        if (lhsTy && rhsTy && *lhsTy != *rhsTy) {
            const sema::Type* commonTy = checker_.context().getCommonArithmeticType(lhsTy, rhsTy);
            lhs = emitCastIfNeeded(lhs, lhsTy, commonTy);
            rhs = emitCastIfNeeded(rhs, rhsTy, commonTy);
        }
        Instruction cmp;
        cmp.opcode = isNotEq ? Opcode::FCmpNe : Opcode::FCmpEq;
        cmp.result = nextValueId();
        cmp.op1 = lhs;
        cmp.op2 = rhs;
        cmp.type = boolTy;
        emit(cmp);
        return cmp.result;
    }

    // Aggregate Array [N x T] passed by value -> convert to ArrayView {ptr, N}
    if (effTy->isArray()) {
        const sema::Type* elemTy = effTy->elementType ? effTy->elementType : checker_.context().getI32();
        lhs = ensureArrayView(lhs, effTy);
        rhs = ensureArrayView(rhs, rhsTy ? rhsTy : effTy);
        effTy = checker_.context().getArrayView(elemTy);
    }

    // ArrayView (including strings u8[] / i8[])
    if (effTy->isArrayView()) {
        const sema::Type* elemTy = effTy->elementType ? effTy->elementType : checker_.context().getU8();
        Instruction resSlot;
        resSlot.opcode = Opcode::Alloca;
        resSlot.result = nextValueId();
        resSlot.type = boolTy;
        emit(resSlot);

        Instruction initFalse;
        initFalse.opcode = Opcode::Store;
        initFalse.op1 = resSlot.result;
        initFalse.op2 = emitBoolConstant(false);
        emit(initFalse);

        Instruction lenL;
        lenL.opcode = Opcode::GetLen;
        lenL.result = nextValueId();
        lenL.op1 = lhs;
        lenL.type = checker_.context().getUsize();
        emit(lenL);

        Instruction lenR;
        lenR.opcode = Opcode::GetLen;
        lenR.result = nextValueId();
        lenR.op1 = rhs;
        lenR.type = checker_.context().getUsize();
        emit(lenR);

        Instruction lenEq;
        lenEq.opcode = Opcode::ICmpEq;
        lenEq.result = nextValueId();
        lenEq.op1 = lenL.result;
        lenEq.op2 = lenR.result;
        lenEq.type = boolTy;
        emit(lenEq);

        auto loopInit = currentFunction_->createBlock(nextLabel("eq_view_init"));
        auto loopCond = currentFunction_->createBlock(nextLabel("eq_view_cond"));
        auto loopBody = currentFunction_->createBlock(nextLabel("eq_view_body"));
        auto loopInc  = currentFunction_->createBlock(nextLabel("eq_view_inc"));
        auto matchAll = currentFunction_->createBlock(nextLabel("eq_view_ok"));
        auto doneBlk  = currentFunction_->createBlock(nextLabel("eq_view_done"));

        Instruction brLen;
        brLen.opcode = Opcode::Branch;
        brLen.op1 = lenEq.result;
        brLen.label1 = loopInit->label;
        brLen.label2 = doneBlk->label;
        emit(brLen);

        setInsertBlock(loopInit);
        Instruction idxSlot;
        idxSlot.opcode = Opcode::Alloca;
        idxSlot.result = nextValueId();
        idxSlot.type = checker_.context().getUsize();
        emit(idxSlot);

        Instruction stZero;
        stZero.opcode = Opcode::Store;
        stZero.op1 = idxSlot.result;
        stZero.op2 = emitIntConstant(0, checker_.context().getUsize());
        emit(stZero);

        Instruction jmpCond;
        jmpCond.opcode = Opcode::Jump;
        jmpCond.label1 = loopCond->label;
        emit(jmpCond);

        setInsertBlock(loopCond);
        Instruction curIdx;
        curIdx.opcode = Opcode::Load;
        curIdx.result = nextValueId();
        curIdx.op1 = idxSlot.result;
        curIdx.type = checker_.context().getUsize();
        emit(curIdx);

        Instruction idxLt;
        idxLt.opcode = Opcode::ICmpULt;
        idxLt.result = nextValueId();
        idxLt.op1 = curIdx.result;
        idxLt.op2 = lenL.result;
        idxLt.type = boolTy;
        emit(idxLt);

        Instruction brCond;
        brCond.opcode = Opcode::Branch;
        brCond.op1 = idxLt.result;
        brCond.label1 = loopBody->label;
        brCond.label2 = matchAll->label;
        emit(brCond);

        setInsertBlock(loopBody);
        Instruction elemL;
        elemL.opcode = Opcode::ArrayLoad;
        elemL.result = nextValueId();
        elemL.op1 = lhs;
        elemL.op2 = curIdx.result;
        elemL.type = elemTy;
        emit(elemL);

        Instruction elemR;
        elemR.opcode = Opcode::ArrayLoad;
        elemR.result = nextValueId();
        elemR.op1 = rhs;
        elemR.op2 = curIdx.result;
        elemR.type = elemTy;
        emit(elemR);

        ValueId elemsEq = emitEqualityComparison(elemL.result, elemTy, elemR.result, elemTy, false);
        Instruction brElem;
        brElem.opcode = Opcode::Branch;
        brElem.op1 = elemsEq;
        brElem.label1 = loopInc->label;
        brElem.label2 = doneBlk->label;
        emit(brElem);

        setInsertBlock(loopInc);
        Instruction addOne;
        addOne.opcode = Opcode::Add;
        addOne.result = nextValueId();
        addOne.op1 = curIdx.result;
        addOne.op2 = emitIntConstant(1, checker_.context().getUsize());
        addOne.type = checker_.context().getUsize();
        emit(addOne);

        Instruction stNext;
        stNext.opcode = Opcode::Store;
        stNext.op1 = idxSlot.result;
        stNext.op2 = addOne.result;
        emit(stNext);

        Instruction jmpBack;
        jmpBack.opcode = Opcode::Jump;
        jmpBack.label1 = loopCond->label;
        emit(jmpBack);

        setInsertBlock(matchAll);
        Instruction stTrue;
        stTrue.opcode = Opcode::Store;
        stTrue.op1 = resSlot.result;
        stTrue.op2 = emitBoolConstant(true);
        emit(stTrue);

        Instruction jmpDone;
        jmpDone.opcode = Opcode::Jump;
        jmpDone.label1 = doneBlk->label;
        emit(jmpDone);

        setInsertBlock(doneBlk);
        Instruction loadRes;
        loadRes.opcode = Opcode::Load;
        loadRes.result = nextValueId();
        loadRes.op1 = resSlot.result;
        loadRes.type = boolTy;
        emit(loadRes);

        if (isNotEq) {
            Instruction inv;
            inv.opcode = Opcode::Xor;
            inv.result = nextValueId();
            inv.op1 = loadRes.result;
            inv.op2 = emitBoolConstant(true);
            inv.type = boolTy;
            emit(inv);
            return inv.result;
        }
        return loadRes.result;
    }

    // Enum / Tagged union
    if (effTy->isEnum()) {
        if (effTy->isNicheOptimized) {
            Instruction cmp;
            cmp.opcode = isNotEq ? Opcode::ICmpNe : Opcode::ICmpEq;
            cmp.result = nextValueId();
            cmp.op1 = lhs;
            cmp.op2 = rhs;
            cmp.type = boolTy;
            emit(cmp);
            return cmp.result;
        }

        auto allocStore = [&](ValueId val) {
            Instruction slot;
            slot.opcode = Opcode::Alloca;
            slot.result = nextValueId();
            slot.type = effTy;
            emit(slot);
            Instruction st;
            st.opcode = Opcode::Store;
            st.op1 = slot.result;
            st.op2 = val;
            emit(st);
            return slot.result;
        };
        ValueId slotL = allocStore(lhs);
        ValueId slotR = allocStore(rhs);

        Instruction tagL;
        tagL.opcode = Opcode::TagGet;
        tagL.result = nextValueId();
        tagL.op1 = slotL;
        tagL.type = checker_.context().getI32();
        emit(tagL);

        Instruction tagR;
        tagR.opcode = Opcode::TagGet;
        tagR.result = nextValueId();
        tagR.op1 = slotR;
        tagR.type = checker_.context().getI32();
        emit(tagR);

        Instruction tagEq;
        tagEq.opcode = Opcode::ICmpEq;
        tagEq.result = nextValueId();
        tagEq.op1 = tagL.result;
        tagEq.op2 = tagR.result;
        tagEq.type = boolTy;
        emit(tagEq);

        bool anyPayloads = false;
        for (const auto& v : effTy->enumVariants) {
            if (!v.payloadTypes.empty()) {
                anyPayloads = true;
                break;
            }
        }
        if (!anyPayloads) {
            if (isNotEq) {
                Instruction inv;
                inv.opcode = Opcode::Xor;
                inv.result = nextValueId();
                inv.op1 = tagEq.result;
                inv.op2 = emitBoolConstant(true);
                inv.type = boolTy;
                emit(inv);
                return inv.result;
            }
            return tagEq.result;
        }

        Instruction resSlot;
        resSlot.opcode = Opcode::Alloca;
        resSlot.result = nextValueId();
        resSlot.type = boolTy;
        emit(resSlot);

        Instruction stFalse;
        stFalse.opcode = Opcode::Store;
        stFalse.op1 = resSlot.result;
        stFalse.op2 = emitBoolConstant(false);
        emit(stFalse);

        auto swBlk = currentFunction_->createBlock(nextLabel("eq_enum_sw"));
        auto doneBlk = currentFunction_->createBlock(nextLabel("eq_enum_done"));

        Instruction brTag;
        brTag.opcode = Opcode::Branch;
        brTag.op1 = tagEq.result;
        brTag.label1 = swBlk->label;
        brTag.label2 = doneBlk->label;
        emit(brTag);

        setInsertBlock(swBlk);
        std::vector<std::pair<int64_t, std::string>> swCases;
        std::vector<BasicBlock*> varBlks;
        for (size_t vIdx = 0; vIdx < effTy->enumVariants.size(); ++vIdx) {
            auto vb = currentFunction_->createBlock(nextLabel("eq_enum_v"));
            swCases.push_back({static_cast<int64_t>(vIdx), vb->label});
            varBlks.push_back(vb);
        }

        Instruction sw;
        sw.opcode = Opcode::Switch;
        sw.op1 = tagL.result;
        sw.label1 = doneBlk->label;
        sw.switchCases = std::move(swCases);
        emit(sw);

        for (size_t vIdx = 0; vIdx < effTy->enumVariants.size(); ++vIdx) {
            setInsertBlock(varBlks[vIdx]);
            const auto& variant = effTy->enumVariants[vIdx];
            int64_t curOff = 0;
            for (size_t p = 0; p < variant.payloadTypes.size(); ++p) {
                const sema::Type* pTy = variant.payloadTypes[p];
                if (!pTy) continue;
                size_t a = pTy->alignment();
                if (a == 0) a = 1;
                curOff = (curOff + a - 1) & ~(a - 1);

                Instruction gfpL;
                gfpL.opcode = Opcode::VariantPayloadPtr;
                gfpL.result = nextValueId();
                gfpL.op1 = slotL;
                gfpL.intImm = static_cast<int64_t>(p);
                gfpL.intImm2 = curOff;
                gfpL.type = effTy;
                emit(gfpL);

                Instruction gfpR;
                gfpR.opcode = Opcode::VariantPayloadPtr;
                gfpR.result = nextValueId();
                gfpR.op1 = slotR;
                gfpR.intImm = static_cast<int64_t>(p);
                gfpR.intImm2 = curOff;
                gfpR.type = effTy;
                emit(gfpR);

                Instruction ldL;
                ldL.opcode = Opcode::Load;
                ldL.result = nextValueId();
                ldL.op1 = gfpL.result;
                ldL.type = pTy;
                emit(ldL);

                Instruction ldR;
                ldR.opcode = Opcode::Load;
                ldR.result = nextValueId();
                ldR.op1 = gfpR.result;
                ldR.type = pTy;
                emit(ldR);

                ValueId pEq = emitEqualityComparison(ldL.result, pTy, ldR.result, pTy, false);
                auto nextFieldBlk = currentFunction_->createBlock(nextLabel("eq_enum_p"));
                Instruction brP;
                brP.opcode = Opcode::Branch;
                brP.op1 = pEq;
                brP.label1 = nextFieldBlk->label;
                brP.label2 = doneBlk->label;
                emit(brP);

                setInsertBlock(nextFieldBlk);
                curOff += static_cast<int64_t>(pTy->size());
            }

            Instruction stOk;
            stOk.opcode = Opcode::Store;
            stOk.op1 = resSlot.result;
            stOk.op2 = emitBoolConstant(true);
            emit(stOk);

            Instruction jmpDone;
            jmpDone.opcode = Opcode::Jump;
            jmpDone.label1 = doneBlk->label;
            emit(jmpDone);
        }

        setInsertBlock(doneBlk);
        Instruction loadRes;
        loadRes.opcode = Opcode::Load;
        loadRes.result = nextValueId();
        loadRes.op1 = resSlot.result;
        loadRes.type = boolTy;
        emit(loadRes);

        if (isNotEq) {
            Instruction inv;
            inv.opcode = Opcode::Xor;
            inv.result = nextValueId();
            inv.op1 = loadRes.result;
            inv.op2 = emitBoolConstant(true);
            inv.type = boolTy;
            emit(inv);
            return inv.result;
        }
        return loadRes.result;
    }

    // Record / Tuple structural equality
    if (effTy->isRecord() || effTy->isTuple()) {
        auto allocStore = [&](ValueId val) {
            Instruction slot;
            slot.opcode = Opcode::Alloca;
            slot.result = nextValueId();
            slot.type = effTy;
            emit(slot);
            Instruction st;
            st.opcode = Opcode::Store;
            st.op1 = slot.result;
            st.op2 = val;
            emit(st);
            return slot.result;
        };
        ValueId slotL = allocStore(lhs);
        ValueId slotR = allocStore(rhs);

        Instruction resSlot;
        resSlot.opcode = Opcode::Alloca;
        resSlot.result = nextValueId();
        resSlot.type = boolTy;
        emit(resSlot);

        Instruction stFalse;
        stFalse.opcode = Opcode::Store;
        stFalse.op1 = resSlot.result;
        stFalse.op2 = emitBoolConstant(false);
        emit(stFalse);

        auto doneBlk = currentFunction_->createBlock(nextLabel("eq_agg_done"));
        size_t fieldCount = effTy->isTuple() ? effTy->tupleElements.size() : effTy->structFields.size();

        for (size_t fIdx = 0; fIdx < fieldCount; ++fIdx) {
            const sema::Type* fTy = nullptr;
            if (effTy->isTuple()) {
                fTy = effTy->tupleElements[fIdx];
            } else {
                if (effTy->structFields[fIdx].name == "_vptr") continue;
                fTy = effTy->structFields[fIdx].type;
            }
            if (!fTy) continue;

            Instruction gfpL;
            gfpL.opcode = Opcode::GetFieldPtr;
            gfpL.result = nextValueId();
            gfpL.op1 = slotL;
            gfpL.intImm = static_cast<int64_t>(fIdx);
            gfpL.type = fTy;
            if (effTy->isRecord()) gfpL.strImm = effTy->structName;
            emit(gfpL);

            Instruction gfpR;
            gfpR.opcode = Opcode::GetFieldPtr;
            gfpR.result = nextValueId();
            gfpR.op1 = slotR;
            gfpR.intImm = static_cast<int64_t>(fIdx);
            gfpR.type = fTy;
            if (effTy->isRecord()) gfpR.strImm = effTy->structName;
            emit(gfpR);

            Instruction ldL;
            ldL.opcode = Opcode::Load;
            ldL.result = nextValueId();
            ldL.op1 = gfpL.result;
            ldL.type = fTy;
            emit(ldL);

            Instruction ldR;
            ldR.opcode = Opcode::Load;
            ldR.result = nextValueId();
            ldR.op1 = gfpR.result;
            ldR.type = fTy;
            emit(ldR);

            ValueId fEq = emitEqualityComparison(ldL.result, fTy, ldR.result, fTy, false);
            auto nextBlk = currentFunction_->createBlock(nextLabel("eq_agg_next"));
            Instruction br;
            br.opcode = Opcode::Branch;
            br.op1 = fEq;
            br.label1 = nextBlk->label;
            br.label2 = doneBlk->label;
            emit(br);

            setInsertBlock(nextBlk);
        }

        Instruction stOk;
        stOk.opcode = Opcode::Store;
        stOk.op1 = resSlot.result;
        stOk.op2 = emitBoolConstant(true);
        emit(stOk);

        Instruction jmpDone;
        jmpDone.opcode = Opcode::Jump;
        jmpDone.label1 = doneBlk->label;
        emit(jmpDone);

        setInsertBlock(doneBlk);
        Instruction loadRes;
        loadRes.opcode = Opcode::Load;
        loadRes.result = nextValueId();
        loadRes.op1 = resSlot.result;
        loadRes.type = boolTy;
        emit(loadRes);

        if (isNotEq) {
            Instruction inv;
            inv.opcode = Opcode::Xor;
            inv.result = nextValueId();
            inv.op1 = loadRes.result;
            inv.op2 = emitBoolConstant(true);
            inv.type = boolTy;
            emit(inv);
            return inv.result;
        }
        return loadRes.result;
    }

    Instruction cmp;
    cmp.opcode = isNotEq ? Opcode::ICmpNe : Opcode::ICmpEq;
    cmp.result = nextValueId();
    cmp.op1 = lhs;
    cmp.op2 = rhs;
    cmp.type = boolTy;
    emit(cmp);
    return cmp.result;
}

void IRBuilder::lowerSwitchStmt(SwitchStmt& stmt) {
    if (!currentBlock_ || isCurrentBlockTerminated() || !stmt.condition) {
        return;
    }
    auto condTy = checker_.getExprType(stmt.condition.get());
    ValueId condVal = lowerExpr(*stmt.condition);

    // Lower unique integer-constant cases as Opcode::Switch; otherwise emit an equality-branch chain.
    auto mergeBlock = currentFunction_->createBlock(nextLabel("switch_end"));
    bool canSwitch = condTy && condTy->isInteger();
    std::unordered_set<int64_t> seenKeys;
    std::vector<std::pair<int64_t, std::string>> switchCases;
    std::vector<BasicBlock*> caseBlocks;
    BasicBlock* defaultBlock = nullptr;

    for (const auto& cc : stmt.cases) {
        auto cb = currentFunction_->createBlock(nextLabel("switch_case"));
        caseBlocks.push_back(cb);
        if (!cc.value) {
            if (!defaultBlock) defaultBlock = cb;
        } else if (canSwitch) {
            auto res = checker_.evalIntConstExpr(*cc.value);
            if (!res.isConst || res.overflow || res.divByZero || !seenKeys.insert(res.value).second) {
                canSwitch = false;
            } else {
                switchCases.push_back({res.value, cb->label});
            }
        }
    }

    bool anyFallsThrough = false;
    LoopTarget switchTarget{mergeBlock->label, "", cleanupScopes_.size(), false, /*isSwitch=*/true};
    if (canSwitch) {
        Instruction sw;
        sw.opcode = Opcode::Switch;
        sw.op1 = condVal;
        sw.label1 = defaultBlock ? defaultBlock->label : mergeBlock->label;
        sw.switchCases = std::move(switchCases);
        emit(sw);
        if (!defaultBlock) anyFallsThrough = true;

        loopStack_.push_back(switchTarget);
        for (size_t i = 0; i < stmt.cases.size(); ++i) {
            setInsertBlock(caseBlocks[i]);
            pushScope();
            for (const auto& s : stmt.cases[i].body) {
                if (!currentBlock_ || isCurrentBlockTerminated()) break;
                lowerStmt(*s);
            }
            popScope();
            if (currentBlock_ && !isCurrentBlockTerminated()) {
                anyFallsThrough = true;
                Instruction jmp;
                jmp.opcode = Opcode::Jump;
                jmp.label1 = mergeBlock->label;
                emit(jmp);
            }
        }
        if (loopStack_.back().hasBreak) anyFallsThrough = true;
        loopStack_.pop_back();
    } else {
        for (size_t i = 0; i < stmt.cases.size(); ++i) {
            const auto& cc = stmt.cases[i];
            if (!cc.value) {
                Instruction jmp;
                jmp.opcode = Opcode::Jump;
                jmp.label1 = caseBlocks[i]->label;
                emit(jmp);
            } else {
                auto valId = lowerExpr(*cc.value);
                auto valTy = checker_.getExprType(cc.value.get());
                ValueId eq = emitEqualityComparison(condVal, condTy, valId, valTy, false);
                auto nextChk = currentFunction_->createBlock(nextLabel("switch_next"));
                Instruction br;
                br.opcode = Opcode::Branch;
                br.op1 = eq;
                br.label1 = caseBlocks[i]->label;
                br.label2 = nextChk->label;
                emit(br);
                setInsertBlock(nextChk);
            }
        }
        if (currentBlock_ && !isCurrentBlockTerminated()) {
            anyFallsThrough = true;
            Instruction jmp;
            jmp.opcode = Opcode::Jump;
            jmp.label1 = mergeBlock->label;
            emit(jmp);
        }
        loopStack_.push_back(switchTarget);
        for (size_t i = 0; i < stmt.cases.size(); ++i) {
            setInsertBlock(caseBlocks[i]);
            pushScope();
            for (const auto& s : stmt.cases[i].body) {
                if (!currentBlock_ || isCurrentBlockTerminated()) break;
                lowerStmt(*s);
            }
            popScope();
            if (currentBlock_ && !isCurrentBlockTerminated()) {
                anyFallsThrough = true;
                Instruction jmp;
                jmp.opcode = Opcode::Jump;
                jmp.label1 = mergeBlock->label;
                emit(jmp);
            }
        }
        if (loopStack_.back().hasBreak) anyFallsThrough = true;
        loopStack_.pop_back();
    }

    // Drop mergeBlock when no default, fallthrough, or break can reach it.
    if (!anyFallsThrough) {
        auto it = std::find_if(currentFunction_->blocks.begin(), currentFunction_->blocks.end(),
                               [&](const std::unique_ptr<BasicBlock>& b) { return b.get() == mergeBlock; });
        if (it != currentFunction_->blocks.end()) {
            currentFunction_->blocks.erase(it);
        }
        currentBlock_ = nullptr;
    } else {
        setInsertBlock(mergeBlock);
    }
}

ValueId IRBuilder::lowerMatchImpl(Expr& targetExpr,
                                  std::vector<MatchCase>& cases,
                                  const sema::Type* resultTy) {
    if (!currentBlock_ || isCurrentBlockTerminated()) {
        return InvalidValue;
    }

    auto targetTy = checker_.getExprType(&targetExpr);
    if (targetTy && targetTy->isReference()) {
        targetTy = targetTy->elementType;
    }
    if (!targetTy) return InvalidValue;

    ValueId resultSlotPtr = InvalidValue;
    if (resultTy && !resultTy->isVoid()) {
        Instruction resultSlot;
        resultSlot.opcode = Opcode::Alloca;
        resultSlot.result = nextValueId();
        resultSlot.type   = resultTy;
        emit(resultSlot);
        resultSlotPtr = resultSlot.result;
    }

    ValueId targetVal = lowerExpr(targetExpr);
    if (targetExpr.kind == ast::ExprKind::Identifier) {
        const auto& id = static_cast<const ast::IdentifierExpr&>(targetExpr);
        markVariableMoved(id.name);
    }

    ValueId tagVal = InvalidValue;
    ValueId enumSlotPtr = InvalidValue;

    if (targetTy->isEnum()) {
        if (targetTy->isNicheOptimized) {
            Instruction tagInst;
            tagInst.opcode = Opcode::TagGet;
            tagInst.result = nextValueId();
            tagInst.op1    = targetVal;
            tagInst.type   = checker_.context().getI32();
            emit(tagInst);
            tagVal = tagInst.result;
        } else {
            if (targetExpr.kind == ast::ExprKind::Identifier) {
                const auto& id = static_cast<const ast::IdentifierExpr&>(targetExpr);
                auto* b = lookupBinding(id.name);
                if (b && b->ptr != InvalidValue) {
                    enumSlotPtr = b->ptr;
                }
            }
            if (enumSlotPtr == InvalidValue) {
                Instruction allocaInst;
                allocaInst.opcode = Opcode::Alloca;
                allocaInst.result = nextValueId();
                allocaInst.type   = targetTy;
                emit(allocaInst);
                enumSlotPtr = allocaInst.result;

                Instruction store;
                store.opcode = Opcode::Store;
                store.op1    = enumSlotPtr;
                store.op2    = targetVal;
                emit(store);
            }

            Instruction tagInst;
            tagInst.opcode = Opcode::TagGet;
            tagInst.result = nextValueId();
            tagInst.op1    = enumSlotPtr;
            tagInst.type   = checker_.context().getI32();
            emit(tagInst);
            tagVal = tagInst.result;
        }
    } else {
        tagVal = targetVal;
    }

    // Check eligibility for fast LLVM switch dispatch
    bool hasAnyGuard = false;
    for (const auto& mc : cases) {
        if (mc.guard) {
            hasAnyGuard = true;
            break;
        }
    }

    bool canUseSwitch = !hasAnyGuard && (targetTy->isEnum() || targetTy->isInteger());
    std::vector<std::pair<int64_t, std::string>> switchCases;
    std::vector<BasicBlock*> caseBlocks;
    BasicBlock* defaultBlock = nullptr;
    std::unordered_set<int64_t> seenSwitchKeys;
    bool seenDefault = false;

    for (size_t i = 0; i < cases.size(); ++i) {
        auto cb = currentFunction_->createBlock(nextLabel("match_case"));
        caseBlocks.push_back(cb);
        if (!canUseSwitch) continue;

        const auto& pat = cases[i].pattern;
        if (pat.kind == MatchPatternKind::Wildcard || pat.kind == MatchPatternKind::Binding) {
            if (!seenDefault) {
                defaultBlock = cb;
                seenDefault = true;
            } else {
                canUseSwitch = false;
            }
        } else if (seenDefault) {
            // Specific case after a catch-all arm requires sequential precedence
            canUseSwitch = false;
        } else if (pat.kind == MatchPatternKind::Variant) {
            int vIdx = targetTy->isEnum() ? targetTy->getVariantIndex(pat.variantName) : -1;
            if (vIdx >= 0 && seenSwitchKeys.insert(static_cast<int64_t>(vIdx)).second) {
                switchCases.push_back({ static_cast<int64_t>(vIdx), cb->label });
            } else {
                canUseSwitch = false;
            }
        } else if (pat.kind == MatchPatternKind::Literal && pat.literalExpr) {
            auto res = checker_.evalIntConstExpr(*pat.literalExpr);
            if (res.isConst && !res.overflow && !res.divByZero && seenSwitchKeys.insert(res.value).second) {
                switchCases.push_back({ res.value, cb->label });
            } else {
                canUseSwitch = false;
            }
        } else {
            canUseSwitch = false;
        }
    }

    auto bindPatternVariables = [&](const MatchPattern& pat,
                                    std::vector<std::pair<ValueId, const sema::Type*>>& pendingNonTrivial,
                                    std::vector<std::string>& pendingNames) {
        if (pat.kind == MatchPatternKind::Binding && !pat.bindings.empty()) {
            const std::string& bName = pat.bindings[0];
            if (!bName.empty() && bName != "_") {
                Instruction bindSlot;
                bindSlot.opcode = Opcode::Alloca;
                bindSlot.result = nextValueId();
                bindSlot.type   = targetTy;
                emit(bindSlot);

                Instruction bindStore;
                bindStore.opcode = Opcode::Store;
                bindStore.op1    = bindSlot.result;
                bindStore.op2    = targetVal;
                emit(bindStore);

                Binding b{};
                b.ptr = bindSlot.result;
                b.type = targetTy;
                setBinding(bName, std::move(b));
            }
        } else if (pat.kind == MatchPatternKind::Variant && targetTy->isEnum()) {
            int vIdx = targetTy->getVariantIndex(pat.variantName);
            if (vIdx >= 0 && !pat.bindings.empty()) {
                const auto& variant = targetTy->enumVariants[vIdx];
                for (size_t k = 0; k < pat.bindings.size(); ++k) {
                    const std::string& bName = pat.bindings[k];
                    const sema::Type* pTy = (k < variant.payloadTypes.size()) ? variant.payloadTypes[k] : nullptr;
                    ValueId extractedVal = InvalidValue;

                    if (targetTy->isNicheOptimized) {
                        extractedVal = targetVal;
                    } else {
                        int64_t currentOffset = 0;
                        for (size_t prev = 0; prev < k; ++prev) {
                            const auto* prevTy = variant.payloadTypes[prev];
                            size_t a = prevTy ? prevTy->alignment() : 1;
                            if (a == 0) a = 1;
                            currentOffset = (currentOffset + a - 1) & ~(a - 1);
                            if (prevTy) currentOffset += prevTy->size();
                        }
                        if (pTy) {
                            size_t a = pTy->alignment();
                            if (a == 0) a = 1;
                            currentOffset = (currentOffset + a - 1) & ~(a - 1);
                        }

                        Instruction gfp;
                        gfp.opcode = Opcode::VariantPayloadPtr;
                        gfp.result = nextValueId();
                        gfp.op1    = enumSlotPtr;
                        gfp.intImm = static_cast<int64_t>(k);
                        gfp.intImm2 = currentOffset;
                        gfp.type   = targetTy;
                        emit(gfp);

                        Instruction loadPayload;
                        loadPayload.opcode = Opcode::Load;
                        loadPayload.result = nextValueId();
                        loadPayload.op1    = gfp.result;
                        loadPayload.type   = pTy ? pTy : checker_.context().getI32();
                        emit(loadPayload);
                        extractedVal = loadPayload.result;
                    }

                    if (!bName.empty() && bName != "_") {
                        Instruction subSlot;
                        subSlot.opcode = Opcode::Alloca;
                        subSlot.result = nextValueId();
                        subSlot.type   = pTy;
                        emit(subSlot);

                        Instruction storeSub;
                        storeSub.opcode = Opcode::Store;
                        storeSub.op1    = subSlot.result;
                        storeSub.op2    = extractedVal;
                        emit(storeSub);

                        Binding b{};
                        b.ptr = subSlot.result;
                        b.type = pTy;
                        if (pTy && pTy->hasNonTrivialDestructor()) {
                            b.dropFlag = createDropFlag(true);
                            pendingNonTrivial.push_back({ subSlot.result, pTy });
                            pendingNames.push_back(bName);
                        }
                        setBinding(bName, std::move(b));
                    }
                }
            }
        }
    };

    auto registerPendingCleanups = [&](const std::vector<std::pair<ValueId, const sema::Type*>>& pendingNonTrivial,
                                       const std::vector<std::string>& pendingNames) {
        if (cleanupScopes_.empty()) return;
        for (size_t k = 0; k < pendingNonTrivial.size(); ++k) {
            const sema::Type* pTy = pendingNonTrivial[k].second;
            ensureDestructor(pTy);
            const Binding* b = lookupBinding(pendingNames[k]);
            cleanupScopes_.back().push_back(CleanupItem{
                .kind = CleanupKind::Destructor,
                .ptr = pendingNonTrivial[k].first,
                .type = pTy,
                .varName = pendingNames[k],
                .dropFlag = b ? b->dropFlag : InvalidValue,
            });
        }
    };

    auto emitCaseBody = [&](Stmt* body) {
        if (!body) return;
        if (resultSlotPtr != InvalidValue && body->kind == StmtKind::Expr) {
            auto& es = static_cast<ExprStmt&>(*body);
            if (es.expr) {
                ValueId caseVal = lowerExpr(*es.expr);
                caseVal = emitCastIfNeeded(caseVal, checker_.getExprType(es.expr.get()), resultTy);
                Instruction storeRes;
                storeRes.opcode = Opcode::Store;
                storeRes.op1    = resultSlotPtr;
                storeRes.op2    = caseVal;
                emit(storeRes);
            }
        } else {
            lowerStmt(*body);
        }
    };

    auto mergeBlock = currentFunction_->createBlock(nextLabel("match_merge"));
    bool anyCaseFallsThrough = false;

    if (canUseSwitch) {
        bool synthesizedDefault = false;
        if (!defaultBlock) {
            defaultBlock = currentFunction_->createBlock(nextLabel("match_default"));
            synthesizedDefault = true;
        }

        Instruction sw;
        sw.opcode = Opcode::Switch;
        sw.op1 = tagVal;
        sw.label1 = defaultBlock->label;
        sw.switchCases = std::move(switchCases);
        emit(sw);

        for (size_t i = 0; i < cases.size(); ++i) {
            setInsertBlock(caseBlocks[i]);
            pushScope();

            std::vector<std::pair<ValueId, const sema::Type*>> pendingNonTrivial;
            std::vector<std::string> pendingNames;
            bindPatternVariables(cases[i].pattern, pendingNonTrivial, pendingNames);
            registerPendingCleanups(pendingNonTrivial, pendingNames);
            emitCaseBody(cases[i].body.get());

            popScope();

            if (currentBlock_ && !isCurrentBlockTerminated()) {
                anyCaseFallsThrough = true;
                Instruction jmp;
                jmp.opcode = Opcode::Jump;
                jmp.label1 = mergeBlock->label;
                emit(jmp);
            }
        }

        if (synthesizedDefault) {
            setInsertBlock(defaultBlock);
            if (anyCaseFallsThrough) {
                Instruction jmp;
                jmp.opcode = Opcode::Jump;
                jmp.label1 = mergeBlock->label;
                emit(jmp);
            } else {
                if (currentFunction_->returnType && !currentFunction_->returnType->isVoid()) {
                    Instruction ret;
                    ret.opcode = Opcode::Return;
                    ret.op1 = emitIntConstant(0, currentFunction_->returnType);
                    emit(ret);
                } else {
                    Instruction ret;
                    ret.opcode = Opcode::Return;
                    ret.op1 = InvalidValue;
                    emit(ret);
                }
            }
        }
    } else {
        // Erase pre-allocated blocks; sequential branch chain creates case blocks in order
        for (BasicBlock* unused : caseBlocks) {
            auto it = std::find_if(currentFunction_->blocks.begin(), currentFunction_->blocks.end(),
                                   [&](const std::unique_ptr<BasicBlock>& b) { return b.get() == unused; });
            if (it != currentFunction_->blocks.end()) {
                currentFunction_->blocks.erase(it);
            }
        }

        for (size_t i = 0; i < cases.size(); ++i) {
            if (!currentBlock_ || isCurrentBlockTerminated()) break;

            auto& mc = cases[i];
            const auto& pat = mc.pattern;
            auto caseCheckPass = currentFunction_->createBlock(nextLabel("match_case"));
            auto nextCaseBlock = currentFunction_->createBlock(nextLabel("match_next"));

            if (pat.kind == MatchPatternKind::Wildcard || pat.kind == MatchPatternKind::Binding) {
                Instruction jmp;
                jmp.opcode = Opcode::Jump;
                jmp.label1 = caseCheckPass->label;
                emit(jmp);
            } else if (pat.kind == MatchPatternKind::Variant && targetTy->isEnum()) {
                int vIdx = targetTy->getVariantIndex(pat.variantName);
                Instruction cmp;
                cmp.opcode = Opcode::ICmpEq;
                cmp.result = nextValueId();
                cmp.op1 = tagVal;
                cmp.op2 = emitIntConstant(vIdx, checker_.context().getI32());
                cmp.type = checker_.context().getBool();
                emit(cmp);

                Instruction br;
                br.opcode = Opcode::Branch;
                br.op1 = cmp.result;
                br.label1 = caseCheckPass->label;
                br.label2 = nextCaseBlock->label;
                emit(br);
            } else if (pat.kind == MatchPatternKind::Literal && pat.literalExpr) {
                ValueId litVal = lowerExpr(*pat.literalExpr);
                auto litTy = checker_.getExprType(pat.literalExpr.get());
                ValueId eqVal = emitEqualityComparison(targetVal, targetTy, litVal, litTy, false);

                Instruction br;
                br.opcode = Opcode::Branch;
                br.op1 = eqVal;
                br.label1 = caseCheckPass->label;
                br.label2 = nextCaseBlock->label;
                emit(br);
            } else {
                Instruction jmp;
                jmp.opcode = Opcode::Jump;
                jmp.label1 = nextCaseBlock->label;
                emit(jmp);
            }

            setInsertBlock(caseCheckPass);
            pushScope();

            std::vector<std::pair<ValueId, const sema::Type*>> pendingNonTrivial;
            std::vector<std::string> pendingNames;
            bindPatternVariables(pat, pendingNonTrivial, pendingNames);

            if (mc.guard) {
                ValueId gVal = lowerExpr(*mc.guard);
                auto gTy = checker_.getExprType(mc.guard.get());
                if (gTy && !gTy->isBool()) {
                    gVal = emitCastIfNeeded(gVal, gTy, checker_.context().getBool());
                }
                auto bodyBlock = currentFunction_->createBlock(nextLabel("match_guard_ok"));
                auto guardFailBlock = currentFunction_->createBlock(nextLabel("match_guard_fail"));

                Instruction brG;
                brG.opcode = Opcode::Branch;
                brG.op1 = gVal;
                brG.label1 = bodyBlock->label;
                brG.label2 = guardFailBlock->label;
                emit(brG);

                setInsertBlock(guardFailBlock);
                Instruction jmpFail;
                jmpFail.opcode = Opcode::Jump;
                jmpFail.label1 = nextCaseBlock->label;
                emit(jmpFail);

                setInsertBlock(bodyBlock);
            }

            registerPendingCleanups(pendingNonTrivial, pendingNames);
            emitCaseBody(mc.body.get());
            popScope();

            if (currentBlock_ && !isCurrentBlockTerminated()) {
                anyCaseFallsThrough = true;
                Instruction jmp;
                jmp.opcode = Opcode::Jump;
                jmp.label1 = mergeBlock->label;
                emit(jmp);
            }

            setInsertBlock(nextCaseBlock);
        }

        // Fallthrough default block if no arm matched
        if (currentBlock_ && !isCurrentBlockTerminated()) {
            if (anyCaseFallsThrough) {
                Instruction jmp;
                jmp.opcode = Opcode::Jump;
                jmp.label1 = mergeBlock->label;
                emit(jmp);
            } else {
                if (currentFunction_->returnType && !currentFunction_->returnType->isVoid()) {
                    Instruction ret;
                    ret.opcode = Opcode::Return;
                    ret.op1 = emitIntConstant(0, currentFunction_->returnType);
                    emit(ret);
                } else {
                    Instruction ret;
                    ret.opcode = Opcode::Return;
                    ret.op1 = InvalidValue;
                    emit(ret);
                }
            }
        }
    }

    if (!anyCaseFallsThrough) {
        auto it = std::find_if(currentFunction_->blocks.begin(), currentFunction_->blocks.end(),
                               [&](const std::unique_ptr<BasicBlock>& b) { return b.get() == mergeBlock; });
        if (it != currentFunction_->blocks.end()) {
            currentFunction_->blocks.erase(it);
        }
        currentBlock_ = nullptr;
        return InvalidValue;
    }

    setInsertBlock(mergeBlock);
    if (resultSlotPtr != InvalidValue) {
        Instruction loadRes;
        loadRes.opcode = Opcode::Load;
        loadRes.result = nextValueId();
        loadRes.op1    = resultSlotPtr;
        loadRes.type   = resultTy;
        emit(loadRes);
        return loadRes.result;
    }
    return InvalidValue;
}

void IRBuilder::lowerMatchStmt(MatchStmt& stmt) {
    if (!stmt.expr) return;
    lowerMatchImpl(*stmt.expr, stmt.cases, nullptr);
}

void IRBuilder::lowerVarDecl(VarDeclStmt& decl) {
    auto elemTy = checker_.resolveType(*decl.type);
    const sema::Type* varTy = elemTy;
    if (!varTy) {
        varTy = checker_.getVarDeclType(&decl);
        if (varTy) {
            elemTy = varTy->isReference() ? varTy->elementType : varTy;
        }
    }

    if (decl.isArray) {
        // Unsized slice/view variable (e.g. `int[] s = arr;`), NEVER fixed-size `int b[4] = a;`
        if (!decl.arraySize && decl.evaluatedArraySize < 0 &&
            decl.initializer && decl.initializer->kind != ExprKind::ArrayInit) {
            auto valId = lowerExpr(*decl.initializer);
            auto initTy = checker_.getExprType(decl.initializer.get());
            if (initTy && (initTy->isArrayView() || initTy->isArray())) {
                auto viewTy = initTy->isArrayView() ? initTy : checker_.context().getArrayView(initTy->elementType);
                Instruction allocaInst;
                allocaInst.opcode = Opcode::Alloca;
                allocaInst.result = nextValueId();
                allocaInst.type   = viewTy;
                emit(allocaInst);

                Instruction storeInst;
                storeInst.opcode = Opcode::Store;
                storeInst.op1    = allocaInst.result;
                storeInst.op2    = valId;
                emit(storeInst);

                Instruction getLenInst;
                getLenInst.opcode = Opcode::GetLen;
                getLenInst.result = nextValueId();
                getLenInst.op1    = valId;
                getLenInst.type   = checker_.context().getUsize();
                emit(getLenInst);

                Binding b;
                b.ptr = allocaInst.result;
                b.type = viewTy;
                b.arrayLenValueId = getLenInst.result;
                b.isConst = decl.isConst;
                setBinding(decl.name, std::move(b));
                return;
            }
        }

        int64_t size = decl.evaluatedArraySize;
        if (size < 0) {
            auto sym = checker_.symbols().lookup(decl.name);
            if (sym && sym->type && sym->type->isArray()) {
                size = sym->type->arraySize;
            }
        }
        if (size < 0 && decl.arraySize && decl.arraySize->kind == ExprKind::IntLiteral) {
            size = static_cast<IntLiteralExpr*>(decl.arraySize.get())->value;
        } else if (size < 0 && decl.initializer && decl.initializer->kind == ExprKind::ArrayInit) {
            size = static_cast<int64_t>(
                static_cast<ArrayInitExpr*>(decl.initializer.get())->elements.size());
        }
        if (size < 0) size = 0;
        varTy = checker_.context().getArray(elemTy, size);

        // @layout(scan) structs use SoA storage: one contiguous column array per field.
        if (elemTy && elemTy->isRecord() && elemTy->layoutDirective == 2 /* Scan / SoA */) {
            if (!activeRegionSlots_.empty()) {
                // Region-backed SoA arrays are rejected in semantic analysis.
                return;
            }
            Instruction arrAlloc;
            arrAlloc.opcode = Opcode::SoAArrayAlloc;
            arrAlloc.result = nextValueId();
            arrAlloc.type   = varTy;
            arrAlloc.intImm = size;
            arrAlloc.strImm = elemTy->structName;
            emit(arrAlloc);

            ValueId lenConst = emitIntConstant(size, checker_.context().getUsize());

            Binding b;
            b.ptr = arrAlloc.result;
            b.type = varTy;
            b.arrayLenValueId = lenConst;
            b.constantArrayLen = size;
            b.isConst = decl.isConst;
            setBinding(decl.name, std::move(b));

            auto storeSoAFromPtr = [&](ValueId idxVal, ValueId srcStructPtr) {
                for (size_t fIdx = 0; fIdx < elemTy->structFields.size(); ++fIdx) {
                    const auto& f = elemTy->structFields[fIdx];
                    if (f.name == "_vptr" || !f.type) continue;

                    Instruction gfpSrc;
                    gfpSrc.opcode = Opcode::GetFieldPtr;
                    gfpSrc.result = nextValueId();
                    gfpSrc.op1    = srcStructPtr;
                    gfpSrc.intImm = static_cast<int64_t>(fIdx);
                    gfpSrc.type   = f.type;
                    gfpSrc.strImm = elemTy->structName;
                    emit(gfpSrc);

                    Instruction loadF;
                    loadF.opcode = Opcode::Load;
                    loadF.result = nextValueId();
                    loadF.op1    = gfpSrc.result;
                    loadF.type   = f.type;
                    emit(loadF);

                    Instruction soaGfp;
                    soaGfp.opcode = Opcode::SoAGetFieldPtr;
                    soaGfp.result = nextValueId();
                    soaGfp.op1    = arrAlloc.result;
                    soaGfp.op2    = idxVal;
                    soaGfp.intImm = static_cast<int64_t>(fIdx);
                    soaGfp.strImm = elemTy->structName;
                    soaGfp.type   = f.type;
                    emit(soaGfp);

                    Instruction st;
                    st.opcode = Opcode::Store;
                    st.op1    = soaGfp.result;
                    st.op2    = loadF.result;
                    emit(st);
                }
            };

            int64_t explicitCount = 0;
            if (decl.initializer && decl.initializer->kind == ExprKind::ArrayInit) {
                auto& aInit = static_cast<ArrayInitExpr&>(*decl.initializer);
                explicitCount = static_cast<int64_t>(aInit.elements.size());
                for (size_t i = 0; i < aInit.elements.size(); ++i) {
                    ValueId idxVal = emitIntConstant(static_cast<int64_t>(i), checker_.context().getUsize());
                    Expr* elemExpr = aInit.elements[i].get();
                    if (elemExpr->kind == ExprKind::CompoundInit) {
                        auto& cie = static_cast<CompoundInitExpr&>(*elemExpr);
                        for (size_t fi = 0; fi < cie.fields.size(); ++fi) {
                            auto& cf = cie.fields[fi];
                            int fIdx = -1;
                            const sema::StructFieldType* sft = nullptr;
                            if (!cf.fieldName.empty()) {
                                fIdx = elemTy->getFieldIndex(cf.fieldName);
                                sft = elemTy->findField(cf.fieldName);
                            } else {
                                int userOffset = elemTy->isPolymorphic ? 1 : 0;
                                fIdx = static_cast<int>(fi) + userOffset;
                                if (fIdx < static_cast<int>(elemTy->structFields.size())) {
                                    sft = &elemTy->structFields[fIdx];
                                }
                            }
                            if (fIdx < 0 || !sft) continue;

                            ValueId fVal = lowerExpr(*cf.value);
                            fVal = emitCastIfNeeded(fVal, checker_.getExprType(cf.value.get()), sft->type);

                            Instruction soaGfp;
                            soaGfp.opcode = Opcode::SoAGetFieldPtr;
                            soaGfp.result = nextValueId();
                            soaGfp.op1    = arrAlloc.result;
                            soaGfp.op2    = idxVal;
                            soaGfp.intImm = fIdx;
                            soaGfp.strImm = elemTy->structName;
                            soaGfp.type   = sft->type;
                            emit(soaGfp);

                            Instruction st;
                            st.opcode = Opcode::Store;
                            st.op1    = soaGfp.result;
                            st.op2    = fVal;
                            emit(st);
                        }
                    } else {
                        ValueId elemVal = lowerExpr(*elemExpr);
                        Instruction tmpSlot;
                        tmpSlot.opcode = Opcode::Alloca;
                        tmpSlot.result = nextValueId();
                        tmpSlot.type   = elemTy;
                        emit(tmpSlot);

                        Instruction stTmp;
                        stTmp.opcode = Opcode::Store;
                        stTmp.op1    = tmpSlot.result;
                        stTmp.op2    = elemVal;
                        emit(stTmp);

                        storeSoAFromPtr(idxVal, tmpSlot.result);
                    }
                }
            }
            if (size > explicitCount && needsDefaultConstruction(elemTy)) {
                Instruction defSlot;
                defSlot.opcode = Opcode::Alloca;
                defSlot.result = nextValueId();
                defSlot.type   = elemTy;
                emit(defSlot);
                constructDefaultObject(defSlot.result, elemTy);
                for (int64_t i = explicitCount; i < size; ++i) {
                    ValueId idxVal = emitIntConstant(i, checker_.context().getUsize());
                    storeSoAFromPtr(idxVal, defSlot.result);
                }
            }
            return;
        }

        ValueId arrayBasePtr = InvalidValue;
        bool isRegionAlloc = !activeRegionSlots_.empty();

        if (isRegionAlloc) {
            int64_t elemSize = elemTy ? static_cast<int64_t>(elemTy->size()) : 4;
            if (size < 0 || elemSize <= 0 || size > (INT64_MAX / elemSize)) {
                return;
            }
            int64_t totalBytes = size * elemSize;
            size_t allocAlign = std::max<size_t>(16, elemTy ? elemTy->alignment() : 16);
            Instruction regAlloc;
            regAlloc.opcode = Opcode::RegionAlloc;
            regAlloc.result = nextValueId();
            regAlloc.type   = varTy;
            regAlloc.op1    = activeRegionSlots_.back();
            regAlloc.intImm = totalBytes;
            regAlloc.strImm = std::to_string(allocAlign);
            emit(regAlloc);
            arrayBasePtr = regAlloc.result;
        } else {
            Instruction arrAlloc;
            arrAlloc.opcode = Opcode::ArrayAlloc;
            arrAlloc.result = nextValueId();
            arrAlloc.type   = varTy;
            arrAlloc.intImm = size; // length
            emit(arrAlloc);
            arrayBasePtr = arrAlloc.result;
        }

        Instruction lenConst;
        lenConst.opcode = Opcode::IConst;
        lenConst.result = nextValueId();
        lenConst.type   = checker_.context().getUsize();
        lenConst.intImm = size;
        emit(lenConst);

        Binding b;
        b.ptr = arrayBasePtr;
        b.type = varTy;
        b.arrayLenValueId = lenConst.result;
        b.constantArrayLen = size;
        b.isConst = decl.isConst;
        setBinding(decl.name, std::move(b));

        ValueId slotId = InvalidValue;
        if (isRegionAlloc && elemTy && elemTy->hasNonTrivialDestructor() && size > 0 && !activeRegionSlots_.empty()) {
            Instruction reserveInst;
            reserveInst.opcode = Opcode::RegionReserveDestructor;
            reserveInst.result = nextValueId();
            reserveInst.type   = checker_.context().getReference(checker_.context().getI8());
            reserveInst.op1    = activeRegionSlots_.back();
            emit(reserveInst);
            slotId = reserveInst.result;
        }

        // Initialize elements if initializer present
        int64_t explicitCount = 0;
        if (decl.initializer && decl.initializer->kind == ExprKind::ArrayInit) {
            auto& aInit = static_cast<ArrayInitExpr&>(*decl.initializer);
            explicitCount = static_cast<int64_t>(aInit.elements.size());
            for (size_t i = 0; i < aInit.elements.size(); ++i) {
                Instruction idxConst;
                idxConst.opcode = Opcode::IConst;
                idxConst.result = nextValueId();
                idxConst.type   = checker_.context().getUsize();
                idxConst.intImm = static_cast<int64_t>(i);
                emit(idxConst);

                bool isCtorCall = (aInit.elements[i]->kind == ExprKind::Construct) ||
                    (aInit.elements[i]->kind == ExprKind::Call && elemTy && elemTy->isRecord() &&
                     static_cast<CallExpr*>(aInit.elements[i].get())->callee == elemTy->structName);

                if (isCtorCall && elemTy && elemTy->isRecord()) {
                    Instruction gep;
                    gep.opcode = Opcode::GetArrayElemPtr;
                    gep.result = nextValueId();
                    gep.op1    = arrayBasePtr;
                    gep.op2    = idxConst.result;
                    gep.type   = elemTy;
                    emit(gep);

                    if (elemTy->isPolymorphic) {
                        Instruction gv;
                        gv.opcode = Opcode::GetVTablePtr;
                        gv.result = nextValueId();
                        gv.strImm = elemTy->structName;
                        gv.type   = checker_.context().getReference(checker_.context().getI8());
                        emit(gv);

                        Instruction gfp;
                        gfp.opcode = Opcode::GetFieldPtr;
                        gfp.result = nextValueId();
                        gfp.op1    = gep.result;
                        gfp.intImm = 0;
                        gfp.type   = gv.type;
                        gfp.strImm = elemTy->structName;
                        emit(gfp);

                        Instruction st;
                        st.opcode = Opcode::Store;
                        st.op1    = gfp.result;
                        st.op2    = gv.result;
                        emit(st);
                    }

                    const auto& args = (aInit.elements[i]->kind == ExprKind::Construct)
                        ? static_cast<ConstructExpr&>(*aInit.elements[i]).args
                        : static_cast<CallExpr&>(*aInit.elements[i]).args;
                    const sema::ConstructorType* matchedCtor = nullptr;
                    if (elemTy->constructors.size() == 1) {
                        matchedCtor = &elemTy->constructors[0];
                    } else {
                        for (const auto& ct : elemTy->constructors) {
                            if (ct.paramTypes.size() == args.size()) {
                                matchedCtor = &ct;
                                break;
                            }
                        }
                    }

                    std::string ctorName = elemTy->constructors.size() == 1
                        ? (elemTy->structName + "_" + elemTy->structName)
                        : (elemTy->structName + "_" + elemTy->structName + "_" + std::to_string(args.size()));
                    std::vector<ValueId> cargs;
                    cargs.push_back(gep.result);
                    for (size_t ai = 0; ai < args.size(); ++ai) {
                        const sema::Type* expTy = (matchedCtor && ai < matchedCtor->paramTypes.size())
                                                      ? matchedCtor->paramTypes[ai]
                                                      : nullptr;
                        cargs.push_back(lowerCallArg(*args[ai], expTy));
                    }
                    Instruction callCtor;
                    callCtor.opcode = Opcode::Call;
                    callCtor.type   = checker_.context().getVoid();
                    callCtor.strImm = ctorName;
                    callCtor.callArgs = std::move(cargs);
                    emit(callCtor);
                } else {
                    auto valId = lowerExpr(*aInit.elements[i]);
                    auto initElemTy = checker_.getExprType(aInit.elements[i].get());
                    valId = emitCastIfNeeded(valId, initElemTy, elemTy);

                    Instruction store;
                    store.opcode = Opcode::ArrayStore;
                    store.op1    = arrayBasePtr;
                    store.op2    = idxConst.result;
                    store.op3    = valId;
                    emit(store);
                }
            }
        } else if (decl.initializer) {
            // Fixed-size array copy initialization (`int b[4] = a;` / `u8 buf[16] = "hi";`)
            ValueId srcVal = lowerExpr(*decl.initializer);
            auto initTy = checker_.getExprType(decl.initializer.get());
            srcVal = ensureArrayView(srcVal, initTy);

            Instruction dstView;
            dstView.opcode = Opcode::MakeView;
            dstView.result = nextValueId();
            dstView.op1    = arrayBasePtr;
            dstView.op2    = lenConst.result;
            dstView.type   = checker_.context().getArrayView(elemTy);
            emit(dstView);

            if (size > 0 && (!elemTy || !elemTy->hasNonTrivialDestructor())) {
                Instruction zeroSet;
                zeroSet.opcode = Opcode::MemSet;
                zeroSet.type   = elemTy ? elemTy : checker_.context().getU8();
                zeroSet.callArgs = {
                    dstView.result,
                    emitIntConstant(0, checker_.context().getI64()),
                    emitIntConstant(0, checker_.context().getU8()),
                    emitIntConstant(size, checker_.context().getI64())
                };
                emit(zeroSet);
            }

            if (size > 0) {
                Instruction getSrcLen;
                getSrcLen.opcode = Opcode::GetLen;
                getSrcLen.result = nextValueId();
                getSrcLen.op1    = srcVal;
                getSrcLen.type   = checker_.context().getUsize();
                emit(getSrcLen);

                ValueId maxCopy = emitIntConstant(size, checker_.context().getUsize());
                Instruction ltCmp;
                ltCmp.opcode = Opcode::ICmpULt;
                ltCmp.result = nextValueId();
                ltCmp.op1    = getSrcLen.result;
                ltCmp.op2    = maxCopy;
                ltCmp.type   = checker_.context().getBool();
                emit(ltCmp);

                Instruction cntSlot;
                cntSlot.opcode = Opcode::Alloca;
                cntSlot.result = nextValueId();
                cntSlot.type   = checker_.context().getUsize();
                emit(cntSlot);

                auto useSrcLenBlk = currentFunction_->createBlock(nextLabel("arr_copy_srclen"));
                auto useDstLenBlk = currentFunction_->createBlock(nextLabel("arr_copy_dstlen"));
                auto copyContBlk  = currentFunction_->createBlock(nextLabel("arr_copy_do"));

                Instruction brLen;
                brLen.opcode = Opcode::Branch;
                brLen.op1    = ltCmp.result;
                brLen.label1 = useSrcLenBlk->label;
                brLen.label2 = useDstLenBlk->label;
                emit(brLen);

                setInsertBlock(useSrcLenBlk);
                Instruction stSrcLen;
                stSrcLen.opcode = Opcode::Store;
                stSrcLen.op1    = cntSlot.result;
                stSrcLen.op2    = getSrcLen.result;
                emit(stSrcLen);
                Instruction j1; j1.opcode = Opcode::Jump; j1.label1 = copyContBlk->label; emit(j1);

                setInsertBlock(useDstLenBlk);
                Instruction stDstLen;
                stDstLen.opcode = Opcode::Store;
                stDstLen.op1    = cntSlot.result;
                stDstLen.op2    = maxCopy;
                emit(stDstLen);
                Instruction j2; j2.opcode = Opcode::Jump; j2.label1 = copyContBlk->label; emit(j2);

                setInsertBlock(copyContBlk);
                Instruction copyLen;
                copyLen.opcode = Opcode::Load;
                copyLen.result = nextValueId();
                copyLen.op1    = cntSlot.result;
                copyLen.type   = checker_.context().getUsize();
                emit(copyLen);

                Instruction mc;
                mc.opcode = Opcode::MemCopy;
                mc.type   = elemTy ? elemTy : checker_.context().getU8();
                mc.callArgs = {
                    dstView.result,
                    emitIntConstant(0, checker_.context().getI64()),
                    srcVal,
                    emitIntConstant(0, checker_.context().getI64()),
                    copyLen.result
                };
                emit(mc);
            }
            explicitCount = size;
        }

        // Construct remaining elements in declaration order using default construction semantics
        if (size > explicitCount && needsDefaultConstruction(elemTy)) {
            constructArrayElements(arrayBasePtr, elemTy, explicitCount, size - explicitCount);
        }

        if (isRegionAlloc && elemTy && elemTy->hasNonTrivialDestructor() && size > 0 && !activeRegionSlots_.empty()) {
            ensureDestructor(elemTy);
            Instruction actInst;
            actInst.opcode = Opcode::RegionActivateDestructor;
            actInst.op1    = activeRegionSlots_.back();
            actInst.op2    = slotId;
            actInst.op3    = arrayBasePtr;
            actInst.strImm = elemTy->destructorName();
            actInst.intImm = size;
            actInst.intImm2 = static_cast<int64_t>(elemTy->size());
            emit(actInst);
        } else if (!isRegionAlloc && elemTy && elemTy->hasNonTrivialDestructor() && size > 0 && !cleanupScopes_.empty()) {
            ensureDestructor(elemTy);
            for (int64_t i = 0; i < size; ++i) {
                Instruction idxConst;
                idxConst.opcode = Opcode::IConst;
                idxConst.result = nextValueId();
                idxConst.type   = checker_.context().getUsize();
                idxConst.intImm = i;
                emit(idxConst);

                Instruction gep;
                gep.opcode = Opcode::GetArrayElemPtr;
                gep.result = nextValueId();
                gep.op1    = arrayBasePtr;
                gep.op2    = idxConst.result;
                gep.type   = elemTy;
                emit(gep);

                cleanupScopes_.back().push_back(CleanupItem{
                    .kind = CleanupKind::Destructor,
                    .ptr  = gep.result,
                    .type = elemTy
                });
            }
        }
        return;
    }

    // Reference variable
    if (varTy && varTy->isReference()) {
        Instruction allocaInst;
        allocaInst.opcode = Opcode::Alloca;
        allocaInst.result = nextValueId();
        allocaInst.type   = varTy; // ptr
        emit(allocaInst);

        Binding b;
        b.ptr = allocaInst.result;
        b.type = varTy;
        b.isConst = decl.isConst;
        setBinding(decl.name, std::move(b));

        if (decl.initializer) {
            ValueId refVal = InvalidValue;
            auto initTy = checker_.getExprType(decl.initializer.get());
            if (varTy->isPointer()) {
                refVal = lowerExpr(*decl.initializer);
                refVal = emitCastIfNeeded(refVal, initTy, varTy);
            } else {
                // Lvalue initializers must bind the target address rather than a by-value copy.
                if (decl.initializer->kind == ExprKind::Identifier ||
                    decl.initializer->kind == ExprKind::Field ||
                    decl.initializer->kind == ExprKind::Index ||
                    decl.initializer->kind == ExprKind::TupleIndex ||
                    decl.initializer->kind == ExprKind::This ||
                    (decl.initializer->kind == ExprKind::Unary &&
                     static_cast<const UnaryExpr&>(*decl.initializer).op == UnaryOp::Deref)) {
                    refVal = getStructPointer(*decl.initializer);
                } else {
                    refVal = lowerExpr(*decl.initializer);
                }
            }

            Instruction store;
            store.opcode = Opcode::Store;
            store.op1    = allocaInst.result;
            store.op2    = refVal;
            emit(store);
        }
        return;
    }

    // Slab variable
    if (varTy && varTy->isSlab()) {
        Instruction allocaInst;
        allocaInst.opcode = Opcode::Alloca;
        allocaInst.result = nextValueId();
        allocaInst.type   = varTy;
        emit(allocaInst);

        Binding b;
        b.ptr = allocaInst.result;
        b.type = varTy;
        b.isConst = decl.isConst;
        setBinding(decl.name, std::move(b));

        int64_t capacity = varTy->arraySize > 0 ? varTy->arraySize : 64;
        if (decl.initializer && decl.initializer->kind == ExprKind::Construct) {
            auto& ce = static_cast<ConstructExpr&>(*decl.initializer);
            if (!ce.args.empty()) {
                auto eval = checker_.evalIntConstExpr(*ce.args[0]);
                if (eval.isConst && !eval.overflow && eval.value > 0) {
                    capacity = eval.value;
                }
            }
        }
        int64_t elemSize = varTy->elementType ? static_cast<int64_t>(varTy->elementType->size()) : 4;
        int64_t elemAlign = varTy->elementType ? static_cast<int64_t>(varTy->elementType->alignment()) : 4;

        Instruction initInst;
        initInst.opcode = Opcode::SlabInit;
        initInst.op1    = allocaInst.result;
        initInst.type   = varTy;
        initInst.intImm = capacity;
        initInst.intImm2 = elemSize;
        initInst.strImm = std::to_string(elemAlign);
        emit(initInst);

        if (!cleanupScopes_.empty()) {
            cleanupScopes_.back().push_back(CleanupItem{
                .kind = CleanupKind::SlabDestroy,
                .ptr  = allocaInst.result,
                .type = varTy
            });
        }
        return;
    }

    // Struct / Class record variable
    if (varTy && varTy->isRecord()) {
        bool isRegionAlloc = !activeRegionSlots_.empty();

        Instruction allocaInst;
        if (isRegionAlloc) {
            size_t allocAlign = std::max<size_t>(16, varTy->alignment());
            allocaInst.opcode = Opcode::RegionAlloc;
            allocaInst.result = nextValueId();
            allocaInst.type   = varTy;
            allocaInst.op1    = activeRegionSlots_.back();
            allocaInst.intImm = static_cast<int64_t>(varTy->size());
            allocaInst.strImm = std::to_string(allocAlign);
            emit(allocaInst);
        } else {
            allocaInst.opcode = Opcode::Alloca;
            allocaInst.result = nextValueId();
            allocaInst.type   = varTy;
            emit(allocaInst);
        }

        Binding b;
        b.ptr = allocaInst.result;
        b.type = varTy;
        b.isConst = decl.isConst;
        setBinding(decl.name, std::move(b));

        // If polymorphic and no constructor call, initialize _vptr
        if (varTy->isPolymorphic && (!decl.initializer || decl.initializer->kind != ExprKind::Construct)) {
            Instruction gv;
            gv.opcode = Opcode::GetVTablePtr;
            gv.result = nextValueId();
            gv.strImm = varTy->structName;
            gv.type   = checker_.context().getReference(checker_.context().getI8());
            emit(gv);

            Instruction gfp;
            gfp.opcode = Opcode::GetFieldPtr;
            gfp.result = nextValueId();
            gfp.op1    = allocaInst.result;
            gfp.intImm = 0; // _vptr is field 0
            gfp.type   = gv.type;
            gfp.strImm = varTy->structName;
            emit(gfp);

            Instruction store;
            store.opcode = Opcode::Store;
            store.op1    = gfp.result;
            store.op2    = gv.result;
            emit(store);
        }

        if (decl.initializer) {
            if (decl.initializer->kind == ExprKind::Construct) {
                auto& ce = static_cast<ConstructExpr&>(*decl.initializer);
                const sema::ConstructorType* matchedCtor = nullptr;
                if (varTy->constructors.size() == 1) {
                    matchedCtor = &varTy->constructors[0];
                } else {
                    for (const auto& ct : varTy->constructors) {
                        if (ct.paramTypes.size() == ce.args.size()) {
                            matchedCtor = &ct;
                            break;
                        }
                    }
                }
                std::string ctorName = varTy->constructors.size() == 1
                    ? (varTy->structName + "_" + varTy->structName)
                    : (varTy->structName + "_" + varTy->structName + "_" + std::to_string(ce.args.size()));
                std::vector<ValueId> cargs;
                cargs.push_back(allocaInst.result); // this
                for (size_t i = 0; i < ce.args.size(); ++i) {
                    const sema::Type* expTy = (matchedCtor && i < matchedCtor->paramTypes.size())
                                                  ? matchedCtor->paramTypes[i]
                                                  : nullptr;
                    cargs.push_back(lowerCallArg(*ce.args[i], expTy));
                }
                Instruction callCtor;
                callCtor.opcode = Opcode::Call;
                callCtor.type   = checker_.context().getVoid();
                callCtor.strImm = ctorName;
                callCtor.callArgs = std::move(cargs);
                emit(callCtor);
            } else if (decl.initializer->kind == ExprKind::CompoundInit) {
                auto& cie = static_cast<CompoundInitExpr&>(*decl.initializer);
                std::unordered_set<int> initializedFields;
                for (size_t i = 0; i < cie.fields.size(); ++i) {
                    auto& f = cie.fields[i];
                    int fIdx = -1;
                    const sema::StructFieldType* sft = nullptr;
                    if (!f.fieldName.empty()) {
                        fIdx = varTy->getFieldIndex(f.fieldName);
                        sft = varTy->findField(f.fieldName);
                    } else {
                        int userOffset = varTy->isPolymorphic ? 1 : 0;
                        fIdx = static_cast<int>(i) + userOffset;
                        if (fIdx < static_cast<int>(varTy->structFields.size())) sft = &varTy->structFields[fIdx];
                    }
                    if (fIdx < 0 || !sft) continue;
                    initializedFields.insert(fIdx);

                    auto valId = lowerExpr(*f.value);
                    auto valTy = checker_.getExprType(f.value.get());
                    valId = emitCastIfNeeded(valId, valTy, sft->type);

                    Instruction gfp;
                    gfp.opcode = Opcode::GetFieldPtr;
                    gfp.result = nextValueId();
                    gfp.op1    = allocaInst.result;
                    gfp.intImm = fIdx;
                    gfp.type   = sft->type;
                    gfp.strImm = varTy->structName;
                    emit(gfp);

                    Instruction store;
                    store.opcode = Opcode::Store;
                    store.op1    = gfp.result;
                    store.op2    = valId;
                    emit(store);
                }

                // Construct omitted fields that require default construction
                for (size_t i = 0; i < varTy->structFields.size(); ++i) {
                    if (initializedFields.count(static_cast<int>(i))) continue;
                    const auto& f = varTy->structFields[i];
                    if (f.name == "_vptr") continue;
                    if (!f.type || f.type->isReference()) continue;
                    if (needsDefaultConstruction(f.type)) {
                        Instruction gfp;
                        gfp.opcode = Opcode::GetFieldPtr;
                        gfp.result = nextValueId();
                        gfp.op1    = allocaInst.result;
                        gfp.intImm = static_cast<int64_t>(i);
                        gfp.type   = checker_.context().getReference(f.type);
                        gfp.strImm = varTy->structName;
                        emit(gfp);

                        constructDefaultObject(gfp.result, f.type);
                    }
                }
            } else {
                auto valId = lowerExpr(*decl.initializer);
                auto initTy = checker_.getExprType(decl.initializer.get());
                valId = emitCastIfNeeded(valId, initTy, varTy);

                Instruction storeInst;
                storeInst.opcode = Opcode::Store;
                storeInst.op1    = allocaInst.result;
                storeInst.op2    = valId;
                emit(storeInst);
            }
        } else {
            // Default construction of the record variable
            constructDefaultObject(allocaInst.result, varTy);
        }

        if (varTy->hasNonTrivialDestructor()) {
            ensureDestructor(varTy);
            ValueId dropFlagPtr = createDropFlag(true);
            if (Binding* bound = lookupBindingMut(decl.name)) {
                bound->dropFlag = dropFlagPtr;
            }
            if (!cleanupScopes_.empty()) {
                cleanupScopes_.back().push_back(CleanupItem{
                    .kind = CleanupKind::Destructor,
                    .ptr = allocaInst.result,
                    .type = varTy,
                    .varName = decl.name,
                    .dropFlag = dropFlagPtr,
                });
            }
        }
        return;
    }

    // Enum / Tagged Union variable
    if (varTy && varTy->isEnum()) {
        bool isRegionAlloc = !activeRegionSlots_.empty();
        Instruction allocaInst;
        if (isRegionAlloc) {
            size_t allocAlign = std::max<size_t>(16, varTy->alignment());
            allocaInst.opcode = Opcode::RegionAlloc;
            allocaInst.result = nextValueId();
            allocaInst.type   = varTy;
            allocaInst.op1    = activeRegionSlots_.back();
            allocaInst.intImm = static_cast<int64_t>(varTy->size());
            allocaInst.strImm = std::to_string(allocAlign);
            emit(allocaInst);
        } else {
            allocaInst.opcode = Opcode::Alloca;
            allocaInst.result = nextValueId();
            allocaInst.type   = varTy;
            emit(allocaInst);
        }

        Binding b;
        b.ptr = allocaInst.result;
        b.type = varTy;
        b.isConst = decl.isConst;
        setBinding(decl.name, std::move(b));

        if (decl.initializer) {
            auto valId = lowerExpr(*decl.initializer);
            auto initTy = checker_.getExprType(decl.initializer.get());
            valId = emitCastIfNeeded(valId, initTy, varTy);

            Instruction storeInst;
            storeInst.opcode = Opcode::Store;
            storeInst.op1    = allocaInst.result;
            storeInst.op2    = valId;
            emit(storeInst);
        }

        if (varTy->hasNonTrivialDestructor()) {
            ensureDestructor(varTy);
            ValueId dropFlagPtr = createDropFlag(true);
            if (Binding* bound = lookupBindingMut(decl.name)) {
                bound->dropFlag = dropFlagPtr;
            }
            if (!cleanupScopes_.empty()) {
                cleanupScopes_.back().push_back(CleanupItem{
                    .kind = CleanupKind::Destructor,
                    .ptr = allocaInst.result,
                    .type = varTy,
                    .varName = decl.name,
                    .dropFlag = dropFlagPtr,
                });
            }
        }
        return;
    }

    // Task<T> async handle variable (scope-exit RAII cleanup)
    if (varTy && varTy->isTask()) {
        Instruction allocaInst;
        allocaInst.opcode = Opcode::Alloca;
        allocaInst.result = nextValueId();
        allocaInst.type   = varTy;
        emit(allocaInst);

        if (decl.initializer) {
            auto valId = lowerExpr(*decl.initializer);
            auto initTy = checker_.getExprType(decl.initializer.get());
            valId = emitCastIfNeeded(valId, initTy, varTy);

            Instruction storeInst;
            storeInst.opcode = Opcode::Store;
            storeInst.op1    = allocaInst.result;
            storeInst.op2    = valId;
            emit(storeInst);
        }

        ValueId dropFlagPtr = createDropFlag(decl.initializer != nullptr);
        Binding b;
        b.ptr = allocaInst.result;
        b.type = varTy;
        b.isConst = decl.isConst;
        b.dropFlag = dropFlagPtr;
        setBinding(decl.name, std::move(b));

        if (!cleanupScopes_.empty()) {
            cleanupScopes_.back().push_back(CleanupItem{
                .kind = CleanupKind::TaskFree,
                .ptr = allocaInst.result,
                .type = varTy,
                .varName = decl.name,
                .dropFlag = dropFlagPtr,
            });
        }
        return;
    }

    // Scalar variable
    Instruction allocaInst;
    allocaInst.opcode = Opcode::Alloca;
    allocaInst.result = nextValueId();
    allocaInst.type   = varTy;
    emit(allocaInst);

    Binding b;
    b.ptr = allocaInst.result;
    b.type = varTy;
    b.isConst = decl.isConst;
    setBinding(decl.name, std::move(b));

    if (decl.initializer) {
        auto valId = lowerExpr(*decl.initializer);
        auto initTy = checker_.getExprType(decl.initializer.get());
        valId = emitCastIfNeeded(valId, initTy, varTy);

        Instruction storeInst;
        storeInst.opcode = Opcode::Store;
        storeInst.op1    = allocaInst.result;
        storeInst.op2    = valId;
        emit(storeInst);
    }
}

void IRBuilder::lowerDestructureVarDecl(DestructureVarDeclStmt& stmt) {
    if (!stmt.initializer) return;
    auto tupPtr = getStructPointer(*stmt.initializer);
    auto tupTy = checker_.getExprType(stmt.initializer.get());
    if (tupTy && tupTy->isReference()) tupTy = tupTy->elementType;
    if (!tupTy || !tupTy->isTuple()) return;

    if (stmt.initializer->kind == ExprKind::Identifier) {
        const auto& id = static_cast<const IdentifierExpr&>(*stmt.initializer);
        markVariableMoved(id.name);
    }

    const auto* elemTys = checker_.getDestructureTypes(&stmt);

    for (size_t i = 0; i < stmt.names.size(); ++i) {
        const sema::Type* fieldTy = (i < tupTy->tupleElements.size()) ? tupTy->tupleElements[i] : nullptr;
        const auto* elemTy = (elemTys && i < elemTys->size()) ? (*elemTys)[i] : fieldTy;
        if (!elemTy) continue;
        if (!fieldTy) fieldTy = elemTy;

        Instruction allocaInst;
        allocaInst.opcode = Opcode::Alloca;
        allocaInst.result = nextValueId();
        allocaInst.type   = elemTy;
        emit(allocaInst);

        Instruction gfp;
        gfp.opcode = Opcode::GetFieldPtr;
        gfp.result = nextValueId();
        gfp.op1    = tupPtr;
        gfp.intImm = static_cast<int64_t>(i);
        gfp.type   = fieldTy;
        emit(gfp);

        Instruction loadElem;
        loadElem.opcode = Opcode::Load;
        loadElem.result = nextValueId();
        loadElem.op1    = gfp.result;
        loadElem.type   = fieldTy;
        emit(loadElem);

        ValueId castedVal = emitCastIfNeeded(loadElem.result, fieldTy, elemTy);

        Instruction storeElem;
        storeElem.opcode = Opcode::Store;
        storeElem.op1    = allocaInst.result;
        storeElem.op2    = castedVal;
        emit(storeElem);

        const std::string& bindName = stmt.names[i];
        bool needsCleanup = elemTy->hasNonTrivialDestructor() || elemTy->isTask();
        ValueId dropFlagPtr = InvalidValue;
        if (needsCleanup) {
            ensureDestructor(elemTy);
            dropFlagPtr = (bindName != "_" && !bindName.empty()) ? createDropFlag(true) : InvalidValue;
            if (!cleanupScopes_.empty()) {
                cleanupScopes_.back().push_back(CleanupItem{
                    .kind = elemTy->isTask() ? CleanupKind::TaskFree : CleanupKind::Destructor,
                    .ptr = allocaInst.result,
                    .type = elemTy,
                    .varName = (bindName != "_") ? bindName : std::string{},
                    .dropFlag = dropFlagPtr,
                });
            }
        }

        if (!bindName.empty() && bindName != "_") {
            Binding b;
            b.ptr = allocaInst.result;
            b.type = elemTy;
            b.isConst = stmt.isConst;
            b.dropFlag = dropFlagPtr;
            setBinding(bindName, std::move(b));
        }
    }
}

void IRBuilder::lowerReturn(ReturnStmt& stmt) {
    if (isCurrentFunctionAsync_) {
        if (stmt.value) {
            if (stmt.value->kind == ast::ExprKind::Identifier) {
                const auto& id = static_cast<const ast::IdentifierExpr&>(*stmt.value);
                markVariableMoved(id.name);
            }
            auto val = lowerExpr(*stmt.value);
            auto valTy = checker_.getExprType(stmt.value.get());
            if (currentAsyncUnderlyingRetTy_) {
                val = emitCastIfNeeded(val, valTy, currentAsyncUnderlyingRetTy_);
            }
            if (currentAsyncResultPtr_ != InvalidValue) {
                Instruction storeInst;
                storeInst.opcode = Opcode::Store;
                storeInst.op1    = currentAsyncResultPtr_;
                storeInst.op2    = val;
                emit(storeInst);
            }
        }
        emitCleanupsUpTo(0);
        Instruction retInst;
        retInst.opcode = Opcode::Return;
        retInst.op1    = InvalidValue;
        emit(retInst);
        currentBlock_ = nullptr;
        return;
    }

    Instruction retInst;
    retInst.opcode = Opcode::Return;
    if (stmt.value) {
        if (stmt.value->kind == ast::ExprKind::Identifier) {
            const auto& id = static_cast<const ast::IdentifierExpr&>(*stmt.value);
            markVariableMoved(id.name);
        }
        ValueId val = InvalidValue;
        auto retTy = currentFunction_->returnType;
        if (retTy && retTy->isReference() && !retTy->isPointer()) {
            auto [ptr, _] = getLValuePointer(*stmt.value);
            val = ptr;
        } else {
            val = lowerExpr(*stmt.value);
            auto valTy = checker_.getExprType(stmt.value.get());
            val = emitCastIfNeeded(val, valTy, retTy);
        }
        retInst.op1 = val;
    } else {
        retInst.op1 = InvalidValue;
    }
    // Deterministic RAII cleanup before return
    emitCleanupsUpTo(0);
    emit(retInst);
    currentBlock_ = nullptr;
}

void IRBuilder::lowerIf(IfStmt& stmt) {
    auto condVal = lowerExpr(*stmt.condition);

    auto thenBlock = currentFunction_->createBlock(nextLabel("then"));
    auto elseBlock = stmt.elseBlock ? currentFunction_->createBlock(nextLabel("else")) : nullptr;

    if (elseBlock) {
        // Emit branch to then or else
        Instruction br;
        br.opcode = Opcode::Branch;
        br.op1    = condVal;
        br.label1 = thenBlock->label;
        br.label2 = elseBlock->label;
        emit(br);

        // Lower then branch
        setInsertBlock(thenBlock);
        lowerStmt(*stmt.thenBlock);
        bool thenTerminated = isCurrentBlockTerminated() || currentBlock_ == nullptr;
        auto thenEndBlock = currentBlock_;

        // Lower else branch
        setInsertBlock(elseBlock);
        lowerStmt(*stmt.elseBlock);
        bool elseTerminated = isCurrentBlockTerminated() || currentBlock_ == nullptr;
        auto elseEndBlock = currentBlock_;

        // Skip creating a merge block when both branches terminate.
        if (thenTerminated && elseTerminated) {
            currentBlock_ = nullptr;
            return;
        }

        // At least one branch does not terminate: create mergeBlock
        auto mergeBlock = currentFunction_->createBlock(nextLabel("merge"));

        if (!thenTerminated && thenEndBlock) {
            setInsertBlock(thenEndBlock);
            Instruction jmp;
            jmp.opcode = Opcode::Jump;
            jmp.label1 = mergeBlock->label;
            emit(jmp);
        }

        if (!elseTerminated && elseEndBlock) {
            setInsertBlock(elseEndBlock);
            Instruction jmp;
            jmp.opcode = Opcode::Jump;
            jmp.label1 = mergeBlock->label;
            emit(jmp);
        }

        setInsertBlock(mergeBlock);
    } else {
        // No else block: if condition is false, jump to mergeBlock
        auto mergeBlock = currentFunction_->createBlock(nextLabel("merge"));

        Instruction br;
        br.opcode = Opcode::Branch;
        br.op1    = condVal;
        br.label1 = thenBlock->label;
        br.label2 = mergeBlock->label;
        emit(br);

        // Lower then branch
        setInsertBlock(thenBlock);
        lowerStmt(*stmt.thenBlock);
        bool thenTerminated = isCurrentBlockTerminated() || currentBlock_ == nullptr;
        auto thenEndBlock = currentBlock_;

        if (!thenTerminated && thenEndBlock) {
            setInsertBlock(thenEndBlock);
            Instruction jmp;
            jmp.opcode = Opcode::Jump;
            jmp.label1 = mergeBlock->label;
            emit(jmp);
        }

        setInsertBlock(mergeBlock);
    }
}

void IRBuilder::lowerWhile(WhileStmt& stmt) {
    auto condBlock = currentFunction_->createBlock(nextLabel("while_cond"));
    auto bodyBlock = currentFunction_->createBlock(nextLabel("while_body"));
    auto exitBlock = currentFunction_->createBlock(nextLabel("while_exit"));

    Instruction jmp;
    jmp.opcode = Opcode::Jump;
    jmp.label1 = stmt.isDoWhile ? bodyBlock->label : condBlock->label;
    emit(jmp);

    // Cond
    setInsertBlock(condBlock);
    auto condVal = lowerExpr(*stmt.condition);
    Instruction br;
    br.opcode = Opcode::Branch;
    br.op1    = condVal;
    br.label1 = bodyBlock->label;
    br.label2 = exitBlock->label;
    br.unrollCount = stmt.unrollCount;
    br.vectorizeWidth = stmt.vectorizeWidth;
    br.interleaveCount = stmt.interleaveCount;
    br.vectorizeEnable = stmt.vectorizeEnable;
    emit(br);

    // Body
    setInsertBlock(bodyBlock);
    loopStack_.push_back(LoopTarget{exitBlock->label, condBlock->label, cleanupScopes_.size()});
    lowerStmt(*stmt.body);
    loopStack_.pop_back();

    if (currentBlock_ && !isCurrentBlockTerminated()) {
        Instruction loopJmp;
        loopJmp.opcode = Opcode::Jump;
        loopJmp.label1 = condBlock->label;
        loopJmp.unrollCount = stmt.unrollCount;
        loopJmp.vectorizeWidth = stmt.vectorizeWidth;
        loopJmp.interleaveCount = stmt.interleaveCount;
        loopJmp.vectorizeEnable = stmt.vectorizeEnable;
        emit(loopJmp);
    }

    setInsertBlock(exitBlock);
}

void IRBuilder::lowerFor(ForStmt& stmt) {
    pushScope();

    if (stmt.init) {
        lowerStmt(*stmt.init);
    }

    auto condBlock = currentFunction_->createBlock(nextLabel("for_cond"));
    auto bodyBlock = currentFunction_->createBlock(nextLabel("for_body"));
    auto incBlock  = currentFunction_->createBlock(nextLabel("for_inc"));
    auto exitBlock = currentFunction_->createBlock(nextLabel("for_exit"));

    Instruction jmp;
    jmp.opcode = Opcode::Jump;
    jmp.label1 = condBlock->label;
    emit(jmp);

    // Condition
    setInsertBlock(condBlock);
    if (stmt.condition) {
        auto condVal = lowerExpr(*stmt.condition);
        Instruction br;
        br.opcode = Opcode::Branch;
        br.op1    = condVal;
        br.label1 = bodyBlock->label;
        br.label2 = exitBlock->label;
        br.unrollCount = stmt.unrollCount;
        br.vectorizeWidth = stmt.vectorizeWidth;
        br.interleaveCount = stmt.interleaveCount;
        br.vectorizeEnable = stmt.vectorizeEnable;
        emit(br);
    } else {
        Instruction br;
        br.opcode = Opcode::Jump;
        br.label1 = bodyBlock->label;
        br.unrollCount = stmt.unrollCount;
        br.vectorizeWidth = stmt.vectorizeWidth;
        br.interleaveCount = stmt.interleaveCount;
        br.vectorizeEnable = stmt.vectorizeEnable;
        emit(br);
    }

    // Body
    setInsertBlock(bodyBlock);
    loopStack_.push_back(LoopTarget{exitBlock->label, incBlock->label, cleanupScopes_.size(), false});
    lowerStmt(*stmt.body);
    bool bodyHasBreak = loopStack_.back().hasBreak;
    loopStack_.pop_back();

    if (currentBlock_ && !isCurrentBlockTerminated()) {
        Instruction toInc;
        toInc.opcode = Opcode::Jump;
        toInc.label1 = incBlock->label;
        emit(toInc);
    }

    // Increment
    setInsertBlock(incBlock);
    if (stmt.increment) {
        lowerExpr(*stmt.increment);
    }
    if (currentBlock_ && !isCurrentBlockTerminated()) {
        Instruction toCond;
        toCond.opcode = Opcode::Jump;
        toCond.label1 = condBlock->label;
        toCond.unrollCount = stmt.unrollCount;
        toCond.vectorizeWidth = stmt.vectorizeWidth;
        toCond.interleaveCount = stmt.interleaveCount;
        toCond.vectorizeEnable = stmt.vectorizeEnable;
        emit(toCond);
    }

    if (!stmt.condition && !bodyHasBreak) {
        auto it = std::find_if(currentFunction_->blocks.begin(), currentFunction_->blocks.end(),
                               [&](const std::unique_ptr<BasicBlock>& b) { return b.get() == exitBlock; });
        if (it != currentFunction_->blocks.end()) {
            currentFunction_->blocks.erase(it);
        }
        currentBlock_ = nullptr;
        popScope();
        return;
    }

    setInsertBlock(exitBlock);
    popScope();
}

static void collectReferencedIdentifiers(const ast::Stmt& stmt,
                                         std::unordered_set<std::string>& ids);

static void collectReferencedIdentifiers(const ast::Expr& expr,
                                         std::unordered_set<std::string>& ids) {
    switch (expr.kind) {
        case ast::ExprKind::Identifier: {
            auto& id = static_cast<const ast::IdentifierExpr&>(expr);
            ids.insert(id.name);
            break;
        }
        case ast::ExprKind::Binary: {
            auto& b = static_cast<const ast::BinaryExpr&>(expr);
            if (b.lhs) collectReferencedIdentifiers(*b.lhs, ids);
            if (b.rhs) collectReferencedIdentifiers(*b.rhs, ids);
            break;
        }
        case ast::ExprKind::Unary: {
            auto& u = static_cast<const ast::UnaryExpr&>(expr);
            if (u.operand) collectReferencedIdentifiers(*u.operand, ids);
            break;
        }
        case ast::ExprKind::Assign: {
            auto& a = static_cast<const ast::AssignExpr&>(expr);
            if (a.target) collectReferencedIdentifiers(*a.target, ids);
            if (a.value) collectReferencedIdentifiers(*a.value, ids);
            break;
        }
        case ast::ExprKind::This: {
            ids.insert("__tamarin_uses_this");
            break;
        }
        case ast::ExprKind::Call: {
            auto& c = static_cast<const ast::CallExpr&>(expr);
            if (!c.callee.empty()) ids.insert(c.callee);
            if (c.calleeExpr) collectReferencedIdentifiers(*c.calleeExpr, ids);
            for (const auto& arg : c.args) {
                if (arg) collectReferencedIdentifiers(*arg, ids);
            }
            break;
        }
        case ast::ExprKind::Index: {
            auto& idx = static_cast<const ast::IndexExpr&>(expr);
            if (idx.array) collectReferencedIdentifiers(*idx.array, ids);
            if (idx.index) collectReferencedIdentifiers(*idx.index, ids);
            break;
        }
        case ast::ExprKind::Field: {
            auto& f = static_cast<const ast::FieldExpr&>(expr);
            if (f.object) collectReferencedIdentifiers(*f.object, ids);
            break;
        }
        case ast::ExprKind::Cast: {
            auto& c = static_cast<const ast::CastExpr&>(expr);
            if (c.operand) collectReferencedIdentifiers(*c.operand, ids);
            break;
        }
        case ast::ExprKind::MethodCall: {
            auto& mc = static_cast<const ast::MethodCallExpr&>(expr);
            if (mc.object) collectReferencedIdentifiers(*mc.object, ids);
            for (const auto& arg : mc.args) {
                if (arg) collectReferencedIdentifiers(*arg, ids);
            }
            break;
        }
        case ast::ExprKind::ArrayInit: {
            auto& ai = static_cast<const ast::ArrayInitExpr&>(expr);
            for (const auto& elem : ai.elements) {
                if (elem) collectReferencedIdentifiers(*elem, ids);
            }
            break;
        }
        case ast::ExprKind::CompoundInit: {
            auto& ci = static_cast<const ast::CompoundInitExpr&>(expr);
            for (const auto& f : ci.fields) {
                if (f.value) collectReferencedIdentifiers(*f.value, ids);
            }
            break;
        }
        case ast::ExprKind::Construct: {
            auto& cn = static_cast<const ast::ConstructExpr&>(expr);
            for (const auto& arg : cn.args) {
                if (arg) collectReferencedIdentifiers(*arg, ids);
            }
            break;
        }
        case ast::ExprKind::Match: {
            auto& m = static_cast<const ast::MatchExpr&>(expr);
            if (m.expr) collectReferencedIdentifiers(*m.expr, ids);
            for (const auto& mc : m.cases) {
                if (mc.guard) collectReferencedIdentifiers(*mc.guard, ids);
                if (mc.body) collectReferencedIdentifiers(*mc.body, ids);
            }
            break;
        }
        case ast::ExprKind::Try: {
            auto& tr = static_cast<const ast::TryExpr&>(expr);
            if (tr.operand) collectReferencedIdentifiers(*tr.operand, ids);
            break;
        }
        case ast::ExprKind::Ternary: {
            auto& t = static_cast<const ast::TernaryExpr&>(expr);
            if (t.condition) collectReferencedIdentifiers(*t.condition, ids);
            if (t.thenExpr) collectReferencedIdentifiers(*t.thenExpr, ids);
            if (t.elseExpr) collectReferencedIdentifiers(*t.elseExpr, ids);
            break;
        }
        case ast::ExprKind::Tuple: {
            auto& tup = static_cast<const ast::TupleExpr&>(expr);
            for (const auto& el : tup.elements) {
                if (el) collectReferencedIdentifiers(*el, ids);
            }
            break;
        }
        case ast::ExprKind::TupleIndex: {
            auto& ti = static_cast<const ast::TupleIndexExpr&>(expr);
            if (ti.tuple) collectReferencedIdentifiers(*ti.tuple, ids);
            break;
        }
        case ast::ExprKind::Range: {
            auto& r = static_cast<const ast::RangeExpr&>(expr);
            if (r.start) collectReferencedIdentifiers(*r.start, ids);
            if (r.end) collectReferencedIdentifiers(*r.end, ids);
            break;
        }
        case ast::ExprKind::Await: {
            auto& aw = static_cast<const ast::AwaitExpr&>(expr);
            if (aw.operand) collectReferencedIdentifiers(*aw.operand, ids);
            break;
        }
        case ast::ExprKind::Lambda: {
            auto& lam = static_cast<const ast::LambdaExpr&>(expr);
            if (lam.exprBody) collectReferencedIdentifiers(*lam.exprBody, ids);
            if (lam.blockBody) collectReferencedIdentifiers(*lam.blockBody, ids);
            break;
        }
        default:
            break;
    }
}

static void collectReferencedIdentifiers(const ast::Stmt& stmt,
                                         std::unordered_set<std::string>& ids) {
    switch (stmt.kind) {
        case ast::StmtKind::Expr: {
            auto& e = static_cast<const ast::ExprStmt&>(stmt);
            if (e.expr) collectReferencedIdentifiers(*e.expr, ids);
            break;
        }
        case ast::StmtKind::Block: {
            auto& b = static_cast<const ast::BlockStmt&>(stmt);
            for (const auto& s : b.stmts) {
                if (s) collectReferencedIdentifiers(*s, ids);
            }
            break;
        }
        case ast::StmtKind::If: {
            auto& i = static_cast<const ast::IfStmt&>(stmt);
            if (i.condition) collectReferencedIdentifiers(*i.condition, ids);
            if (i.thenBlock) collectReferencedIdentifiers(*i.thenBlock, ids);
            if (i.elseBlock) collectReferencedIdentifiers(*i.elseBlock, ids);
            break;
        }
        case ast::StmtKind::While: {
            auto& w = static_cast<const ast::WhileStmt&>(stmt);
            if (w.condition) collectReferencedIdentifiers(*w.condition, ids);
            if (w.body) collectReferencedIdentifiers(*w.body, ids);
            break;
        }
        case ast::StmtKind::For: {
            auto& f = static_cast<const ast::ForStmt&>(stmt);
            if (f.init) collectReferencedIdentifiers(*f.init, ids);
            if (f.condition) collectReferencedIdentifiers(*f.condition, ids);
            if (f.increment) collectReferencedIdentifiers(*f.increment, ids);
            if (f.body) collectReferencedIdentifiers(*f.body, ids);
            break;
        }
        case ast::StmtKind::VarDecl: {
            auto& v = static_cast<const ast::VarDeclStmt&>(stmt);
            if (v.initializer) collectReferencedIdentifiers(*v.initializer, ids);
            break;
        }
        case ast::StmtKind::DestructureVarDecl: {
            auto& dv = static_cast<const ast::DestructureVarDeclStmt&>(stmt);
            if (dv.initializer) collectReferencedIdentifiers(*dv.initializer, ids);
            break;
        }
        case ast::StmtKind::Switch: {
            auto& sw = static_cast<const ast::SwitchStmt&>(stmt);
            if (sw.condition) collectReferencedIdentifiers(*sw.condition, ids);
            for (const auto& cc : sw.cases) {
                if (cc.value) collectReferencedIdentifiers(*cc.value, ids);
                for (const auto& s : cc.body) {
                    if (s) collectReferencedIdentifiers(*s, ids);
                }
            }
            break;
        }
        case ast::StmtKind::Return: {
            auto& r = static_cast<const ast::ReturnStmt&>(stmt);
            if (r.value) collectReferencedIdentifiers(*r.value, ids);
            break;
        }
        case ast::StmtKind::ParallelFor: {
            auto& pf = static_cast<const ast::ParallelForStmt&>(stmt);
            if (pf.init) collectReferencedIdentifiers(*pf.init, ids);
            if (pf.condition) collectReferencedIdentifiers(*pf.condition, ids);
            if (pf.increment) collectReferencedIdentifiers(*pf.increment, ids);
            if (pf.body) collectReferencedIdentifiers(*pf.body, ids);
            break;
        }
        case ast::StmtKind::TaskScope: {
            auto& ts = static_cast<const ast::TaskScopeStmt&>(stmt);
            if (ts.body) collectReferencedIdentifiers(*ts.body, ids);
            break;
        }
        case ast::StmtKind::Spawn: {
            auto& sp = static_cast<const ast::SpawnStmt&>(stmt);
            if (sp.body) collectReferencedIdentifiers(*sp.body, ids);
            break;
        }
        case ast::StmtKind::Match: {
            auto& m = static_cast<const ast::MatchStmt&>(stmt);
            if (m.expr) collectReferencedIdentifiers(*m.expr, ids);
            for (const auto& mc : m.cases) {
                if (mc.guard) collectReferencedIdentifiers(*mc.guard, ids);
                if (mc.body) collectReferencedIdentifiers(*mc.body, ids);
            }
            break;
        }
        case ast::StmtKind::Region: {
            auto& r = static_cast<const ast::RegionStmt&>(stmt);
            if (r.capacityExpr) collectReferencedIdentifiers(*r.capacityExpr, ids);
            if (r.body) collectReferencedIdentifiers(*r.body, ids);
            break;
        }
        case ast::StmtKind::Defer: {
            auto& df = static_cast<const ast::DeferStmt&>(stmt);
            if (df.body) collectReferencedIdentifiers(*df.body, ids);
            break;
        }
        case ast::StmtKind::Select: {
            auto& sel = static_cast<const ast::SelectStmt&>(stmt);
            for (const auto& sc : sel.cases) {
                if (sc.condition) collectReferencedIdentifiers(*sc.condition, ids);
                for (const auto& s : sc.body) {
                    if (s) collectReferencedIdentifiers(*s, ids);
                }
            }
            for (const auto& s : sel.defaultBody) {
                if (s) collectReferencedIdentifiers(*s, ids);
            }
            break;
        }
        default:
            break;
    }
}

void IRBuilder::lowerParallelFor(ParallelForStmt& stmt) {
    if (!currentBlock_ || isCurrentBlockTerminated()) return;

    auto i64Ty = checker_.context().getI64();

    // Identify induction variable and loop start.
    std::string indVarName = "i";
    const sema::Type* indVarType = checker_.context().getI32();
    ValueId startVal = emitIntConstant(0, i64Ty);
    if (stmt.init) {
        if (stmt.init->kind == StmtKind::VarDecl) {
            auto& vd = static_cast<VarDeclStmt&>(*stmt.init);
            indVarName = vd.name;
            if (vd.type) {
                indVarType = checker_.resolveType(*vd.type);
            }
            if (vd.initializer) {
                startVal = lowerExpr(*vd.initializer);
                startVal = emitCastIfNeeded(startVal, checker_.getExprType(vd.initializer.get()), i64Ty);
            }
        } else if (stmt.init->kind == StmtKind::Expr) {
            auto& es = static_cast<ExprStmt&>(*stmt.init);
            if (es.expr && es.expr->kind == ExprKind::Assign) {
                auto& ae = static_cast<AssignExpr&>(*es.expr);
                if (ae.target && ae.target->kind == ExprKind::Identifier) {
                    indVarName = static_cast<IdentifierExpr&>(*ae.target).name;
                    if (const auto* b = lookupBinding(indVarName); b && b->type) {
                        indVarType = b->type;
                    }
                }
                if (ae.value) {
                    startVal = lowerExpr(*ae.value);
                    startVal = emitCastIfNeeded(startVal, checker_.getExprType(ae.value.get()), i64Ty);
                }
            } else if (es.expr) {
                startVal = lowerExpr(*es.expr);
                startVal = emitCastIfNeeded(startVal, checker_.getExprType(es.expr.get()), i64Ty);
            }
        }
    }

    ValueId endVal = emitIntConstant(0, i64Ty);
    bool isDescendingCond = false;
    if (stmt.condition) {
        if (stmt.condition->kind == ExprKind::Binary) {
            auto& bin = static_cast<BinaryExpr&>(*stmt.condition);
            endVal = lowerExpr(*bin.rhs);
            endVal = emitCastIfNeeded(endVal, checker_.getExprType(bin.rhs.get()), i64Ty);
            if (bin.op == BinaryOp::LtEq) {
                Instruction addOne;
                addOne.opcode = Opcode::Add;
                addOne.result = nextValueId();
                addOne.op1    = endVal;
                addOne.op2    = emitIntConstant(1, i64Ty);
                addOne.type   = i64Ty;
                emit(addOne);
                endVal = addOne.result;
            } else if (bin.op == BinaryOp::Gt) {
                isDescendingCond = true;
            } else if (bin.op == BinaryOp::GtEq) {
                isDescendingCond = true;
                Instruction subOne;
                subOne.opcode = Opcode::Sub;
                subOne.result = nextValueId();
                subOne.op1    = endVal;
                subOne.op2    = emitIntConstant(1, i64Ty);
                subOne.type   = i64Ty;
                emit(subOne);
                endVal = subOne.result;
            }
        } else {
            endVal = lowerExpr(*stmt.condition);
            endVal = emitCastIfNeeded(endVal, checker_.getExprType(stmt.condition.get()), i64Ty);
        }
    }

    // Extract step increment
    bool hasConstStep = true;
    int64_t constStep = 1;
    ValueId stepVal = InvalidValue;
    if (stmt.increment) {
        if (stmt.increment->kind == ExprKind::Unary) {
            auto& un = static_cast<UnaryExpr&>(*stmt.increment);
            if (un.op == UnaryOp::PreDec || un.op == UnaryOp::PostDec) {
                constStep = -1;
            } else {
                constStep = 1;
            }
        } else if (stmt.increment->kind == ExprKind::Assign) {
            auto& ae = static_cast<AssignExpr&>(*stmt.increment);
            auto negateStep = [&](ValueId v) -> ValueId {
                Instruction neg;
                neg.opcode = Opcode::Sub;
                neg.result = nextValueId();
                neg.op1    = emitIntConstant(0, i64Ty);
                neg.op2    = v;
                neg.type   = i64Ty;
                emit(neg);
                return neg.result;
            };
            if (ae.op == AssignOp::AddAssign && ae.value) {
                auto eval = checker_.evalIntConstExpr(*ae.value);
                if (eval.isConst && !eval.overflow && !eval.divByZero) {
                    constStep = eval.value;
                } else {
                    hasConstStep = false;
                    ValueId v = lowerExpr(*ae.value);
                    stepVal = emitCastIfNeeded(v, checker_.getExprType(ae.value.get()), i64Ty);
                }
            } else if (ae.op == AssignOp::SubAssign && ae.value) {
                auto eval = checker_.evalIntConstExpr(*ae.value);
                if (eval.isConst && !eval.overflow && !eval.divByZero) {
                    constStep = -eval.value;
                } else {
                    hasConstStep = false;
                    ValueId v = lowerExpr(*ae.value);
                    v = emitCastIfNeeded(v, checker_.getExprType(ae.value.get()), i64Ty);
                    stepVal = negateStep(v);
                }
            } else if (ae.op == AssignOp::Assign && ae.value && ae.value->kind == ExprKind::Binary) {
                auto& b = static_cast<BinaryExpr&>(*ae.value);
                const Expr* stepExpr = nullptr;
                bool negate = false;
                if (b.op == BinaryOp::Add) {
                    if (b.lhs && b.lhs->kind == ExprKind::Identifier &&
                        static_cast<IdentifierExpr&>(*b.lhs).name == indVarName) {
                        stepExpr = b.rhs.get();
                    } else if (b.rhs && b.rhs->kind == ExprKind::Identifier &&
                               static_cast<IdentifierExpr&>(*b.rhs).name == indVarName) {
                        stepExpr = b.lhs.get();
                    }
                } else if (b.op == BinaryOp::Sub && b.lhs && b.lhs->kind == ExprKind::Identifier &&
                           static_cast<IdentifierExpr&>(*b.lhs).name == indVarName) {
                    stepExpr = b.rhs.get();
                    negate = true;
                }
                if (stepExpr) {
                    auto eval = checker_.evalIntConstExpr(*stepExpr);
                    if (eval.isConst && !eval.overflow && !eval.divByZero) {
                        constStep = negate ? -eval.value : eval.value;
                    } else {
                        hasConstStep = false;
                        ValueId v = lowerExpr(*const_cast<Expr*>(stepExpr));
                        v = emitCastIfNeeded(v, checker_.getExprType(stepExpr), i64Ty);
                        stepVal = negate ? negateStep(v) : v;
                    }
                }
            }
        }
    }
    if (hasConstStep) {
        stepVal = emitIntConstant(constStep, i64Ty);
    }

    const bool useDirectCanonical = (hasConstStep && constStep == 1 && !isDescendingCond);
    ValueId pforStartVal = startVal;
    ValueId pforEndVal = endVal;
    ValueId origStartSlot = InvalidValue;
    ValueId origStepSlot = InvalidValue;

    if (!useDirectCanonical) {
        // Normalize iteration space to [0, tripCount) and reconstruct indVar = start + k * step
        Instruction sSlot;
        sSlot.opcode = Opcode::Alloca;
        sSlot.result = nextValueId();
        sSlot.type   = i64Ty;
        emit(sSlot);
        origStartSlot = sSlot.result;

        Instruction stStart;
        stStart.opcode = Opcode::Store;
        stStart.op1    = origStartSlot;
        stStart.op2    = startVal;
        emit(stStart);

        Instruction stSlot;
        stSlot.opcode = Opcode::Alloca;
        stSlot.result = nextValueId();
        stSlot.type   = i64Ty;
        emit(stSlot);
        origStepSlot = stSlot.result;

        Instruction stStep;
        stStep.opcode = Opcode::Store;
        stStep.op1    = origStepSlot;
        stStep.op2    = stepVal;
        emit(stStep);

        bool descending = isDescendingCond || (hasConstStep && constStep < 0);
        Instruction tripSlot;
        tripSlot.opcode = Opcode::Alloca;
        tripSlot.result = nextValueId();
        tripSlot.type   = i64Ty;
        emit(tripSlot);

        Instruction stZero;
        stZero.opcode = Opcode::Store;
        stZero.op1    = tripSlot.result;
        stZero.op2    = emitIntConstant(0, i64Ty);
        emit(stZero);

        ValueId diffVal = InvalidValue;
        ValueId absStep = stepVal;
        if (descending) {
            Instruction diff;
            diff.opcode = Opcode::Sub;
            diff.result = nextValueId();
            diff.op1    = startVal;
            diff.op2    = endVal;
            diff.type   = i64Ty;
            emit(diff);
            diffVal = diff.result;

            Instruction negS;
            negS.opcode = Opcode::Sub;
            negS.result = nextValueId();
            negS.op1    = emitIntConstant(0, i64Ty);
            negS.op2    = stepVal;
            negS.type   = i64Ty;
            emit(negS);
            absStep = negS.result;
        } else {
            Instruction diff;
            diff.opcode = Opcode::Sub;
            diff.result = nextValueId();
            diff.op1    = endVal;
            diff.op2    = startVal;
            diff.type   = i64Ty;
            emit(diff);
            diffVal = diff.result;
        }

        Instruction cmpPos;
        cmpPos.opcode = Opcode::ICmpSGt;
        cmpPos.result = nextValueId();
        cmpPos.op1    = diffVal;
        cmpPos.op2    = emitIntConstant(0, i64Ty);
        cmpPos.type   = checker_.context().getBool();
        emit(cmpPos);

        Instruction stepPos;
        stepPos.opcode = Opcode::ICmpSGt;
        stepPos.result = nextValueId();
        stepPos.op1    = absStep;
        stepPos.op2    = emitIntConstant(0, i64Ty);
        stepPos.type   = checker_.context().getBool();
        emit(stepPos);

        Instruction bothOk;
        bothOk.opcode = Opcode::And;
        bothOk.result = nextValueId();
        bothOk.op1    = cmpPos.result;
        bothOk.op2    = stepPos.result;
        bothOk.type   = checker_.context().getBool();
        emit(bothOk);

        auto tripCalcBlk = currentFunction_->createBlock(nextLabel("pfor_trip_calc"));
        auto tripDoneBlk = currentFunction_->createBlock(nextLabel("pfor_trip_done"));

        Instruction brTrip;
        brTrip.opcode = Opcode::Branch;
        brTrip.op1    = bothOk.result;
        brTrip.label1 = tripCalcBlk->label;
        brTrip.label2 = tripDoneBlk->label;
        emit(brTrip);

        setInsertBlock(tripCalcBlk);
        Instruction addStepMinus1;
        addStepMinus1.opcode = Opcode::Add;
        addStepMinus1.result = nextValueId();
        addStepMinus1.op1    = diffVal;
        addStepMinus1.op2    = absStep;
        addStepMinus1.type   = i64Ty;
        emit(addStepMinus1);

        Instruction subOne;
        subOne.opcode = Opcode::Sub;
        subOne.result = nextValueId();
        subOne.op1    = addStepMinus1.result;
        subOne.op2    = emitIntConstant(1, i64Ty);
        subOne.type   = i64Ty;
        emit(subOne);

        Instruction divTrip;
        divTrip.opcode = Opcode::SDiv;
        divTrip.result = nextValueId();
        divTrip.op1    = subOne.result;
        divTrip.op2    = absStep;
        divTrip.type   = i64Ty;
        emit(divTrip);

        Instruction stTrip;
        stTrip.opcode = Opcode::Store;
        stTrip.op1    = tripSlot.result;
        stTrip.op2    = divTrip.result;
        emit(stTrip);

        Instruction jmpDone;
        jmpDone.opcode = Opcode::Jump;
        jmpDone.label1 = tripDoneBlk->label;
        emit(jmpDone);

        setInsertBlock(tripDoneBlk);
        Instruction loadTrip;
        loadTrip.opcode = Opcode::Load;
        loadTrip.result = nextValueId();
        loadTrip.op1    = tripSlot.result;
        loadTrip.type   = i64Ty;
        emit(loadTrip);

        pforStartVal = emitIntConstant(0, i64Ty);
        pforEndVal = loadTrip.result;
    }

    ValueId grainVal = emitIntConstant(0, i64Ty);
    if (stmt.grainSize) {
        grainVal = lowerExpr(*stmt.grainSize);
        grainVal = emitCastIfNeeded(grainVal, checker_.getExprType(stmt.grainSize.get()), i64Ty);
    }

    // Collect outer identifiers referenced by the loop body and reductions.
    std::unordered_set<std::string> refIds;
    if (stmt.body) {
        collectReferencedIdentifiers(*stmt.body, refIds);
    }

    std::unordered_map<std::string, ast::ReductionOp> redMap;
    for (const auto& r : stmt.reductions) {
        redMap[r.varName] = r.op;
        refIds.insert(r.varName);
    }

    std::vector<std::string> capturedNames;
    std::vector<Binding> capturedBindings;
    for (const auto& name : refIds) {
        if (name == indVarName) continue;
        const Binding* b = lookupBinding(name);
        if (b) {
            capturedNames.push_back(name);
            capturedBindings.push_back(*b);
        }
    }

    // Pack outer variable pointers (plus start/step slots when normalized) into ctx for the worker.
    const size_t extraCtxSlots = useDirectCanonical ? 0 : 2;
    const size_t totalCtxSlots = capturedNames.size() + extraCtxSlots;
    ValueId ctxVal = InvalidValue;
    auto ptrTy = checker_.context().getReference(checker_.context().getI8());
    if (totalCtxSlots > 0) {
        Instruction allocaCtx;
        allocaCtx.opcode = Opcode::Alloca;
        allocaCtx.result = nextValueId();
        allocaCtx.type   = checker_.context().getArray(ptrTy, static_cast<int64_t>(totalCtxSlots));
        emit(allocaCtx);
        ctxVal = allocaCtx.result;

        auto storeCtxSlot = [&](size_t idx, ValueId valPtr) {
            Instruction gepPtr;
            gepPtr.opcode = Opcode::GetArrayElemPtr;
            gepPtr.result = nextValueId();
            gepPtr.op1    = allocaCtx.result;
            gepPtr.op2    = emitIntConstant(static_cast<int64_t>(idx), i64Ty);
            gepPtr.type   = ptrTy;
            emit(gepPtr);

            Instruction storePtr;
            storePtr.opcode = Opcode::Store;
            storePtr.op1    = gepPtr.result;
            storePtr.op2    = valPtr;
            emit(storePtr);
        };

        for (size_t k = 0; k < capturedNames.size(); ++k) {
            storeCtxSlot(k, capturedBindings[k].ptr);
        }
        if (!useDirectCanonical) {
            storeCtxSlot(capturedNames.size(), origStartSlot);
            storeCtxSlot(capturedNames.size() + 1, origStepSlot);
        }
    }

    // Lower the outlined chunk worker inside OutlinedFunctionScope to isolate parent state.
    std::string workerName = nextLabel("__tamarin_pfor_worker");
    auto workerFn = currentModule_->createFunction(workerName, checker_.context().getVoid());
    ValueId pStart = nextValueId();
    ValueId pEnd   = nextValueId();
    ValueId pCtx   = nextValueId();
    workerFn->params.push_back(IRParam{"chunk_start", i64Ty, pStart});
    workerFn->params.push_back(IRParam{"chunk_end", i64Ty, pEnd});
    workerFn->params.push_back(IRParam{"ctx", ptrTy, pCtx});

    {
        OutlinedFunctionScope workerScope(*this);
        currentFunction_ = workerFn;
        auto entryBlock = workerFn->createBlock("entry");
        setInsertBlock(entryBlock);
        pushScope();

        struct WorkerReduction {
            ValueId outerPtr;
            ValueId localPtr;
            const sema::Type* type;
            ast::ReductionOp op;
        };
        std::vector<WorkerReduction> workerReductions;

        auto emitIdentityVal = [&](ast::ReductionOp op, const sema::Type* ty) -> ValueId {
            bool isF = ty && ty->isFloat();
            switch (op) {
                case ast::ReductionOp::Add:
                case ast::ReductionOp::BitOr:
                case ast::ReductionOp::BitXor:
                    return isF ? emitFloatConstant(0.0, ty) : emitIntConstant(0, ty);
                case ast::ReductionOp::Mul:
                    return isF ? emitFloatConstant(1.0, ty) : emitIntConstant(1, ty);
                case ast::ReductionOp::BitAnd:
                    return emitIntConstant(-1, ty);
                case ast::ReductionOp::Min: {
                    if (isF) return emitFloatConstant(std::numeric_limits<double>::infinity(), ty);
                    if (ty && ty->isUnsignedInteger()) return emitIntConstant(-1, ty);
                    int64_t maxVal = (ty && ty->kind == sema::TypeKind::I32) ? INT32_MAX : INT64_MAX;
                    return emitIntConstant(maxVal, ty);
                }
                case ast::ReductionOp::Max: {
                    if (isF) return emitFloatConstant(-std::numeric_limits<double>::infinity(), ty);
                    if (ty && ty->isUnsignedInteger()) return emitIntConstant(0, ty);
                    int64_t minVal = (ty && ty->kind == sema::TypeKind::I32) ? INT32_MIN : INT64_MIN;
                    return emitIntConstant(minVal, ty);
                }
            }
            return emitIntConstant(0, ty);
        };

        auto loadCtxSlot = [&](size_t idx, const sema::Type* outTy = nullptr) -> ValueId {
            Instruction gepPtr;
            gepPtr.opcode = Opcode::GetArrayElemPtr;
            gepPtr.result = nextValueId();
            gepPtr.op1    = pCtx;
            gepPtr.op2    = emitIntConstant(static_cast<int64_t>(idx), i64Ty);
            gepPtr.type   = ptrTy;
            emit(gepPtr);

            Instruction loadPtr;
            loadPtr.opcode = Opcode::Load;
            loadPtr.result = nextValueId();
            loadPtr.op1    = gepPtr.result;
            loadPtr.type   = outTy ? outTy : ptrTy;
            emit(loadPtr);
            return loadPtr.result;
        };

        // Unpack context in worker
        for (size_t k = 0; k < capturedNames.size(); ++k) {
            const sema::Type* capTy = capturedBindings[k].type;
            const sema::Type* slotPtrTy =
                (capTy && capTy->isArray()) ? checker_.context().getReference(capTy) : ptrTy;
            ValueId outerPtr = loadCtxSlot(k, slotPtrTy);

            auto itRed = redMap.find(capturedNames[k]);
            if (itRed != redMap.end()) {
                auto redValTy = capturedBindings[k].type;
                Instruction allocaRed;
                allocaRed.opcode = Opcode::Alloca;
                allocaRed.result = nextValueId();
                allocaRed.type   = redValTy;
                emit(allocaRed);

                ValueId idVal = emitIdentityVal(itRed->second, redValTy);
                Instruction storeInit;
                storeInit.opcode = Opcode::Store;
                storeInit.op1    = allocaRed.result;
                storeInit.op2    = idVal;
                emit(storeInit);

                Binding b;
                b.ptr     = allocaRed.result;
                b.type    = redValTy;
                b.isConst = false;
                setBinding(capturedNames[k], std::move(b));

                workerReductions.push_back({outerPtr, allocaRed.result, redValTy, itRed->second});
            } else {
                Binding b;
                b.ptr = outerPtr;
                b.type = capturedBindings[k].type;
                b.isConst = capturedBindings[k].isConst;
                b.isParameter = capturedBindings[k].isParameter;
                b.constantArrayLen = capturedBindings[k].constantArrayLen;
                if (capturedBindings[k].constantArrayLen >= 0) {
                    b.arrayLenValueId = emitIntConstant(capturedBindings[k].constantArrayLen, i64Ty);
                } else if (capturedBindings[k].type && capturedBindings[k].type->isArray() && capturedBindings[k].type->arraySize > 0) {
                    b.arrayLenValueId = emitIntConstant(capturedBindings[k].type->arraySize, i64Ty);
                }
                setBinding(capturedNames[k], std::move(b));
            }
        }

        ValueId workerOrigStart = InvalidValue;
        ValueId workerOrigStep  = InvalidValue;
        if (!useDirectCanonical) {
            ValueId sPtr = loadCtxSlot(capturedNames.size());
            ValueId stPtr = loadCtxSlot(capturedNames.size() + 1);
            Instruction ldS; ldS.opcode = Opcode::Load; ldS.result = nextValueId(); ldS.op1 = sPtr; ldS.type = i64Ty; emit(ldS);
            Instruction ldSt; ldSt.opcode = Opcode::Load; ldSt.result = nextValueId(); ldSt.op1 = stPtr; ldSt.type = i64Ty; emit(ldSt);
            workerOrigStart = ldS.result;
            workerOrigStep  = ldSt.result;
        }

        // Allocate loop index (direct or normalized k)
        const sema::Type* loopIdxTy = useDirectCanonical ? indVarType : i64Ty;
        Instruction allocaLoopIdx;
        allocaLoopIdx.opcode = Opcode::Alloca;
        allocaLoopIdx.result = nextValueId();
        allocaLoopIdx.type   = loopIdxTy;
        emit(allocaLoopIdx);

        ValueId initLoopVal = emitCastIfNeeded(pStart, i64Ty, loopIdxTy);
        Instruction storeInit;
        storeInit.opcode = Opcode::Store;
        storeInit.op1    = allocaLoopIdx.result;
        storeInit.op2    = initLoopVal;
        emit(storeInit);

        ValueId userIndAlloca = allocaLoopIdx.result;
        if (!useDirectCanonical) {
            Instruction allocaUser;
            allocaUser.opcode = Opcode::Alloca;
            allocaUser.result = nextValueId();
            allocaUser.type   = indVarType;
            emit(allocaUser);
            userIndAlloca = allocaUser.result;
        }

        Binding indBinding;
        indBinding.ptr = userIndAlloca;
        indBinding.type = indVarType;
        setBinding(indVarName, std::move(indBinding));

        // Canonical loop inside worker
        auto condBlock = workerFn->createBlock("pfor_cond");
        auto bodyBlock = workerFn->createBlock("pfor_body");
        auto incBlock  = workerFn->createBlock("pfor_inc");
        auto exitBlock = workerFn->createBlock("pfor_exit");

        Instruction toCond;
        toCond.opcode = Opcode::Jump;
        toCond.label1 = condBlock->label;
        emit(toCond);

        // Condition
        setInsertBlock(condBlock);
        Instruction loadI;
        loadI.opcode = Opcode::Load;
        loadI.result = nextValueId();
        loadI.op1    = allocaLoopIdx.result;
        loadI.type   = loopIdxTy;
        emit(loadI);

        ValueId loadI64 = emitCastIfNeeded(loadI.result, loopIdxTy, i64Ty);

        Instruction cmp;
        cmp.opcode = Opcode::ICmpSLt;
        cmp.result = nextValueId();
        cmp.op1    = loadI64;
        cmp.op2    = pEnd;
        cmp.type   = checker_.context().getBool();
        emit(cmp);

        Instruction br;
        br.opcode = Opcode::Branch;
        br.op1    = cmp.result;
        br.label1 = bodyBlock->label;
        br.label2 = exitBlock->label;
        br.unrollCount = stmt.unrollCount;
        br.vectorizeWidth = stmt.vectorizeWidth;
        br.interleaveCount = stmt.interleaveCount;
        br.vectorizeEnable = stmt.vectorizeEnable;
        emit(br);

        // Body
        setInsertBlock(bodyBlock);
        if (!useDirectCanonical) {
            Instruction loadK;
            loadK.opcode = Opcode::Load;
            loadK.result = nextValueId();
            loadK.op1    = allocaLoopIdx.result;
            loadK.type   = i64Ty;
            emit(loadK);

            Instruction mulStep;
            mulStep.opcode = Opcode::Mul;
            mulStep.result = nextValueId();
            mulStep.op1    = loadK.result;
            mulStep.op2    = workerOrigStep;
            mulStep.type   = i64Ty;
            emit(mulStep);

            Instruction addStart;
            addStart.opcode = Opcode::Add;
            addStart.result = nextValueId();
            addStart.op1    = workerOrigStart;
            addStart.op2    = mulStep.result;
            addStart.type   = i64Ty;
            emit(addStart);

            ValueId userVal = emitCastIfNeeded(addStart.result, i64Ty, indVarType);
            Instruction stUser;
            stUser.opcode = Opcode::Store;
            stUser.op1    = userIndAlloca;
            stUser.op2    = userVal;
            emit(stUser);
        }

        loopStack_.push_back(LoopTarget{exitBlock->label, incBlock->label, cleanupScopes_.size(), false});
        if (stmt.body) {
            lowerStmt(*stmt.body);
        }
        loopStack_.pop_back();

        if (currentBlock_ && !isCurrentBlockTerminated()) {
            Instruction toInc;
            toInc.opcode = Opcode::Jump;
            toInc.label1 = incBlock->label;
            emit(toInc);
        }

        // Increment
        setInsertBlock(incBlock);
        Instruction loadInc;
        loadInc.opcode = Opcode::Load;
        loadInc.result = nextValueId();
        loadInc.op1    = allocaLoopIdx.result;
        loadInc.type   = loopIdxTy;
        emit(loadInc);

        Instruction addInc;
        addInc.opcode = Opcode::Add;
        addInc.result = nextValueId();
        addInc.op1    = loadInc.result;
        addInc.op2    = emitIntConstant(1, loopIdxTy);
        addInc.type   = loopIdxTy;
        emit(addInc);

        Instruction storeInc;
        storeInc.opcode = Opcode::Store;
        storeInc.op1    = allocaLoopIdx.result;
        storeInc.op2    = addInc.result;
        emit(storeInc);

        Instruction loopBack;
        loopBack.opcode = Opcode::Jump;
        loopBack.label1 = condBlock->label;
        loopBack.unrollCount = stmt.unrollCount;
        loopBack.vectorizeWidth = stmt.vectorizeWidth;
        loopBack.interleaveCount = stmt.interleaveCount;
        loopBack.vectorizeEnable = stmt.vectorizeEnable;
        emit(loopBack);

        // Exit
        setInsertBlock(exitBlock);

        for (const auto& wr : workerReductions) {
            Instruction loadLocal;
            loadLocal.opcode = Opcode::Load;
            loadLocal.result = nextValueId();
            loadLocal.op1    = wr.localPtr;
            loadLocal.type   = wr.type;
            emit(loadLocal);

            if (wr.op == ast::ReductionOp::Mul) {
                bool isF = wr.type && wr.type->isFloat();
                const sema::Type* intBitTy = isF
                    ? (wr.type->bitWidth() == 32 ? checker_.context().getI32() : checker_.context().getI64())
                    : wr.type;
                ValueId bitsScratch = InvalidValue;
                if (isF) {
                    Instruction slot;
                    slot.opcode = Opcode::Alloca;
                    slot.result = nextValueId();
                    slot.type   = intBitTy;
                    emit(slot);
                    bitsScratch = slot.result;
                }

                auto casLoop = workerFn->createBlock("pfor_mul_cas");
                auto casCont = workerFn->createBlock("pfor_mul_cont");
                Instruction toCas;
                toCas.opcode = Opcode::Jump;
                toCas.label1 = casLoop->label;
                emit(toCas);

                setInsertBlock(casLoop);
                Instruction curLoad;
                curLoad.opcode = Opcode::AtomicLoad;
                curLoad.result = nextValueId();
                curLoad.op1    = wr.outerPtr;
                curLoad.type   = intBitTy;
                emit(curLoad);

                ValueId curValForMul = curLoad.result;
                if (isF) {
                    Instruction stBits;
                    stBits.opcode = Opcode::Store;
                    stBits.op1 = bitsScratch;
                    stBits.op2 = curLoad.result;
                    emit(stBits);

                    Instruction ldFlt;
                    ldFlt.opcode = Opcode::Load;
                    ldFlt.result = nextValueId();
                    ldFlt.op1 = bitsScratch;
                    ldFlt.type = wr.type;
                    emit(ldFlt);
                    curValForMul = ldFlt.result;
                }

                Instruction mulInst;
                mulInst.opcode = isF ? Opcode::FMul : Opcode::Mul;
                mulInst.result = nextValueId();
                mulInst.op1    = curValForMul;
                mulInst.op2    = loadLocal.result;
                mulInst.type   = wr.type;
                emit(mulInst);

                ValueId desBitsVal = mulInst.result;
                if (isF) {
                    Instruction stFlt;
                    stFlt.opcode = Opcode::Store;
                    stFlt.op1 = bitsScratch;
                    stFlt.op2 = mulInst.result;
                    emit(stFlt);

                    Instruction ldBits;
                    ldBits.opcode = Opcode::Load;
                    ldBits.result = nextValueId();
                    ldBits.op1 = bitsScratch;
                    ldBits.type = intBitTy;
                    emit(ldBits);
                    desBitsVal = ldBits.result;
                }

                Instruction cmpx;
                cmpx.opcode = Opcode::AtomicCmpXchg;
                cmpx.result = nextValueId();
                cmpx.op1    = wr.outerPtr;
                cmpx.op2    = curLoad.result;
                cmpx.op3    = desBitsVal;
                cmpx.type   = checker_.context().getBool();
                emit(cmpx);

                Instruction brCas;
                brCas.opcode = Opcode::Branch;
                brCas.op1    = cmpx.result;
                brCas.label1 = casCont->label;
                brCas.label2 = casLoop->label;
                emit(brCas);

                setInsertBlock(casCont);
                continue;
            }

            int64_t rmwOp = 0;
            switch (wr.op) {
                case ast::ReductionOp::Add:    rmwOp = 0; break;
                case ast::ReductionOp::Min:    rmwOp = 3; break;
                case ast::ReductionOp::Max:    rmwOp = 4; break;
                case ast::ReductionOp::BitAnd: rmwOp = 5; break;
                case ast::ReductionOp::BitOr:  rmwOp = 6; break;
                case ast::ReductionOp::BitXor: rmwOp = 7; break;
                default:                       rmwOp = 0; break;
            }

            Instruction atomRmw;
            atomRmw.opcode = Opcode::AtomicRMW;
            atomRmw.result = InvalidValue;
            atomRmw.op1    = wr.outerPtr;
            atomRmw.op2    = loadLocal.result;
            atomRmw.type   = wr.type;
            atomRmw.intImm = rmwOp;
            emit(atomRmw);
        }

        Instruction ret;
        ret.opcode = Opcode::Return;
        emit(ret);

        popScope();
    }

    Instruction pfor;
    pfor.opcode = Opcode::ParallelFor;
    pfor.op1    = pforStartVal;
    pfor.op2    = pforEndVal;
    pfor.op3    = grainVal;
    if (ctxVal != InvalidValue) {
        pfor.callArgs.push_back(ctxVal);
    }
    pfor.strImm = workerName;
    emit(pfor);
}

void IRBuilder::lowerTaskScope(TaskScopeStmt& stmt) {
    if (!currentBlock_ || isCurrentBlockTerminated()) return;

    pushScope();

    Instruction beginInst;
    beginInst.opcode = Opcode::TaskScopeBegin;
    beginInst.result = nextValueId();
    beginInst.type   = checker_.context().getI64();
    emit(beginInst);

    cleanupScopes_.back().push_back(CleanupItem{
        .kind = CleanupKind::TaskScopeEnd,
        .ptr  = beginInst.result,
    });

    taskScopeStack_.push_back(beginInst.result);

    if (stmt.body) {
        lowerBlock(*stmt.body);
    }

    taskScopeStack_.pop_back();
    popScope();
}

void IRBuilder::lowerSpawn(SpawnStmt& stmt) {
    if (!currentBlock_ || isCurrentBlockTerminated()) return;
    ValueId scopeHandle = !taskScopeStack_.empty() ? taskScopeStack_.back() : InvalidValue;

    // Collect captured identifiers
    std::unordered_set<std::string> refIds;
    if (stmt.body) {
        collectReferencedIdentifiers(*stmt.body, refIds);
    }

    std::vector<std::string> capturedNames;
    std::vector<Binding> capturedBindings;
    for (const auto& name : refIds) {
        const Binding* b = lookupBinding(name);
        if (b) {
            capturedNames.push_back(name);
            capturedBindings.push_back(*b);
        }
    }

    ValueId ctxVal = InvalidValue;
    auto ptrTy = checker_.context().getReference(checker_.context().getI8());
    if (!capturedNames.empty()) {
        size_t slots = capturedNames.size();
        Instruction allocaCtx;
        allocaCtx.opcode = Opcode::Alloca;
        allocaCtx.result = nextValueId();
        allocaCtx.type   = checker_.context().getArray(ptrTy, static_cast<int64_t>(slots));
        emit(allocaCtx);
        ctxVal = allocaCtx.result;

        for (size_t k = 0; k < capturedNames.size(); ++k) {
            Instruction gepPtr;
            gepPtr.opcode = Opcode::GetArrayElemPtr;
            gepPtr.result = nextValueId();
            gepPtr.op1    = allocaCtx.result;
            gepPtr.op2    = emitIntConstant(static_cast<int64_t>(k), checker_.context().getI64());
            gepPtr.type   = ptrTy;
            emit(gepPtr);

            Instruction storePtr;
            storePtr.opcode = Opcode::Store;
            storePtr.op1    = gepPtr.result;
            storePtr.op2    = capturedBindings[k].ptr;
            emit(storePtr);
        }
    }

    // Outlined task worker function
    std::string taskWorkerName = nextLabel("__tamarin_task_worker");
    auto taskWorkerFn = currentModule_->createFunction(taskWorkerName, checker_.context().getVoid());
    ValueId pCtx = nextValueId();
    taskWorkerFn->params.push_back(IRParam{"ctx", ptrTy, pCtx});

    {
        OutlinedFunctionScope taskScope(*this);
        currentFunction_ = taskWorkerFn;
        auto entryBlock = taskWorkerFn->createBlock("entry");
        setInsertBlock(entryBlock);
        pushScope();

        if (!capturedNames.empty()) {
            for (size_t k = 0; k < capturedNames.size(); ++k) {
                Instruction gepPtr;
                gepPtr.opcode = Opcode::GetArrayElemPtr;
                gepPtr.result = nextValueId();
                gepPtr.op1    = pCtx;
                gepPtr.op2    = emitIntConstant(static_cast<int64_t>(k), checker_.context().getI64());
                gepPtr.type   = ptrTy;
                emit(gepPtr);

                Instruction loadPtr;
                loadPtr.opcode = Opcode::Load;
                loadPtr.result = nextValueId();
                loadPtr.op1    = gepPtr.result;
                loadPtr.type   = ptrTy;
                emit(loadPtr);

                Binding b;
                b.ptr = loadPtr.result;
                b.type = capturedBindings[k].type;
                b.isConst = capturedBindings[k].isConst;
                b.isParameter = capturedBindings[k].isParameter;
                b.constantArrayLen = capturedBindings[k].constantArrayLen;
                if (capturedBindings[k].constantArrayLen >= 0) {
                    b.arrayLenValueId = emitIntConstant(capturedBindings[k].constantArrayLen, checker_.context().getI64());
                } else if (capturedBindings[k].type && capturedBindings[k].type->isArray() && capturedBindings[k].type->arraySize > 0) {
                    b.arrayLenValueId = emitIntConstant(capturedBindings[k].type->arraySize, checker_.context().getI64());
                }
                setBinding(capturedNames[k], std::move(b));
            }
        }

        if (stmt.body) {
            lowerStmt(*stmt.body);
        }

        if (currentBlock_ && !isCurrentBlockTerminated()) {
            Instruction ret;
            ret.opcode = Opcode::Return;
            emit(ret);
        }

        popScope();
    }

    Instruction spawnInst;
    spawnInst.opcode = Opcode::TaskSpawn;
    spawnInst.op1    = scopeHandle;
    spawnInst.op2    = ctxVal;
    spawnInst.strImm = taskWorkerName;
    emit(spawnInst);
}

void IRBuilder::lowerSelect(SelectStmt& stmt) {
    if (!currentBlock_ || isCurrentBlockTerminated()) return;

    auto* endBlock = currentFunction_->createBlock(nextLabel("select_end"));
    bool anyCaseFallsThrough = false;

    if (stmt.hasDefault) {
        for (size_t i = 0; i < stmt.cases.size(); ++i) {
            auto& sc = stmt.cases[i];
            auto* nextCheck = currentFunction_->createBlock(nextLabel("select_next"));
            auto* caseBodyBlock = currentFunction_->createBlock(nextLabel("select_body"));

            ValueId condVal = lowerExpr(*sc.condition);
            auto condTy = checker_.getExprType(sc.condition.get());
            if (condTy && !condTy->isBool()) {
                condVal = emitCastIfNeeded(condVal, condTy, checker_.context().getBool());
            }

            Instruction br;
            br.opcode = Opcode::Branch;
            br.op1 = condVal;
            br.label1 = caseBodyBlock->label;
            br.label2 = nextCheck->label;
            emit(br);

            setInsertBlock(caseBodyBlock);
            pushScope();
            for (auto& s : sc.body) {
                if (!currentBlock_ || isCurrentBlockTerminated()) break;
                lowerStmt(*s);
            }
            popScope();
            if (currentBlock_ && !isCurrentBlockTerminated()) {
                anyCaseFallsThrough = true;
                Instruction jmp;
                jmp.opcode = Opcode::Jump;
                jmp.label1 = endBlock->label;
                emit(jmp);
            }

            setInsertBlock(nextCheck);
        }

        // Default body
        pushScope();
        for (auto& s : stmt.defaultBody) {
            if (!currentBlock_ || isCurrentBlockTerminated()) break;
            lowerStmt(*s);
        }
        popScope();
        if (currentBlock_ && !isCurrentBlockTerminated()) {
            anyCaseFallsThrough = true;
            Instruction jmp;
            jmp.opcode = Opcode::Jump;
            jmp.label1 = endBlock->label;
            emit(jmp);
        }
    } else {
        auto* loopHeader = currentFunction_->createBlock(nextLabel("select_loop_header"));
        Instruction toHeader;
        toHeader.opcode = Opcode::Jump;
        toHeader.label1 = loopHeader->label;
        emit(toHeader);

        setInsertBlock(loopHeader);

        for (size_t i = 0; i < stmt.cases.size(); ++i) {
            auto& sc = stmt.cases[i];
            auto* nextCheck = currentFunction_->createBlock(nextLabel("select_next"));
            auto* caseBodyBlock = currentFunction_->createBlock(nextLabel("select_body"));

            ValueId condVal = lowerExpr(*sc.condition);
            auto condTy = checker_.getExprType(sc.condition.get());
            if (condTy && !condTy->isBool()) {
                condVal = emitCastIfNeeded(condVal, condTy, checker_.context().getBool());
            }

            Instruction br;
            br.opcode = Opcode::Branch;
            br.op1 = condVal;
            br.label1 = caseBodyBlock->label;
            br.label2 = nextCheck->label;
            emit(br);

            setInsertBlock(caseBodyBlock);
            pushScope();
            for (auto& s : sc.body) {
                if (!currentBlock_ || isCurrentBlockTerminated()) break;
                lowerStmt(*s);
            }
            popScope();
            if (currentBlock_ && !isCurrentBlockTerminated()) {
                anyCaseFallsThrough = true;
                Instruction jmp;
                jmp.opcode = Opcode::Jump;
                jmp.label1 = endBlock->label;
                emit(jmp);
            }

            setInsertBlock(nextCheck);
        }

        Instruction callYield;
        callYield.opcode = Opcode::Call;
        callYield.strImm = "tamarin_yield";
        callYield.type = checker_.context().getVoid();
        emit(callYield);

        Instruction jmpBack;
        jmpBack.opcode = Opcode::Jump;
        jmpBack.label1 = loopHeader->label;
        emit(jmpBack);
    }

    if (!anyCaseFallsThrough) {
        auto it = std::find_if(currentFunction_->blocks.begin(), currentFunction_->blocks.end(),
                               [&](const std::unique_ptr<BasicBlock>& b) { return b.get() == endBlock; });
        if (it != currentFunction_->blocks.end()) {
            currentFunction_->blocks.erase(it);
        }
        currentBlock_ = nullptr;
        return;
    }

    setInsertBlock(endBlock);
}

// Expression lowering.

ValueId IRBuilder::lowerBinaryOpNode(BinaryExpr& bin, ValueId lhs, ValueId rhs) {
    auto lhsTy = checker_.getExprType(bin.lhs.get());
    auto rhsTy = checker_.getExprType(bin.rhs.get());
    if (lhsTy && lhsTy->isRef()) lhsTy = lhsTy->elementType;
    if (rhsTy && rhsTy->isRef()) rhsTy = rhsTy->elementType;
    auto ty = checker_.getExprType(&bin);
    if (ty && ty->isRef()) ty = ty->elementType;

    // Pointer arithmetic
    if (bin.op == BinaryOp::Add) {
        if (lhsTy && lhsTy->isPointer() && rhsTy && rhsTy->isInteger()) {
            Instruction gep;
            gep.opcode = Opcode::GetArrayElemPtr;
            gep.result = nextValueId();
            gep.op1    = lhs;
            gep.op2    = rhs;
            gep.type   = lhsTy->elementType ? lhsTy->elementType : checker_.context().getI8();
            emit(gep);
            return gep.result;
        }
        if (rhsTy && rhsTy->isPointer() && lhsTy && lhsTy->isInteger()) {
            Instruction gep;
            gep.opcode = Opcode::GetArrayElemPtr;
            gep.result = nextValueId();
            gep.op1    = rhs;
            gep.op2    = lhs;
            gep.type   = rhsTy->elementType ? rhsTy->elementType : checker_.context().getI8();
            emit(gep);
            return gep.result;
        }
    }
    if (bin.op == BinaryOp::Sub) {
        if (lhsTy && rhsTy && lhsTy->isPointer() && rhsTy->isPointer()) {
            auto isizeTy = checker_.context().getIsize();
            ValueId lInt = emitCastIfNeeded(lhs, lhsTy, isizeTy);
            ValueId rInt = emitCastIfNeeded(rhs, rhsTy, isizeTy);

            Instruction diff;
            diff.opcode = Opcode::Sub;
            diff.result = nextValueId();
            diff.op1    = lInt;
            diff.op2    = rInt;
            diff.type   = isizeTy;
            emit(diff);

            const sema::Type* elemTy = lhsTy->elementType ? lhsTy->elementType : rhsTy->elementType;
            int64_t elemSz = (elemTy && elemTy->size() > 0) ? static_cast<int64_t>(elemTy->size()) : 1;
            ValueId resVal = diff.result;
            if (elemSz > 1) {
                Instruction divInst;
                divInst.opcode = Opcode::SDiv;
                divInst.result = nextValueId();
                divInst.op1    = diff.result;
                divInst.op2    = emitIntConstant(elemSz, isizeTy);
                divInst.type   = isizeTy;
                emit(divInst);
                resVal = divInst.result;
            }
            return emitCastIfNeeded(resVal, isizeTy, ty ? ty : checker_.context().getI64());
        }
        if (lhsTy && lhsTy->isPointer() && rhsTy && rhsTy->isInteger()) {
            Instruction zeroConst;
            zeroConst.opcode = Opcode::IConst;
            zeroConst.result = nextValueId();
            zeroConst.intImm = 0;
            zeroConst.type   = rhsTy;
            emit(zeroConst);

            Instruction neg;
            neg.opcode = Opcode::Sub;
            neg.result = nextValueId();
            neg.op1    = zeroConst.result;
            neg.op2    = rhs;
            neg.type   = rhsTy;
            emit(neg);

            Instruction gep;
            gep.opcode = Opcode::GetArrayElemPtr;
            gep.result = nextValueId();
            gep.op1    = lhs;
            gep.op2    = neg.result;
            gep.type   = lhsTy->elementType ? lhsTy->elementType : checker_.context().getI8();
            emit(gep);
            return gep.result;
        }
    }

    if (bin.op == BinaryOp::EqEq || bin.op == BinaryOp::NotEq) {
        if (!(lhsTy && lhsTy->isSIMDVector()) && !(rhsTy && rhsTy->isSIMDVector())) {
            bool isNonScalar =
                (lhsTy && (lhsTy->isEnum() || lhsTy->isArrayView() || lhsTy->isArray() || lhsTy->isRecord() || lhsTy->isTuple())) ||
                (rhsTy && (rhsTy->isEnum() || rhsTy->isArrayView() || rhsTy->isArray() || rhsTy->isRecord() || rhsTy->isTuple()));
            if (isNonScalar) {
                return emitEqualityComparison(lhs, lhsTy, rhs, rhsTy, bin.op == BinaryOp::NotEq);
            }
        }
    }

    if (bin.op == BinaryOp::Lt || bin.op == BinaryOp::LtEq ||
        bin.op == BinaryOp::Gt || bin.op == BinaryOp::GtEq ||
        bin.op == BinaryOp::EqEq || bin.op == BinaryOp::NotEq) {
        if (lhsTy && rhsTy && lhsTy->isPointer() && rhsTy->isPointer()) {
            // Direct pointer comparison
        } else if (lhsTy && rhsTy && ((lhsTy->isPointer() && rhsTy->isInteger()) || (rhsTy->isPointer() && lhsTy->isInteger()))) {
            if (lhsTy->isPointer()) {
                rhs = emitCastIfNeeded(rhs, rhsTy, lhsTy);
                rhsTy = lhsTy;
            } else {
                lhs = emitCastIfNeeded(lhs, lhsTy, rhsTy);
                lhsTy = rhsTy;
            }
        } else if (lhsTy && lhsTy->isSIMDVector() && rhsTy && rhsTy->isNumeric()) {
            const sema::Type* elemTy = lhsTy->elementType ? lhsTy->elementType : checker_.context().getF32();
            ValueId casted = emitCastIfNeeded(rhs, rhsTy, elemTy);
            Instruction splat;
            splat.opcode = Opcode::VecSplat;
            splat.result = nextValueId();
            splat.op1    = casted;
            splat.type   = lhsTy;
            emit(splat);
            rhs = splat.result;
            rhsTy = lhsTy;
        } else if (rhsTy && rhsTy->isSIMDVector() && lhsTy && lhsTy->isNumeric()) {
            const sema::Type* elemTy = rhsTy->elementType ? rhsTy->elementType : checker_.context().getF32();
            ValueId casted = emitCastIfNeeded(lhs, lhsTy, elemTy);
            Instruction splat;
            splat.opcode = Opcode::VecSplat;
            splat.result = nextValueId();
            splat.op1    = casted;
            splat.type   = rhsTy;
            emit(splat);
            lhs = splat.result;
            lhsTy = rhsTy;
        } else if (!(lhsTy && lhsTy->isSIMDVector()) && !(rhsTy && rhsTy->isSIMDVector())) {
            const sema::Type* commonTy = lhsTy;
            if (lhsTy && rhsTy && *lhsTy != *rhsTy) {
                commonTy = checker_.context().getCommonArithmeticType(lhsTy, rhsTy);
                lhs = emitCastIfNeeded(lhs, lhsTy, commonTy);
                rhs = emitCastIfNeeded(rhs, rhsTy, commonTy);
                lhsTy = commonTy;
                rhsTy = commonTy;
            }
        }
    } else {
        if (lhsTy && lhsTy->isSIMDVector() && rhsTy && rhsTy->isNumeric()) {
            const sema::Type* elemTy = lhsTy->elementType ? lhsTy->elementType : checker_.context().getF32();
            rhs = emitCastIfNeeded(rhs, rhsTy, elemTy);
            Instruction splat;
            splat.opcode = Opcode::VecSplat;
            splat.result = nextValueId();
            splat.op1    = rhs;
            splat.type   = lhsTy;
            emit(splat);
            rhs = splat.result;
            rhsTy = lhsTy;
        } else if (rhsTy && rhsTy->isSIMDVector() && lhsTy && lhsTy->isNumeric()) {
            const sema::Type* elemTy = rhsTy->elementType ? rhsTy->elementType : checker_.context().getF32();
            lhs = emitCastIfNeeded(lhs, lhsTy, elemTy);
            Instruction splat;
            splat.opcode = Opcode::VecSplat;
            splat.result = nextValueId();
            splat.op1    = lhs;
            splat.type   = rhsTy;
            emit(splat);
            lhs = splat.result;
            lhsTy = rhsTy;
        } else if (ty && !ty->isSIMDVector()) {
            lhs = emitCastIfNeeded(lhs, lhsTy, ty);
            rhs = emitCastIfNeeded(rhs, rhsTy, ty);
            lhsTy = ty;
            rhsTy = ty;
        }
    }

    // Component-wise SIMD vector comparison returning vector mask of matching element type
    if (lhsTy && lhsTy->isSIMDVector() && rhsTy && rhsTy->isSIMDVector() &&
        (bin.op == BinaryOp::Lt || bin.op == BinaryOp::Gt ||
         bin.op == BinaryOp::LtEq || bin.op == BinaryOp::GtEq ||
         bin.op == BinaryOp::EqEq || bin.op == BinaryOp::NotEq)) {
        const sema::Type* vecTy = (ty && ty->isSIMDVector()) ? ty : lhsTy;
        const sema::Type* elemTy = vecTy->elementType ? vecTy->elementType : checker_.context().getF32();
        uint32_t width = vecTy->vectorWidth > 0 ? vecTy->vectorWidth : 4;
        bool elemFloat = elemTy->isFloat();
        bool elemUnsigned = elemTy->isUnsignedInteger();

        Opcode cmpOp = Opcode::ICmpEq;
        switch (bin.op) {
            case BinaryOp::Lt:    cmpOp = elemFloat ? Opcode::FCmpLt : (elemUnsigned ? Opcode::ICmpULt : Opcode::ICmpSLt); break;
            case BinaryOp::Gt:    cmpOp = elemFloat ? Opcode::FCmpGt : (elemUnsigned ? Opcode::ICmpUGt : Opcode::ICmpSGt); break;
            case BinaryOp::LtEq:  cmpOp = elemFloat ? Opcode::FCmpLe : (elemUnsigned ? Opcode::ICmpULe : Opcode::ICmpSLe); break;
            case BinaryOp::GtEq:  cmpOp = elemFloat ? Opcode::FCmpGe : (elemUnsigned ? Opcode::ICmpUGe : Opcode::ICmpSGe); break;
            case BinaryOp::EqEq:  cmpOp = elemFloat ? Opcode::FCmpEq : Opcode::ICmpEq; break;
            case BinaryOp::NotEq: cmpOp = elemFloat ? Opcode::FCmpNe : Opcode::ICmpNe; break;
            default: break;
        }

        const sema::Type* maskIntTy = elemFloat
            ? (elemTy->bitWidth() == 32 ? checker_.context().getI32() : checker_.context().getI64())
            : elemTy;
        ValueId allOnesBits = emitIntConstant(-1, maskIntTy);
        ValueId zeroBits    = emitIntConstant(0, maskIntTy);
        ValueId trueMaskVal = allOnesBits;
        ValueId falseMaskVal = zeroBits;
        if (elemFloat) {
            Instruction allOnesSlot;
            allOnesSlot.opcode = Opcode::Alloca;
            allOnesSlot.result = nextValueId();
            allOnesSlot.type   = maskIntTy;
            emit(allOnesSlot);
            Instruction stOnes;
            stOnes.opcode = Opcode::Store;
            stOnes.op1    = allOnesSlot.result;
            stOnes.op2    = allOnesBits;
            emit(stOnes);
            Instruction ldOnesF;
            ldOnesF.opcode = Opcode::Load;
            ldOnesF.result = nextValueId();
            ldOnesF.op1    = allOnesSlot.result;
            ldOnesF.type   = elemTy;
            emit(ldOnesF);
            trueMaskVal = ldOnesF.result;
            falseMaskVal = emitFloatConstant(0.0, elemTy);
        }

        ValueId resVec = InvalidValue;
        for (uint32_t k = 0; k < width; ++k) {
            Instruction exL;
            exL.opcode = Opcode::VecExtract;
            exL.result = nextValueId();
            exL.op1    = lhs;
            exL.intImm = static_cast<int64_t>(k);
            exL.type   = elemTy;
            emit(exL);

            Instruction exR;
            exR.opcode = Opcode::VecExtract;
            exR.result = nextValueId();
            exR.op1    = rhs;
            exR.intImm = static_cast<int64_t>(k);
            exR.type   = elemTy;
            emit(exR);

            Instruction scmp;
            scmp.opcode = cmpOp;
            scmp.result = nextValueId();
            scmp.op1    = exL.result;
            scmp.op2    = exR.result;
            scmp.type   = checker_.context().getBool();
            emit(scmp);

            Instruction laneSlot;
            laneSlot.opcode = Opcode::Alloca;
            laneSlot.result = nextValueId();
            laneSlot.type   = elemTy;
            emit(laneSlot);

            auto tBlk = currentFunction_->createBlock(nextLabel("vcmp_t"));
            auto fBlk = currentFunction_->createBlock(nextLabel("vcmp_f"));
            auto mBlk = currentFunction_->createBlock(nextLabel("vcmp_m"));

            Instruction br;
            br.opcode = Opcode::Branch;
            br.op1    = scmp.result;
            br.label1 = tBlk->label;
            br.label2 = fBlk->label;
            emit(br);

            setInsertBlock(tBlk);
            Instruction stT; stT.opcode = Opcode::Store; stT.op1 = laneSlot.result; stT.op2 = trueMaskVal; emit(stT);
            Instruction jT; jT.opcode = Opcode::Jump; jT.label1 = mBlk->label; emit(jT);

            setInsertBlock(fBlk);
            Instruction stF; stF.opcode = Opcode::Store; stF.op1 = laneSlot.result; stF.op2 = falseMaskVal; emit(stF);
            Instruction jF; jF.opcode = Opcode::Jump; jF.label1 = mBlk->label; emit(jF);

            setInsertBlock(mBlk);
            Instruction ldMask;
            ldMask.opcode = Opcode::Load;
            ldMask.result = nextValueId();
            ldMask.op1    = laneSlot.result;
            ldMask.type   = elemTy;
            emit(ldMask);

            if (k == 0) {
                Instruction splat;
                splat.opcode = Opcode::VecSplat;
                splat.result = nextValueId();
                splat.op1    = ldMask.result;
                splat.type   = vecTy;
                emit(splat);
                resVec = splat.result;
            } else {
                Instruction ins;
                ins.opcode = Opcode::VecInsert;
                ins.result = nextValueId();
                ins.op1    = resVec;
                ins.op2    = ldMask.result;
                ins.intImm = static_cast<int64_t>(k);
                ins.type   = vecTy;
                emit(ins);
                resVec = ins.result;
            }
        }
        return resVec;
    }

    bool isFloat = (lhsTy && lhsTy->isSIMDVector() && lhsTy->elementType && lhsTy->elementType->isFloat()) ||
                   (lhsTy && lhsTy->isFloat());
    bool isUnsigned = lhsTy && lhsTy->isUnsignedInteger();

    Opcode op = Opcode::Add;
    switch (bin.op) {
        case BinaryOp::Add:    op = isFloat ? Opcode::FAdd : Opcode::Add; break;
        case BinaryOp::Sub:    op = isFloat ? Opcode::FSub : Opcode::Sub; break;
        case BinaryOp::Mul:    op = isFloat ? Opcode::FMul : Opcode::Mul; break;
        case BinaryOp::Div:    op = isFloat ? Opcode::FDiv : (isUnsigned ? Opcode::UDiv : Opcode::SDiv); break;
        case BinaryOp::Mod:    op = isUnsigned ? Opcode::URem : Opcode::SRem; break;
        case BinaryOp::Lt:     op = isFloat ? Opcode::FCmpLt : (isUnsigned ? Opcode::ICmpULt : Opcode::ICmpSLt); break;
        case BinaryOp::Gt:     op = isFloat ? Opcode::FCmpGt : (isUnsigned ? Opcode::ICmpUGt : Opcode::ICmpSGt); break;
        case BinaryOp::LtEq:   op = isFloat ? Opcode::FCmpLe : (isUnsigned ? Opcode::ICmpULe : Opcode::ICmpSLe); break;
        case BinaryOp::GtEq:   op = isFloat ? Opcode::FCmpGe : (isUnsigned ? Opcode::ICmpUGe : Opcode::ICmpSGe); break;
        case BinaryOp::EqEq:   op = isFloat ? Opcode::FCmpEq : Opcode::ICmpEq; break;
        case BinaryOp::NotEq:  op = isFloat ? Opcode::FCmpNe : Opcode::ICmpNe; break;
        case BinaryOp::BitAnd: op = Opcode::And; break;
        case BinaryOp::BitOr:  op = Opcode::Or; break;
        case BinaryOp::BitXor: op = Opcode::Xor; break;
        case BinaryOp::Shl:    op = Opcode::Shl; break;
        case BinaryOp::Shr:    op = isUnsigned ? Opcode::LShr : Opcode::AShr; break;
        default: break;
    }

    Instruction inst;
    inst.opcode = op;
    inst.result = nextValueId();
    inst.op1    = lhs;
    inst.op2    = rhs;
    inst.type   = ty ? ty : checker_.context().getI32();
    emit(inst);
    return inst.result;
}

ValueId IRBuilder::emitCompoundAssign(ValueId ptr,
                                        const sema::Type* targetTy,
                                        AssignOp op,
                                        ValueId rhsVal,
                                        const sema::Type* rhsTy) {
    if (op == AssignOp::Assign) {
        rhsVal = emitCastIfNeeded(rhsVal, rhsTy, targetTy);
        Instruction store;
        store.opcode = Opcode::Store;
        store.op1    = ptr;
        store.op2    = rhsVal;
        emit(store);
        return rhsVal;
    }

    if (targetTy && targetTy->isRecord()) {
        std::string opMethod;
        std::string fallbackOp;
        switch (op) {
            case AssignOp::AddAssign: opMethod = "operator+="; fallbackOp = "operator+"; break;
            case AssignOp::SubAssign: opMethod = "operator-="; fallbackOp = "operator-"; break;
            case AssignOp::MulAssign: opMethod = "operator*="; fallbackOp = "operator*"; break;
            case AssignOp::DivAssign: opMethod = "operator/="; fallbackOp = "operator/"; break;
            case AssignOp::ModAssign: opMethod = "operator%="; fallbackOp = "operator%"; break;
            default: break;
        }
        if (const sema::MethodType* m = targetTy->findMethod(opMethod, 1)) {
            const sema::Type* expTy = !m->paramTypes.empty() ? m->paramTypes[0] : nullptr;
            ValueId castedRhs = expTy ? emitCastIfNeeded(rhsVal, rhsTy, expTy) : rhsVal;
            Instruction callInst;
            callInst.opcode = Opcode::Call;
            callInst.result = (m->returnType && !m->returnType->isVoid()) ? nextValueId() : InvalidValue;
            callInst.type   = m->returnType ? m->returnType : checker_.context().getVoid();
            callInst.strImm = sema::mangleMethodName(m->definingClass.empty() ? targetTy->structName : m->definingClass, opMethod, 1);
            callInst.callArgs = { ptr, castedRhs };
            emit(callInst);
            if (callInst.result != InvalidValue) return callInst.result;
            Instruction ld; ld.opcode = Opcode::Load; ld.result = nextValueId(); ld.op1 = ptr; ld.type = targetTy; emit(ld);
            return ld.result;
        }
        if (const sema::MethodType* m = targetTy->findMethod(fallbackOp, 1)) {
            const sema::Type* expTy = !m->paramTypes.empty() ? m->paramTypes[0] : nullptr;
            ValueId castedRhs = expTy ? emitCastIfNeeded(rhsVal, rhsTy, expTy) : rhsVal;
            Instruction callInst;
            callInst.opcode = Opcode::Call;
            callInst.result = nextValueId();
            callInst.type   = targetTy;
            callInst.strImm = sema::mangleMethodName(m->definingClass.empty() ? targetTy->structName : m->definingClass, fallbackOp, 1);
            callInst.callArgs = { ptr, castedRhs };
            emit(callInst);

            Instruction st;
            st.opcode = Opcode::Store;
            st.op1    = ptr;
            st.op2    = callInst.result;
            emit(st);
            return callInst.result;
        }
    }

    if (!targetTy || !targetTy->isPointer()) {
        rhsVal = emitCastIfNeeded(rhsVal, rhsTy, targetTy);
    }

    Instruction load;
    load.opcode = Opcode::Load;
    load.result = nextValueId();
    load.op1    = ptr;
    load.type   = targetTy;
    emit(load);

    ValueId newVal = rhsVal;
    if (targetTy && targetTy->isPointer() && (op == AssignOp::AddAssign || op == AssignOp::SubAssign)) {
        ValueId stepVal = rhsVal;
        if (op == AssignOp::SubAssign) {
            Instruction zeroConst;
            zeroConst.opcode = Opcode::IConst;
            zeroConst.result = nextValueId();
            zeroConst.intImm = 0;
            zeroConst.type   = rhsTy ? rhsTy : checker_.context().getI64();
            emit(zeroConst);

            Instruction neg;
            neg.opcode = Opcode::Sub;
            neg.result = nextValueId();
            neg.op1    = zeroConst.result;
            neg.op2    = rhsVal;
            neg.type   = rhsTy ? rhsTy : checker_.context().getI64();
            emit(neg);
            stepVal = neg.result;
        }
        Instruction gep;
        gep.opcode = Opcode::GetArrayElemPtr;
        gep.result = nextValueId();
        gep.op1    = load.result;
        gep.op2    = stepVal;
        gep.type   = targetTy->elementType ? targetTy->elementType : checker_.context().getI8();
        emit(gep);
        newVal = gep.result;
    } else {
        bool isFloat = (targetTy && targetTy->isSIMDVector() && targetTy->elementType && targetTy->elementType->isFloat()) ||
                       (targetTy && targetTy->isFloat());
        bool isUnsigned = targetTy && targetTy->isUnsignedInteger();
        Opcode binOp = Opcode::Add;
        switch (op) {
            case AssignOp::AddAssign: binOp = isFloat ? Opcode::FAdd : Opcode::Add; break;
            case AssignOp::SubAssign: binOp = isFloat ? Opcode::FSub : Opcode::Sub; break;
            case AssignOp::MulAssign: binOp = isFloat ? Opcode::FMul : Opcode::Mul; break;
            case AssignOp::DivAssign: binOp = isFloat ? Opcode::FDiv : (isUnsigned ? Opcode::UDiv : Opcode::SDiv); break;
            case AssignOp::ModAssign: binOp = isUnsigned ? Opcode::URem : Opcode::SRem; break;
            case AssignOp::AndAssign: binOp = Opcode::And; break;
            case AssignOp::OrAssign:  binOp = Opcode::Or; break;
            case AssignOp::XorAssign: binOp = Opcode::Xor; break;
            case AssignOp::ShlAssign: binOp = Opcode::Shl; break;
            case AssignOp::ShrAssign: binOp = isUnsigned ? Opcode::LShr : Opcode::AShr; break;
            default: break;
        }

        Instruction bin;
        bin.opcode = binOp;
        bin.result = nextValueId();
        bin.op1    = load.result;
        bin.op2    = rhsVal;
        bin.type   = targetTy;
        emit(bin);
        newVal = bin.result;
    }

    Instruction store;
    store.opcode = Opcode::Store;
    store.op1    = ptr;
    store.op2    = newVal;
    emit(store);
    return newVal;
}

std::optional<std::pair<ValueId, const sema::Type*>> IRBuilder::tryEmitSoAFieldPtr(FieldExpr& fe) {
    if (!fe.object || fe.object->kind != ExprKind::Index) {
        return std::nullopt;
    }
    auto& idx = static_cast<IndexExpr&>(*fe.object);
    auto arrTy = checker_.getExprType(idx.array.get());
    if (arrTy && arrTy->isReference()) arrTy = arrTy->elementType;
    if (!arrTy || !arrTy->isArray() || !arrTy->elementType ||
        !arrTy->elementType->isRecord() || arrTy->elementType->layoutDirective != 2 /* Scan / SoA */) {
        return std::nullopt;
    }

    auto elemRecTy = arrTy->elementType;
    int fieldIdx = elemRecTy->getFieldIndex(fe.fieldName);
    auto f = elemRecTy->findField(fe.fieldName);
    auto fieldTy = f ? f->type : checker_.context().getI32();

    auto bundlePtr = getStructPointer(*idx.array);
    auto idxVal = lowerExpr(*idx.index);

    if (arrTy->arraySize >= 0) {
        Instruction chk;
        chk.opcode = Opcode::BoundsCheck;
        chk.op1    = idxVal;
        chk.op2    = bundlePtr;
        emit(chk);
    }

    // Index directly into field column intImm at element idxVal (no AoS struct stride).
    Instruction soaGfp;
    soaGfp.opcode = Opcode::SoAGetFieldPtr;
    soaGfp.result = nextValueId();
    soaGfp.op1    = bundlePtr;
    soaGfp.op2    = idxVal;
    soaGfp.intImm = fieldIdx;
    soaGfp.strImm = elemRecTy->structName;
    soaGfp.type   = fieldTy;
    emit(soaGfp);

    return std::make_pair(soaGfp.result, fieldTy);
}

ValueId IRBuilder::lowerCallArg(Expr& argExpr, const sema::Type* expectedParamTy) {
    auto argTy = checker_.getExprType(&argExpr);
    if (expectedParamTy && expectedParamTy->isReference()) {
        const sema::Type* expectedElem = expectedParamTy->elementType;
        if (expectedParamTy->isPointer() &&
            !(expectedElem && (expectedElem->isArrayView() || expectedElem->isArray()))) {
            if (argTy && (argTy->isArrayView() || argTy->isArray())) {
                ValueId baseVal = lowerExpr(argExpr);
                Instruction gep;
                gep.opcode = Opcode::GetArrayElemPtr;
                gep.result = nextValueId();
                gep.op1    = baseVal;
                gep.op2    = emitIntConstant(0, checker_.context().getI64());
                gep.type   = argTy->elementType ? argTy->elementType : checker_.context().getU8();
                emit(gep);
                return gep.result;
            }
            if (argTy && argTy->isPointer()) {
                return lowerExpr(argExpr);
            }
            if (argExpr.kind == ExprKind::IntLiteral &&
                static_cast<const IntLiteralExpr&>(argExpr).value == 0) {
                Instruction nullConst;
                nullConst.opcode = Opcode::IConst;
                nullConst.result = nextValueId();
                nullConst.intImm = 0;
                nullConst.type   = checker_.context().getReference(checker_.context().getVoid(), false, true);
                emit(nullConst);
                return nullConst.result;
            }
            return getStructPointer(argExpr);
        }

        // Non-raw reference (&T, &T[], const &T[], &T[N]):
        // If passing fixed array T[N] to T[]& / const T[]&, materialize {ptr, len} view temp.
        if (expectedElem && expectedElem->isArrayView() && argTy && argTy->isArray()) {
            ValueId viewVal = lowerExpr(argExpr);
            Instruction tmpView;
            tmpView.opcode = Opcode::Alloca;
            tmpView.result = nextValueId();
            tmpView.type   = expectedElem;
            emit(tmpView);

            Instruction st;
            st.opcode = Opcode::Store;
            st.op1    = tmpView.result;
            st.op2    = viewVal;
            emit(st);
            return tmpView.result;
        }
        if (argTy && argTy->isPointer()) {
            return lowerExpr(argExpr);
        }
        return getStructPointer(argExpr);
    }

    ValueId argVal = lowerExpr(argExpr);
    if (expectedParamTy) {
        argVal = emitCastIfNeeded(argVal, argTy, expectedParamTy);
    }
    return argVal;
}

ValueId IRBuilder::lowerConstructRecord(const sema::Type& recTy, const std::vector<ExprPtr>& args) {
    Instruction allocaInst;
    allocaInst.opcode = Opcode::Alloca;
    allocaInst.result = nextValueId();
    allocaInst.type   = &recTy;
    emit(allocaInst);

    if (recTy.isPolymorphic) {
        Instruction gv;
        gv.opcode = Opcode::GetVTablePtr;
        gv.result = nextValueId();
        gv.strImm = recTy.structName;
        gv.type   = checker_.context().getReference(checker_.context().getI8());
        emit(gv);

        Instruction gfp;
        gfp.opcode = Opcode::GetFieldPtr;
        gfp.result = nextValueId();
        gfp.op1    = allocaInst.result;
        gfp.intImm = 0;
        gfp.type   = gv.type;
        gfp.strImm = recTy.structName;
        emit(gfp);

        Instruction st;
        st.opcode = Opcode::Store;
        st.op1    = gfp.result;
        st.op2    = gv.result;
        emit(st);
    }

    const sema::ConstructorType* matchedCtor = nullptr;
    if (recTy.constructors.size() == 1) {
        matchedCtor = &recTy.constructors[0];
    } else {
        for (const auto& ct : recTy.constructors) {
            if (ct.paramTypes.size() == args.size()) {
                matchedCtor = &ct;
                break;
            }
        }
    }

    std::string ctorName = recTy.constructors.size() == 1
        ? (recTy.structName + "_" + recTy.structName)
        : (recTy.structName + "_" + recTy.structName + "_" + std::to_string(args.size()));
    std::vector<ValueId> cargs;
    cargs.push_back(allocaInst.result);
    for (size_t i = 0; i < args.size(); ++i) {
        const sema::Type* expTy = (matchedCtor && i < matchedCtor->paramTypes.size())
                                      ? matchedCtor->paramTypes[i]
                                      : nullptr;
        cargs.push_back(lowerCallArg(*args[i], expTy));
    }

    Instruction callCtor;
    callCtor.opcode = Opcode::Call;
    callCtor.type   = checker_.context().getVoid();
    callCtor.strImm = ctorName;
    callCtor.callArgs = std::move(cargs);
    emit(callCtor);

    Instruction load;
    load.opcode = Opcode::Load;
    load.result = nextValueId();
    load.op1    = allocaInst.result;
    load.type   = &recTy;
    emit(load);
    return load.result;
}

ValueId IRBuilder::lowerExpr(Expr& expr) {
    if (++exprDepth_ > MAX_EXPR_DEPTH) {
        --exprDepth_;
        return InvalidValue;
    }
    struct ExprDepthScope {
        int& d;
        ~ExprDepthScope() { --d; }
    } scope{exprDepth_};
    switch (expr.kind) {
        case ExprKind::IntLiteral: {
            auto& lit = static_cast<IntLiteralExpr&>(expr);
            Instruction inst;
            inst.opcode = Opcode::IConst;
            inst.result = nextValueId();
            inst.type   = (lit.value > INT32_MAX || lit.value < INT32_MIN)
                              ? checker_.context().getI64()
                              : checker_.context().getI32();
            inst.intImm = lit.value;
            emit(inst);
            return inst.result;
        }
        case ExprKind::FloatLiteral: {
            auto& lit = static_cast<FloatLiteralExpr&>(expr);
            Instruction inst;
            inst.opcode   = Opcode::FConst;
            inst.result   = nextValueId();
            inst.type     = lit.isSinglePrecision ? checker_.context().getF32() : checker_.context().getF64();
            inst.floatImm = lit.value;
            emit(inst);
            return inst.result;
        }
        case ExprKind::BoolLiteral: {
            auto& lit = static_cast<BoolLiteralExpr&>(expr);
            Instruction inst;
            inst.opcode = Opcode::BoolConst;
            inst.result = nextValueId();
            inst.type   = checker_.context().getBool();
            inst.intImm = lit.value ? 1 : 0;
            emit(inst);
            return inst.result;
        }
        case ExprKind::StringLiteral: {
            auto& strLit = static_cast<StringLiteralExpr&>(expr);
            int64_t strIdx = registerStringLiteral(strLit.value);
            Instruction inst;
            inst.opcode = Opcode::StringConst;
            inst.result = nextValueId();
            inst.intImm = strIdx;
            inst.op1    = static_cast<ValueId>(strLit.value.size()); // length
            inst.type   = checker_.context().getArrayView(checker_.context().getU8(), /*isConst=*/true);
            emit(inst);
            return inst.result;
        }
        case ExprKind::Identifier: {
            auto& id = static_cast<IdentifierExpr&>(expr);
            auto* b = lookupBinding(id.name);

            if (b) {
                auto ptr = b->ptr;
                auto ty  = b->type;

                // If it's a reference, load the reference pointer first
                if (ty && ty->isReference()) {
                    Instruction loadRef;
                    loadRef.opcode = Opcode::Load;
                    loadRef.result = nextValueId();
                    loadRef.op1    = ptr;
                    loadRef.type   = ty; // ptr
                    emit(loadRef);

                    if (ty->isRef()) {
                        const sema::Type* inner = ty->elementType ? ty->elementType : checker_.context().getI32();
                        if (inner->isArray()) {
                            ValueId lenVal = emitIntConstant(inner->arraySize > 0 ? inner->arraySize : 0, checker_.context().getI32());
                            Instruction mkView;
                            mkView.opcode = Opcode::MakeView;
                            mkView.result = nextValueId();
                            mkView.op1    = loadRef.result;
                            mkView.op2    = lenVal;
                            mkView.type   = checker_.context().getArrayView(inner->elementType);
                            emit(mkView);
                            return mkView.result;
                        }
                        Instruction loadVal;
                        loadVal.opcode = Opcode::Load;
                        loadVal.result = nextValueId();
                        loadVal.op1    = loadRef.result;
                        loadVal.type   = inner;
                        emit(loadVal);
                        return loadVal.result;
                    }
                    return loadRef.result;
                }

                // If it's an array, we pass it as a view {ptr, len}
                if (ty && ty->isArray()) {
                    auto lenVal = b->arrayLenValueId.value_or(InvalidValue);
                    Instruction mkView;
                    mkView.opcode = Opcode::MakeView;
                    mkView.result = nextValueId();
                    mkView.op1    = ptr;
                    mkView.op2    = lenVal;
                    mkView.type   = checker_.context().getArrayView(ty->elementType);
                    emit(mkView);
                    return mkView.result;
                }

                // Normal scalar load
                Instruction load;
                load.opcode = Opcode::Load;
                load.result = nextValueId();
                load.op1    = ptr;
                load.type   = ty;
                emit(load);
                return load.result;
            }

            auto git = globals_.find(id.name);
            if (git != globals_.end()) {
                const auto& g = git->second;
                Instruction gptr;
                gptr.opcode = Opcode::GlobalPtr;
                gptr.result = nextValueId();
                gptr.strImm = g.name;
                gptr.type   = checker_.context().getReference(g.type, false, true);
                emit(gptr);

                if (g.type && g.type->isArray()) {
                    int64_t len = g.arraySize > 0 ? g.arraySize : g.type->arraySize;
                    auto lenVal = emitIntConstant(len, checker_.context().getI32());
                    Instruction mkView;
                    mkView.opcode = Opcode::MakeView;
                    mkView.result = nextValueId();
                    mkView.op1    = gptr.result;
                    mkView.op2    = lenVal;
                    mkView.type   = checker_.context().getArrayView(g.type->elementType);
                    emit(mkView);
                    return mkView.result;
                }

                Instruction load;
                load.opcode = Opcode::Load;
                load.result = nextValueId();
                load.op1    = gptr.result;
                load.type   = g.type;
                emit(load);
                return load.result;
            }

            // Unqualified member access on 'this'
            if (currentRecord_ && currentRecord_->findField(id.name)) {
                int fIdx = currentRecord_->getFieldIndex(id.name);
                auto f = currentRecord_->findField(id.name);
                auto fTy = f ? f->type : checker_.context().getI32();

                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1    = currentThisValue_;
                gfp.intImm = fIdx;
                gfp.type   = fTy;
                gfp.strImm = currentRecord_->structName;
                emit(gfp);

                if (fTy && fTy->isArray()) {
                    auto lenVal = emitIntConstant(fTy->arraySize, checker_.context().getI32());
                    Instruction mkView;
                    mkView.opcode = Opcode::MakeView;
                    mkView.result = nextValueId();
                    mkView.op1    = gfp.result;
                    mkView.op2    = lenVal;
                    mkView.type   = checker_.context().getArrayView(fTy->elementType);
                    emit(mkView);
                    return mkView.result;
                }

                Instruction load;
                load.opcode = Opcode::Load;
                load.result = nextValueId();
                load.op1    = gfp.result;
                load.type   = fTy;
                emit(load);
                return load.result;
            }

            // Unit enum variant literal (e.g. Color::Red, Shape::Point, Option::None)
            if (id.name.find("::") != std::string::npos) {
                size_t colon = id.name.find("::");
                std::string eName = id.name.substr(0, colon);
                std::string vName = id.name.substr(colon + 2);
                auto exprTy = checker_.getExprType(&expr);
                if (exprTy && exprTy->isEnum()) {
                    if (exprTy->isNicheOptimized) {
                        Instruction iconst;
                        iconst.opcode = Opcode::IConst;
                        iconst.result = nextValueId();
                        iconst.type   = exprTy;
                        iconst.intImm = 0;
                        emit(iconst);
                        return iconst.result;
                    }
                    int varIdx = exprTy->getVariantIndex(vName);
                    if (varIdx >= 0) {
                        Instruction allocaInst;
                        allocaInst.opcode = Opcode::Alloca;
                        allocaInst.result = nextValueId();
                        allocaInst.type   = exprTy;
                        emit(allocaInst);

                        Instruction tagSet;
                        tagSet.opcode = Opcode::TagSet;
                        tagSet.op1    = allocaInst.result;
                        tagSet.type   = exprTy;
                        tagSet.intImm = varIdx;
                        emit(tagSet);

                        Instruction load;
                        load.opcode = Opcode::Load;
                        load.result = nextValueId();
                        load.op1    = allocaInst.result;
                        load.type   = exprTy;
                        emit(load);
                        return load.result;
                    }
                }
            }

            auto exprTy = checker_.getExprType(&expr);
            if (exprTy && exprTy->isFunction()) {
                std::string targetFn = id.name;
                std::string thunkName = "__tamarin_thunk_" + id.name;
                if (createdThunks_.insert(thunkName).second) {
                    const sema::Type* retTy = exprTy->returnType ? exprTy->returnType : checker_.context().getVoid();
                    auto thunkFn = currentModule_->createFunction(thunkName, retTy);

                    OutlinedFunctionScope thunkScope(*this);

                    // Param 0: hidden __env (ptr)
                    ValueId envVal = nextValueId();
                    const sema::Type* envPtrTy = checker_.context().getReference(checker_.context().getI8(), false);
                    thunkFn->params.push_back(IRParam{"__env", envPtrTy, envVal});

                    // Forward parameters
                    std::vector<ValueId> forwardArgs;
                    for (size_t i = 0; i < exprTy->paramTypes.size(); ++i) {
                        ValueId pVal = nextValueId();
                        auto pTy = exprTy->paramTypes[i];
                        thunkFn->params.push_back(IRParam{"p" + std::to_string(i), pTy, pVal});
                        forwardArgs.push_back(pVal);
                    }

                    currentFunction_ = thunkFn;
                    auto entryBlock = thunkFn->createBlock("entry");
                    setInsertBlock(entryBlock);

                    Instruction callInst;
                    callInst.opcode = Opcode::Call;
                    callInst.result = (retTy && !retTy->isVoid()) ? nextValueId() : InvalidValue;
                    callInst.type = retTy;
                    callInst.strImm = targetFn;
                    callInst.callArgs = std::move(forwardArgs);
                    emit(callInst);

                    Instruction retInst;
                    retInst.opcode = Opcode::Return;
                    retInst.op1 = callInst.result;
                    emit(retInst);
                }

                Instruction fnInst;
                fnInst.opcode = Opcode::FunctionPtr;
                fnInst.result = nextValueId();
                fnInst.type   = exprTy;
                fnInst.strImm = thunkName;
                emit(fnInst);
                return fnInst.result;
            }

            return InvalidValue;
        }
        case ExprKind::Binary: {
            auto& bin = static_cast<BinaryExpr&>(expr);

            if (!bin.overloadedMethod.empty()) {
                auto objPtr = getStructPointer(*bin.lhs);
                auto lhsTy = checker_.getExprType(bin.lhs.get());
                if (lhsTy && lhsTy->isReference()) lhsTy = lhsTy->elementType;
                auto retTy = checker_.getExprType(&expr);
                const sema::MethodType* m = lhsTy ? lhsTy->findMethod(bin.overloadedMethod) : nullptr;

                std::vector<ValueId> args;
                args.push_back(objPtr); // this
                ValueId rhsVal = InvalidValue;
                const sema::Type* expectedParamTy = (m && !m->paramTypes.empty()) ? m->paramTypes[0] : nullptr;
                if (expectedParamTy && expectedParamTy->isReference()) {
                    rhsVal = getStructPointer(*bin.rhs);
                } else {
                    rhsVal = lowerExpr(*bin.rhs);
                    auto rhsTy = checker_.getExprType(bin.rhs.get());
                    if (expectedParamTy) rhsVal = emitCastIfNeeded(rhsVal, rhsTy, expectedParamTy);
                }
                args.push_back(rhsVal);

                std::string recName = (m && !m->definingClass.empty()) ? m->definingClass : (lhsTy ? lhsTy->structName : "");
                Instruction call;
                call.opcode = Opcode::Call;
                call.result = (retTy && !retTy->isVoid()) ? nextValueId() : InvalidValue;
                call.type   = retTy;
                call.strImm = sema::mangleMethodName(recName, bin.overloadedMethod);
                call.callArgs = std::move(args);
                emit(call);
                return call.result;
            }

            // Short-circuit for logical AND (&&)
            if (bin.op == BinaryOp::And) {
                Instruction resultAlloca;
                resultAlloca.opcode = Opcode::Alloca;
                resultAlloca.result = nextValueId();
                resultAlloca.type   = checker_.context().getBool();
                emit(resultAlloca);

                auto lhsVal = lowerExpr(*bin.lhs);
                Instruction storeLhs;
                storeLhs.opcode = Opcode::Store;
                storeLhs.op1    = resultAlloca.result;
                storeLhs.op2    = lhsVal;
                emit(storeLhs);

                auto rhsBlock = currentFunction_->createBlock(nextLabel("land_rhs"));
                auto mergeBlock = currentFunction_->createBlock(nextLabel("land_end"));

                Instruction br;
                br.opcode = Opcode::Branch;
                br.op1    = lhsVal;
                br.label1 = rhsBlock->label;
                br.label2 = mergeBlock->label;
                emit(br);

                setInsertBlock(rhsBlock);
                auto rhsVal = lowerExpr(*bin.rhs);
                Instruction storeRhs;
                storeRhs.opcode = Opcode::Store;
                storeRhs.op1    = resultAlloca.result;
                storeRhs.op2    = rhsVal;
                emit(storeRhs);
                if (currentBlock_ && !isCurrentBlockTerminated()) {
                    Instruction jmp;
                    jmp.opcode = Opcode::Jump;
                    jmp.label1 = mergeBlock->label;
                    emit(jmp);
                }

                setInsertBlock(mergeBlock);
                Instruction loadResult;
                loadResult.opcode = Opcode::Load;
                loadResult.result = nextValueId();
                loadResult.op1    = resultAlloca.result;
                loadResult.type   = checker_.context().getBool();
                emit(loadResult);
                return loadResult.result;
            }

            // Short-circuit for logical OR (||)
            if (bin.op == BinaryOp::Or) {
                Instruction resultAlloca;
                resultAlloca.opcode = Opcode::Alloca;
                resultAlloca.result = nextValueId();
                resultAlloca.type   = checker_.context().getBool();
                emit(resultAlloca);

                auto lhsVal = lowerExpr(*bin.lhs);
                Instruction storeLhs;
                storeLhs.opcode = Opcode::Store;
                storeLhs.op1    = resultAlloca.result;
                storeLhs.op2    = lhsVal;
                emit(storeLhs);

                auto rhsBlock = currentFunction_->createBlock(nextLabel("lor_rhs"));
                auto mergeBlock = currentFunction_->createBlock(nextLabel("lor_end"));

                Instruction br;
                br.opcode = Opcode::Branch;
                br.op1    = lhsVal;
                br.label1 = mergeBlock->label;
                br.label2 = rhsBlock->label;
                emit(br);

                setInsertBlock(rhsBlock);
                auto rhsVal = lowerExpr(*bin.rhs);
                Instruction storeRhs;
                storeRhs.opcode = Opcode::Store;
                storeRhs.op1    = resultAlloca.result;
                storeRhs.op2    = rhsVal;
                emit(storeRhs);
                if (currentBlock_ && !isCurrentBlockTerminated()) {
                    Instruction jmp;
                    jmp.opcode = Opcode::Jump;
                    jmp.label1 = mergeBlock->label;
                    emit(jmp);
                }

                setInsertBlock(mergeBlock);
                Instruction loadResult;
                loadResult.opcode = Opcode::Load;
                loadResult.result = nextValueId();
                loadResult.op1    = resultAlloca.result;
                loadResult.type   = checker_.context().getBool();
                emit(loadResult);
                return loadResult.result;
            }

            // Unroll left spine of non-short-circuit binary operations iteratively
            std::vector<BinaryExpr*> spine;
            BinaryExpr* curr = &bin;
            while (curr->overloadedMethod.empty() &&
                   curr->op != BinaryOp::And &&
                   curr->op != BinaryOp::Or &&
                   curr->lhs && curr->lhs->kind == ExprKind::Binary) {
                auto* leftBin = static_cast<BinaryExpr*>(curr->lhs.get());
                if (!leftBin->overloadedMethod.empty() ||
                    leftBin->op == BinaryOp::And ||
                    leftBin->op == BinaryOp::Or) {
                    break;
                }
                spine.push_back(curr);
                curr = leftBin;
            }

            if (!spine.empty()) {
                ValueId acc = lowerExpr(*curr->lhs);
                ValueId rVal = lowerExpr(*curr->rhs);
                acc = lowerBinaryOpNode(*curr, acc, rVal);

                for (auto it = spine.rbegin(); it != spine.rend(); ++it) {
                    BinaryExpr* b = *it;
                    ValueId r = lowerExpr(*b->rhs);
                    acc = lowerBinaryOpNode(*b, acc, r);
                }
                return acc;
            }

            auto lhs = lowerExpr(*bin.lhs);
            auto rhs = lowerExpr(*bin.rhs);
            return lowerBinaryOpNode(bin, lhs, rhs);
        }
        case ExprKind::Unary: {
            auto& un = static_cast<UnaryExpr&>(expr);

            if (!un.overloadedMethod.empty()) {
                auto objPtr = getStructPointer(*un.operand);
                auto opTy = checker_.getExprType(un.operand.get());
                if (opTy && opTy->isReference()) opTy = opTy->elementType;
                auto retTy = checker_.getExprType(&expr);
                const sema::MethodType* m = opTy ? opTy->findMethod(un.overloadedMethod) : nullptr;

                std::vector<ValueId> args;
                args.push_back(objPtr); // this

                std::string recName = (m && !m->definingClass.empty()) ? m->definingClass : (opTy ? opTy->structName : "");
                Instruction call;
                call.opcode = Opcode::Call;
                call.result = (retTy && !retTy->isVoid()) ? nextValueId() : InvalidValue;
                call.type   = retTy;
                call.strImm = sema::mangleMethodName(recName, un.overloadedMethod, 0);
                call.callArgs = std::move(args);
                emit(call);
                return call.result;
            }

            auto opTy = checker_.getExprType(un.operand.get());

            switch (un.op) {
                case UnaryOp::Neg: {
                    auto operand = lowerExpr(*un.operand);
                    if (opTy && opTy->isFloat()) {
                        Instruction zero;
                        zero.opcode   = Opcode::FConst;
                        zero.result   = nextValueId();
                        zero.floatImm = 0.0;
                        zero.type     = opTy;
                        emit(zero);

                        Instruction sub;
                        sub.opcode = Opcode::FSub;
                        sub.result = nextValueId();
                        sub.op1    = zero.result;
                        sub.op2    = operand;
                        sub.type   = opTy;
                        emit(sub);
                        return sub.result;
                    } else {
                        Instruction zero;
                        zero.opcode = Opcode::IConst;
                        zero.result = nextValueId();
                        zero.intImm = 0;
                        zero.type   = opTy ? opTy : checker_.context().getI32();
                        emit(zero);

                        Instruction sub;
                        sub.opcode = Opcode::Sub;
                        sub.result = nextValueId();
                        sub.op1    = zero.result;
                        sub.op2    = operand;
                        sub.type   = zero.type;
                        emit(sub);
                        return sub.result;
                    }
                }
                case UnaryOp::PreInc:
                case UnaryOp::PostInc:
                case UnaryOp::PreDec:
                case UnaryOp::PostDec: {
                    bool isPre = (un.op == UnaryOp::PreInc || un.op == UnaryOp::PreDec);

                    if (un.operand->kind == ExprKind::Field) {
                        auto& fe = static_cast<FieldExpr&>(*un.operand);
                        auto baseTy = checker_.getExprType(fe.object.get());
                        if (baseTy && baseTy->isReference()) baseTy = baseTy->elementType;
                        if (baseTy && baseTy->isSIMDVector()) {
                            ValueId vecPtr = getStructPointer(*fe.object);
                            const sema::Type* elemTy = baseTy->elementType ? baseTy->elementType : checker_.context().getF32();
                            int64_t lane = 0;
                            if (fe.fieldName == "y" || fe.fieldName == "g") lane = 1;
                            else if (fe.fieldName == "z" || fe.fieldName == "b") lane = 2;
                            else if (fe.fieldName == "w" || fe.fieldName == "a") lane = 3;

                            Instruction loadVec;
                            loadVec.opcode = Opcode::Load;
                            loadVec.result = nextValueId();
                            loadVec.op1    = vecPtr;
                            loadVec.type   = baseTy;
                            emit(loadVec);

                            Instruction ext;
                            ext.opcode = Opcode::VecExtract;
                            ext.result = nextValueId();
                            ext.op1    = loadVec.result;
                            ext.intImm = lane;
                            ext.type   = elemTy;
                            emit(ext);

                            ValueId updatedVal = emitScalarIncDec(ext.result, elemTy, un.op);

                            Instruction ins;
                            ins.opcode = Opcode::VecInsert;
                            ins.result = nextValueId();
                            ins.op1    = loadVec.result;
                            ins.op2    = updatedVal;
                            ins.intImm = lane;
                            ins.type   = baseTy;
                            emit(ins);

                            Instruction st;
                            st.opcode = Opcode::Store;
                            st.op1    = vecPtr;
                            st.op2    = ins.result;
                            emit(st);
                            return isPre ? updatedVal : ext.result;
                        }
                    } else if (un.operand->kind == ExprKind::Index) {
                        auto& idxExpr = static_cast<IndexExpr&>(*un.operand);
                        auto arrTy = checker_.getExprType(idxExpr.array.get());
                        if (arrTy && arrTy->isReference()) arrTy = arrTy->elementType;
                        if (arrTy && arrTy->isSIMDVector()) {
                            ValueId vecPtr = getStructPointer(*idxExpr.array);
                            ValueId idxVal = lowerExpr(*idxExpr.index);
                            ValueId idx32 = emitCastIfNeeded(idxVal, checker_.getExprType(idxExpr.index.get()), checker_.context().getI32());
                            const sema::Type* elemTy = arrTy->elementType ? arrTy->elementType : checker_.context().getF32();

                            Instruction loadVec;
                            loadVec.opcode = Opcode::Load;
                            loadVec.result = nextValueId();
                            loadVec.op1    = vecPtr;
                            loadVec.type   = arrTy;
                            emit(loadVec);

                            Instruction ext;
                            ext.opcode = Opcode::VecExtract;
                            ext.result = nextValueId();
                            ext.op1    = loadVec.result;
                            ext.op2    = idx32;
                            ext.type   = elemTy;
                            emit(ext);

                            ValueId updatedVal = emitScalarIncDec(ext.result, elemTy, un.op);

                            Instruction ins;
                            ins.opcode = Opcode::VecInsert;
                            ins.result = nextValueId();
                            ins.op1    = loadVec.result;
                            ins.op2    = updatedVal;
                            ins.op3    = idx32;
                            ins.type   = arrTy;
                            emit(ins);

                            Instruction st;
                            st.opcode = Opcode::Store;
                            st.op1    = vecPtr;
                            st.op2    = ins.result;
                            emit(st);
                            return isPre ? updatedVal : ext.result;
                        }
                        if (arrTy && arrTy->isRecord()) {
                            ValueId objPtr = getStructPointer(*idxExpr.array);
                            ValueId idxVal = lowerExpr(*idxExpr.index);
                            std::string recName = arrTy->structName;
                            std::string getMethod = !idxExpr.overloadedMethod.empty() ? idxExpr.overloadedMethod : "get";
                            const sema::MethodType* getM = arrTy->findMethod(getMethod, 1);
                            if (!getM && getMethod != "get") getM = arrTy->findMethod("get", 1);
                            const sema::Type* elemTy = (getM && getM->returnType) ? getM->returnType : checker_.getExprType(un.operand.get());
                            if (!elemTy) elemTy = checker_.context().getI32();

                            Instruction getCall;
                            getCall.opcode   = Opcode::Call;
                            getCall.result   = nextValueId();
                            getCall.type     = elemTy;
                            getCall.strImm   = sema::mangleMethodName(
                                (getM && !getM->definingClass.empty()) ? getM->definingClass : recName,
                                getM ? getM->name : getMethod,
                                1);
                            getCall.callArgs = { objPtr, idxVal };
                            emit(getCall);

                            if (elemTy->isReference()) {
                                const sema::Type* innerTy = elemTy->elementType ? elemTy->elementType : checker_.context().getI32();
                                Instruction loadRef;
                                loadRef.opcode = Opcode::Load;
                                loadRef.result = nextValueId();
                                loadRef.op1    = getCall.result;
                                loadRef.type   = innerTy;
                                emit(loadRef);

                                ValueId updatedVal = emitScalarIncDec(loadRef.result, innerTy, un.op);
                                Instruction st;
                                st.opcode = Opcode::Store;
                                st.op1    = getCall.result;
                                st.op2    = updatedVal;
                                emit(st);
                                return isPre ? updatedVal : loadRef.result;
                            }

                            ValueId updatedVal = emitScalarIncDec(getCall.result, elemTy, un.op);
                            const sema::MethodType* setM = arrTy->findMethod("set", 2);
                            std::string setRec = (setM && !setM->definingClass.empty()) ? setM->definingClass : recName;
                            Instruction setCall;
                            setCall.opcode   = Opcode::Call;
                            setCall.result   = InvalidValue;
                            setCall.type     = checker_.context().getVoid();
                            setCall.strImm   = sema::mangleMethodName(setRec, "set", 2);
                            setCall.callArgs = { objPtr, idxVal, updatedVal };
                            emit(setCall);
                            return isPre ? updatedVal : getCall.result;
                        }
                    }

                    auto [ptr, ty] = getLValuePointer(*un.operand);
                    if (ptr == InvalidValue) return InvalidValue;

                    Instruction load;
                    load.opcode = Opcode::Load;
                    load.result = nextValueId();
                    load.op1    = ptr;
                    load.type   = ty;
                    emit(load);

                    ValueId updatedVal = emitScalarIncDec(load.result, ty, un.op);

                    Instruction store;
                    store.opcode = Opcode::Store;
                    store.op1    = ptr;
                    store.op2    = updatedVal;
                    emit(store);

                    return isPre ? updatedVal : load.result;
                }
                case UnaryOp::Not: {
                    auto operand = lowerExpr(*un.operand);
                    Instruction inst;
                    inst.opcode = Opcode::Xor;
                    inst.result = nextValueId();
                    inst.op1    = operand;

                    Instruction one;
                    one.opcode = Opcode::BoolConst;
                    one.result = nextValueId();
                    one.intImm = 1;
                    one.type   = checker_.context().getBool();
                    emit(one);

                    inst.op2  = one.result;
                    inst.type = checker_.context().getBool();
                    emit(inst);
                    return inst.result;
                }
                case UnaryOp::BitNot: {
                    auto operand = lowerExpr(*un.operand);
                    Instruction minusOne;
                    minusOne.opcode = Opcode::IConst;
                    minusOne.result = nextValueId();
                    minusOne.intImm = -1;
                    minusOne.type   = opTy ? opTy : checker_.context().getI32();
                    emit(minusOne);

                    Instruction inst;
                    inst.opcode = Opcode::Xor;
                    inst.result = nextValueId();
                    inst.op1    = operand;
                    inst.op2    = minusOne.result;
                    inst.type   = minusOne.type;
                    emit(inst);
                    return inst.result;
                }
                case UnaryOp::AddrOf: {
                    auto [ptr, _] = getLValuePointer(*un.operand);
                    return ptr;
                }
                case UnaryOp::Deref: {
                    auto ptrVal = lowerExpr(*un.operand);
                    auto elemTy = checker_.getExprType(&expr);
                    Instruction load;
                    load.opcode = Opcode::Load;
                    load.result = nextValueId();
                    load.op1    = ptrVal;
                    load.type   = elemTy ? elemTy : checker_.context().getI32();
                    emit(load);
                    return load.result;
                }
                default:
                    return lowerExpr(*un.operand);
            }
        }
        case ExprKind::Assign: {
            auto& a = static_cast<AssignExpr&>(expr);

            auto applyScalarOp = [&](ValueId lhsVal, const sema::Type* elemTy, AssignOp op, ValueId rhsVal) -> ValueId {
                bool isFloat = elemTy && elemTy->isFloat();
                bool isUnsigned = elemTy && elemTy->isUnsignedInteger();
                Opcode binOp = Opcode::Add;
                switch (op) {
                    case AssignOp::AddAssign: binOp = isFloat ? Opcode::FAdd : Opcode::Add; break;
                    case AssignOp::SubAssign: binOp = isFloat ? Opcode::FSub : Opcode::Sub; break;
                    case AssignOp::MulAssign: binOp = isFloat ? Opcode::FMul : Opcode::Mul; break;
                    case AssignOp::DivAssign: binOp = isFloat ? Opcode::FDiv : (isUnsigned ? Opcode::UDiv : Opcode::SDiv); break;
                    case AssignOp::ModAssign: binOp = isUnsigned ? Opcode::URem : Opcode::SRem; break;
                    case AssignOp::AndAssign: binOp = Opcode::And; break;
                    case AssignOp::OrAssign:  binOp = Opcode::Or; break;
                    case AssignOp::XorAssign: binOp = Opcode::Xor; break;
                    case AssignOp::ShlAssign: binOp = Opcode::Shl; break;
                    case AssignOp::ShrAssign: binOp = isUnsigned ? Opcode::LShr : Opcode::AShr; break;
                    default: break;
                }
                Instruction bin;
                bin.opcode = binOp;
                bin.result = nextValueId();
                bin.op1    = lhsVal;
                bin.op2    = rhsVal;
                bin.type   = elemTy;
                emit(bin);
                return bin.result;
            };

            // Evaluate LHS lvalue address BEFORE RHS (LTR evaluation order)
            if (a.target->kind == ExprKind::Identifier) {
                auto& id = static_cast<IdentifierExpr&>(*a.target);
                auto* b = lookupBinding(id.name);
                ValueId ptr = InvalidValue;
                const sema::Type* ty = nullptr;

                if (b) {
                    ptr = b->ptr;
                    ty  = b->type;
                    if (ty && ty->isReference() && ty->isRef()) {
                        Instruction loadRef;
                        loadRef.opcode = Opcode::Load;
                        loadRef.result = nextValueId();
                        loadRef.op1    = ptr;
                        loadRef.type   = ty;
                        emit(loadRef);
                        ptr = loadRef.result;
                        ty = ty->elementType;
                    }
                } else if (currentRecord_ && currentRecord_->findField(id.name)) {
                    int fIdx = currentRecord_->getFieldIndex(id.name);
                    auto f = currentRecord_->findField(id.name);
                    ty = f ? f->type : checker_.context().getI32();

                    Instruction gfp;
                    gfp.opcode = Opcode::GetFieldPtr;
                    gfp.result = nextValueId();
                    gfp.op1    = currentThisValue_;
                    gfp.intImm = fIdx;
                    gfp.type   = ty;
                    gfp.strImm = currentRecord_->structName;
                    emit(gfp);
                    ptr = gfp.result;
                } else {
                    auto git = globals_.find(id.name);
                    if (git != globals_.end()) {
                        Instruction gptr;
                        gptr.opcode = Opcode::GlobalPtr;
                        gptr.result = nextValueId();
                        gptr.strImm = git->second.name;
                        gptr.type   = checker_.context().getReference(git->second.type, false, true);
                        emit(gptr);
                        ptr = gptr.result;
                        ty  = git->second.type;
                    }
                }

                ValueId val = lowerExpr(*a.value);
                auto valTy = checker_.getExprType(a.value.get());
                if (a.op == AssignOp::Assign && ty && (ty->hasNonTrivialDestructor() || ty->isTask()) && ptr != InvalidValue) {
                    val = emitCastIfNeeded(val, valTy, ty);
                    markVariableReassigned(id.name, ptr, ty);
                    Instruction store;
                    store.opcode = Opcode::Store;
                    store.op1    = ptr;
                    store.op2    = val;
                    emit(store);
                    return val;
                }
                return emitCompoundAssign(ptr, ty, a.op, val, valTy);
            } else if (a.target->kind == ExprKind::Field) {
                auto& fe = static_cast<FieldExpr&>(*a.target);

                if (auto soaRes = tryEmitSoAFieldPtr(fe)) {
                    ValueId val = lowerExpr(*a.value);
                    auto valTy = checker_.getExprType(a.value.get());
                    return emitCompoundAssign(soaRes->first, soaRes->second, a.op, val, valTy);
                }

                auto baseTy = checker_.getExprType(fe.object.get());
                if (baseTy && baseTy->isReference()) baseTy = baseTy->elementType;

                if (baseTy && baseTy->isSIMDVector()) {
                    ValueId vecPtr = getStructPointer(*fe.object);
                    ValueId val = lowerExpr(*a.value);
                    auto valTy = checker_.getExprType(a.value.get());
                    const sema::Type* elemTy = baseTy->elementType ? baseTy->elementType : checker_.context().getF32();

                    uint32_t lane = 0;
                    if (fe.fieldName == "x" || fe.fieldName == "r") lane = 0;
                    else if (fe.fieldName == "y" || fe.fieldName == "g") lane = 1;
                    else if (fe.fieldName == "z" || fe.fieldName == "b") lane = 2;
                    else if (fe.fieldName == "w" || fe.fieldName == "a") lane = 3;

                    Instruction loadVec;
                    loadVec.opcode = Opcode::Load;
                    loadVec.result = nextValueId();
                    loadVec.op1    = vecPtr;
                    loadVec.type   = baseTy;
                    emit(loadVec);

                    ValueId rhsScalar = emitCastIfNeeded(val, valTy, elemTy);
                    ValueId newScalar = rhsScalar;
                    if (a.op != AssignOp::Assign) {
                        Instruction ext;
                        ext.opcode = Opcode::VecExtract;
                        ext.result = nextValueId();
                        ext.op1    = loadVec.result;
                        ext.intImm = static_cast<int64_t>(lane);
                        ext.type   = elemTy;
                        emit(ext);
                        newScalar = applyScalarOp(ext.result, elemTy, a.op, rhsScalar);
                    }

                    Instruction ins;
                    ins.opcode = Opcode::VecInsert;
                    ins.result = nextValueId();
                    ins.op1    = loadVec.result;
                    ins.op2    = newScalar;
                    ins.intImm = static_cast<int64_t>(lane);
                    ins.type   = baseTy;
                    emit(ins);

                    Instruction st;
                    st.opcode = Opcode::Store;
                    st.op1    = vecPtr;
                    st.op2    = ins.result;
                    emit(st);
                    return newScalar;
                }

                auto structPtr = getStructPointer(*fe.object);
                int fieldIdx = baseTy ? baseTy->getFieldIndex(fe.fieldName) : 0;
                auto f = baseTy ? baseTy->findField(fe.fieldName) : nullptr;
                auto fieldTy = f ? f->type : checker_.context().getI32();

                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1    = structPtr;
                gfp.intImm = fieldIdx;
                gfp.type   = fieldTy;
                gfp.strImm = baseTy ? baseTy->structName : "";
                emit(gfp);

                ValueId val = lowerExpr(*a.value);
                auto valTy = checker_.getExprType(a.value.get());
                return emitCompoundAssign(gfp.result, fieldTy, a.op, val, valTy);
            } else if (a.target->kind == ExprKind::Index) {
                auto& idxExpr = static_cast<IndexExpr&>(*a.target);
                auto arrTy = checker_.getExprType(idxExpr.array.get());
                if (arrTy && arrTy->isReference()) arrTy = arrTy->elementType;

                if (arrTy && arrTy->isSIMDVector()) {
                    ValueId vecPtr = getStructPointer(*idxExpr.array);
                    ValueId idxVal = lowerExpr(*idxExpr.index);
                    ValueId idx32 = emitCastIfNeeded(idxVal, checker_.getExprType(idxExpr.index.get()), checker_.context().getI32());
                    ValueId val = lowerExpr(*a.value);
                    auto valTy = checker_.getExprType(a.value.get());
                    const sema::Type* elemTy = arrTy->elementType ? arrTy->elementType : checker_.context().getF32();

                    Instruction loadVec;
                    loadVec.opcode = Opcode::Load;
                    loadVec.result = nextValueId();
                    loadVec.op1    = vecPtr;
                    loadVec.type   = arrTy;
                    emit(loadVec);

                    ValueId rhsScalar = emitCastIfNeeded(val, valTy, elemTy);
                    ValueId newScalar = rhsScalar;
                    if (a.op != AssignOp::Assign) {
                        Instruction ext;
                        ext.opcode = Opcode::VecExtract;
                        ext.result = nextValueId();
                        ext.op1    = loadVec.result;
                        ext.op2    = idx32;
                        ext.type   = elemTy;
                        emit(ext);
                        newScalar = applyScalarOp(ext.result, elemTy, a.op, rhsScalar);
                    }

                    Instruction ins;
                    ins.opcode = Opcode::VecInsert;
                    ins.result = nextValueId();
                    ins.op1    = loadVec.result;
                    ins.op2    = newScalar;
                    ins.op3    = idx32;
                    ins.type   = arrTy;
                    emit(ins);

                    Instruction st;
                    st.opcode = Opcode::Store;
                    st.op1    = vecPtr;
                    st.op2    = ins.result;
                    emit(st);
                    return newScalar;
                }

                if (arrTy && arrTy->isRecord()) {
                    auto objPtr = getStructPointer(*idxExpr.array);
                    auto idxVal = lowerExpr(*idxExpr.index);
                    ValueId val = lowerExpr(*a.value);
                    auto valTy = checker_.getExprType(a.value.get());
                    std::string recName = arrTy->structName;

                    ValueId storedVal = val;
                    if (a.op != AssignOp::Assign) {
                        std::string getMethod = !idxExpr.overloadedMethod.empty() ? idxExpr.overloadedMethod : "get";
                        const sema::MethodType* getM = arrTy->findMethod(getMethod, 1);
                        if (!getM && getMethod != "get") getM = arrTy->findMethod("get", 1);
                        const sema::Type* elemTy = (getM && getM->returnType) ? getM->returnType : checker_.getExprType(&expr);
                        if (!elemTy) elemTy = valTy ? valTy : checker_.context().getI32();

                        Instruction getCall;
                        getCall.opcode = Opcode::Call;
                        getCall.result = nextValueId();
                        getCall.type   = elemTy;
                        getCall.strImm = sema::mangleMethodName(
                            (getM && !getM->definingClass.empty()) ? getM->definingClass : recName,
                            getM ? getM->name : getMethod,
                            1);
                        getCall.callArgs = { objPtr, idxVal };
                        emit(getCall);

                        if (elemTy->isReference()) {
                            return emitCompoundAssign(getCall.result, elemTy->elementType, a.op, val, valTy);
                        }
                        ValueId castedRhs = emitCastIfNeeded(val, valTy, elemTy);
                        storedVal = applyScalarOp(getCall.result, elemTy, a.op, castedRhs);
                    }

                    const sema::MethodType* setM = arrTy->findMethod("set", 2);
                    std::string setRec = (setM && !setM->definingClass.empty()) ? setM->definingClass : recName;
                    Instruction callInst;
                    callInst.opcode = Opcode::Call;
                    callInst.result = InvalidValue;
                    callInst.type   = checker_.context().getVoid();
                    callInst.strImm = sema::mangleMethodName(setRec, "set", 2);
                    callInst.callArgs = { objPtr, idxVal, storedVal };
                    emit(callInst);
                    return storedVal;
                }

                if (arrTy && arrTy->isSlab()) {
                    auto slabPtr = getStructPointer(*idxExpr.array);
                    auto hVal = lowerExpr(*idxExpr.index);
                    ValueId val = lowerExpr(*a.value);
                    auto valTy = checker_.getExprType(a.value.get());
                    auto elemTy = checker_.getExprType(&expr);

                    Instruction getInst;
                    getInst.opcode = Opcode::SlabGet;
                    getInst.result = nextValueId();
                    getInst.type   = checker_.context().getReference(elemTy);
                    getInst.op1    = slabPtr;
                    getInst.op2    = hVal;
                    emit(getInst);

                    return emitCompoundAssign(getInst.result, elemTy, a.op, val, valTy);
                }

                auto arrVal = lowerExpr(*idxExpr.array);
                auto idxVal = lowerExpr(*idxExpr.index);
                ValueId val = lowerExpr(*a.value);
                auto valTy = checker_.getExprType(a.value.get());
                auto elemTy = checker_.getExprType(&expr);

                if (a.op == AssignOp::Assign || (!elemTy || !elemTy->isPointer())) {
                    val = emitCastIfNeeded(val, valTy, elemTy);
                }

                if (arrTy && (arrTy->isArrayView() || arrTy->arraySize >= 0)) {
                    Instruction chk;
                    chk.opcode = Opcode::BoundsCheck;
                    chk.op1    = idxVal;
                    chk.op2    = arrVal;
                    emit(chk);
                }

                if (a.op != AssignOp::Assign) {
                    Instruction load;
                    load.opcode = Opcode::ArrayLoad;
                    load.result = nextValueId();
                    load.op1    = arrVal;
                    load.op2    = idxVal;
                    load.type   = elemTy;
                    emit(load);

                    if (elemTy && elemTy->isPointer() && (a.op == AssignOp::AddAssign || a.op == AssignOp::SubAssign)) {
                        ValueId stepVal = val;
                        if (a.op == AssignOp::SubAssign) {
                            Instruction zeroConst;
                            zeroConst.opcode = Opcode::IConst;
                            zeroConst.result = nextValueId();
                            zeroConst.intImm = 0;
                            zeroConst.type   = valTy ? valTy : checker_.context().getI64();
                            emit(zeroConst);

                            Instruction neg;
                            neg.opcode = Opcode::Sub;
                            neg.result = nextValueId();
                            neg.op1    = zeroConst.result;
                            neg.op2    = val;
                            neg.type   = valTy ? valTy : checker_.context().getI64();
                            emit(neg);
                            stepVal = neg.result;
                        }
                        Instruction gep;
                        gep.opcode = Opcode::GetArrayElemPtr;
                        gep.result = nextValueId();
                        gep.op1    = load.result;
                        gep.op2    = stepVal;
                        gep.type   = elemTy->elementType ? elemTy->elementType : checker_.context().getI8();
                        emit(gep);
                        val = gep.result;
                    } else {
                        val = applyScalarOp(load.result, elemTy, a.op, val);
                    }
                }

                Instruction store;
                store.opcode = Opcode::ArrayStore;
                store.op1    = arrVal;
                store.op2    = idxVal;
                store.op3    = val;
                emit(store);
                return val;
            } else if (a.target->kind == ExprKind::Unary &&
                       static_cast<UnaryExpr&>(*a.target).op == UnaryOp::Deref) {
                auto& un = static_cast<UnaryExpr&>(*a.target);
                auto ptrVal = lowerExpr(*un.operand);
                auto elemTy = checker_.getExprType(&expr);
                ValueId val = lowerExpr(*a.value);
                auto valTy = checker_.getExprType(a.value.get());
                return emitCompoundAssign(ptrVal, elemTy, a.op, val, valTy);
            } else if (a.target->kind == ExprKind::TupleIndex) {
                auto& tie = static_cast<TupleIndexExpr&>(*a.target);
                auto basePtr = getStructPointer(*tie.tuple);
                auto elemTy = checker_.getExprType(&expr);
                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1    = basePtr;
                gfp.intImm = static_cast<int64_t>(tie.index);
                gfp.type   = elemTy;
                emit(gfp);

                ValueId val = lowerExpr(*a.value);
                auto valTy = checker_.getExprType(a.value.get());
                return emitCompoundAssign(gfp.result, elemTy, a.op, val, valTy);
            } else {
                auto [ptr, elemTy] = getLValuePointer(*a.target);
                ValueId val = lowerExpr(*a.value);
                auto valTy = checker_.getExprType(a.value.get());
                if (ptr != InvalidValue) {
                    return emitCompoundAssign(ptr, elemTy, a.op, val, valTy);
                }
                return val;
            }
        }
        case ExprKind::Call: {
            auto& call = static_cast<CallExpr&>(expr);

            if (call.callee == "move" && call.args.size() == 1) {
                if (call.args[0]->kind == ast::ExprKind::Identifier) {
                    const auto& id = static_cast<const ast::IdentifierExpr&>(*call.args[0]);
                    markVariableMoved(id.name);
                    auto* b = lookupBinding(id.name);
                    if (b && b->ptr != InvalidValue) {
                        Instruction load;
                        load.opcode = Opcode::Load;
                        load.result = nextValueId();
                        load.op1    = b->ptr;
                        load.type   = b->type;
                        emit(load);
                        return load.result;
                    }
                }
            }

            // Enum variant constructor with payload (e.g. Shape::Circle(r), Option::Some(x), Result::Ok(x))
            if (call.callee.find("::") != std::string::npos) {
                size_t colon = call.callee.find("::");
                std::string eName = call.callee.substr(0, colon);
                std::string vName = call.callee.substr(colon + 2);
                auto exprTy = checker_.getExprType(&expr);
                if (exprTy && exprTy->isEnum()) {
                    if (exprTy->isNicheOptimized) {
                        if (!call.args.empty()) {
                            return lowerExpr(*call.args[0]);
                        }
                    }
                    int varIdx = exprTy->getVariantIndex(vName);
                    if (varIdx >= 0) {
                        Instruction allocaInst;
                        allocaInst.opcode = Opcode::Alloca;
                        allocaInst.result = nextValueId();
                        allocaInst.type   = exprTy;
                        emit(allocaInst);

                        Instruction tagSet;
                        tagSet.opcode = Opcode::TagSet;
                        tagSet.op1    = allocaInst.result;
                        tagSet.type   = exprTy;
                        tagSet.intImm = varIdx;
                        emit(tagSet);

                        const auto& variant = exprTy->enumVariants[varIdx];
                        int64_t currentOffset = 0;
                        for (size_t i = 0; i < call.args.size(); ++i) {
                            auto val = lowerExpr(*call.args[i]);
                            auto argTy = checker_.getExprType(call.args[i].get());
                            const sema::Type* pTy = (i < variant.payloadTypes.size()) ? variant.payloadTypes[i] : argTy;
                            if (pTy) {
                                val = emitCastIfNeeded(val, argTy, pTy);
                                size_t a = pTy->alignment();
                                if (a == 0) a = 1;
                                currentOffset = (currentOffset + a - 1) & ~(a - 1);
                            }

                            Instruction gfp;
                            gfp.opcode = Opcode::VariantPayloadPtr;
                            gfp.result = nextValueId();
                            gfp.op1    = allocaInst.result;
                            gfp.intImm = static_cast<int64_t>(i);
                            gfp.intImm2 = currentOffset;
                            gfp.type   = exprTy;
                            emit(gfp);

                            Instruction store;
                            store.opcode = Opcode::Store;
                            store.op1    = gfp.result;
                            store.op2    = val;
                            emit(store);

                            if (pTy) {
                                currentOffset += pTy->size();
                            }
                        }

                        Instruction load;
                        load.opcode = Opcode::Load;
                        load.result = nextValueId();
                        load.op1    = allocaInst.result;
                        load.type   = exprTy;
                        emit(load);
                        return load.result;
                    }
                }
            }

            // SIMD vector builtins: reduce_add, dot_product
            if (call.callee == "reduce_add" || call.callee == "__builtin_reduce_add") {
                auto argVal = lowerExpr(*call.args[0]);
                auto retTy = checker_.getExprType(&expr);
                Instruction red;
                red.opcode = Opcode::VecReduceAdd;
                red.result = nextValueId();
                red.op1    = argVal;
                red.type   = retTy;
                emit(red);
                return red.result;
            }

            if (call.callee == "dot_product" || call.callee == "__builtin_dot_product") {
                auto a1Val = lowerExpr(*call.args[0]);
                auto a2Val = lowerExpr(*call.args[1]);
                auto retTy = checker_.getExprType(&expr);
                Instruction dot;
                dot.opcode = Opcode::VecDot;
                dot.result = nextValueId();
                dot.op1    = a1Val;
                dot.op2    = a2Val;
                dot.type   = retTy;
                emit(dot);
                return dot.result;
            }

            // Builtin __benchmark_start() and __benchmark_elapsed_ms()
            if (call.callee == "__benchmark_start") {
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = InvalidValue;
                ci.type   = checker_.context().getVoid();
                ci.strImm = "__tamarin_benchmark_start";
                emit(ci);
                return InvalidValue;
            }
            if (call.callee == "__benchmark_elapsed_ms" || call.callee == "__benchmark_stop") {
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getF64();
                ci.strImm = "__tamarin_benchmark_elapsed_ms";
                emit(ci);
                return ci.result;
            }
            if (call.callee == "__f64_to_bits" || call.callee == "__double_to_bits") {
                auto arg = lowerExpr(*call.args[0]);
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getU64();
                ci.strImm = "__tamarin_f64_to_bits";
                ci.callArgs.push_back(arg);
                emit(ci);
                return ci.result;
            }

            if (call.callee == "ctz" || call.callee == "__builtin_ctz" ||
                call.callee == "clz" || call.callee == "__builtin_clz" ||
                call.callee == "popcount" || call.callee == "__builtin_popcount" ||
                call.callee == "popcnt" || call.callee == "__builtin_popcnt") {
                auto arg = lowerExpr(*call.args[0]);
                auto argTy = checker_.getExprType(call.args[0].get());
                bool is64 = (argTy && argTy->size() == 8);
                std::string calleeName;
                if (call.callee.find("ctz") != std::string::npos) {
                    calleeName = is64 ? "__tamarin_ctz64" : "__tamarin_ctz32";
                } else if (call.callee.find("clz") != std::string::npos) {
                    calleeName = is64 ? "__tamarin_clz64" : "__tamarin_clz32";
                } else {
                    calleeName = is64 ? "__tamarin_popcount64" : "__tamarin_popcount32";
                }
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getI32();
                ci.strImm = calleeName;
                ci.callArgs.push_back(arg);
                emit(ci);
                return ci.result;
            }

            if (call.callee == "bitrev" || call.callee == "__builtin_bitrev" ||
                call.callee == "bitreverse" || call.callee == "__builtin_bitreverse") {
                auto arg = lowerExpr(*call.args[0]);
                auto argTy = checker_.getExprType(call.args[0].get());
                bool is64 = (argTy && argTy->size() == 8);
                std::string calleeName = is64 ? "__tamarin_bitrev64" : "__tamarin_bitrev32";
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = is64 ? checker_.context().getI64() : checker_.context().getI32();
                ci.strImm = calleeName;
                ci.callArgs.push_back(arg);
                emit(ci);
                return ci.result;
            }

            if (call.callee == "bswap" || call.callee == "__builtin_bswap") {
                auto arg = lowerExpr(*call.args[0]);
                auto argTy = checker_.getExprType(call.args[0].get());
                bool is64 = (argTy && argTy->size() == 8);
                std::string calleeName = is64 ? "__tamarin_bswap64" : "__tamarin_bswap32";
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = is64 ? checker_.context().getI64() : checker_.context().getI32();
                ci.strImm = calleeName;
                ci.callArgs.push_back(arg);
                emit(ci);
                return ci.result;
            }

            if (call.callee == "__builtin_hash" || call.callee == "hash") {
                auto arg = lowerExpr(*call.args[0]);
                auto argTy = checker_.getExprType(call.args[0].get());
                std::string calleeName = "__tamarin_hash32";
                if (argTy) {
                    if (argTy->isArrayView()) {
                        calleeName = "__tamarin_hash_view";
                    } else if (argTy->isFloat()) {
                        calleeName = (argTy->kind == sema::TypeKind::F64) ? "__tamarin_hash_f64" : "__tamarin_hash_f32";
                    } else if (argTy->size() == 8) {
                        calleeName = "__tamarin_hash64";
                    } else {
                        calleeName = "__tamarin_hash32";
                    }
                }
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getI32();
                ci.strImm = calleeName;
                ci.callArgs.push_back(arg);
                emit(ci);
                return ci.result;
            }

            if (call.callee == "sqrtf" || call.callee == "__builtin_sqrtf" ||
                call.callee == "sqrt" || call.callee == "__builtin_sqrt" ||
                call.callee == "std::math::sqrtf" || call.callee == "math::sqrtf") {
                auto arg = lowerExpr(*call.args[0]);
                auto argTy = checker_.getExprType(call.args[0].get());
                bool is64 = (call.callee == "sqrt" || call.callee == "__builtin_sqrt" || (argTy && argTy->kind == sema::TypeKind::F64));
                std::string calleeName = is64 ? "__tamarin_sqrt" : "__tamarin_sqrtf";
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = is64 ? checker_.context().getF64() : checker_.context().getF32();
                ci.strImm = calleeName;
                ci.callArgs.push_back(arg);
                emit(ci);
                return ci.result;
            }

            // Builtin len()
            if (call.callee == "len") {
                auto arg = lowerExpr(*call.args[0]);
                Instruction getLen;
                getLen.opcode = Opcode::GetLen;
                getLen.result = nextValueId();
                getLen.op1    = arg;
                getLen.type   = checker_.context().getUsize();
                emit(getLen);
                return getLen.result;
            }

            // Builtin println()
            if (call.callee == "println" || call.callee == "io::println" || call.callee == "__builtin_println") {
                if (call.args.empty()) {
                    Instruction ci;
                    ci.opcode = Opcode::Call;
                    ci.result = InvalidValue;
                    ci.type   = checker_.context().getVoid();
                    ci.strImm = "__tamarin_println_void";
                    emit(ci);
                    return InvalidValue;
                }
                for (auto& arg : call.args) {
                    auto argVal = lowerExpr(*arg);
                    auto argTy = checker_.getExprType(arg.get());
                    Instruction ci;
                    ci.opcode = Opcode::Call;
                    ci.result = InvalidValue;
                    ci.type   = checker_.context().getVoid();
                    if (!argTy || argTy->isArrayView() || argTy->isArray()) {
                        ci.strImm = "__tamarin_println_str";
                        ci.callArgs.push_back(argVal);
                    } else if (argTy->isPointer()) {
                        ci.strImm = "__tamarin_println_cstr";
                        ci.callArgs.push_back(argVal);
                    } else if (argTy->isBool()) {
                        ci.strImm = "__tamarin_println_bool";
                        ci.callArgs.push_back(argVal);
                    } else if (argTy->isFloat()) {
                        if (argTy->bitWidth() == 32) {
                            Instruction castInst;
                            castInst.opcode = Opcode::Cast;
                            castInst.result = nextValueId();
                            castInst.type   = checker_.context().getF64();
                            castInst.op1    = argVal;
                            emit(castInst);
                            ci.callArgs.push_back(castInst.result);
                        } else {
                            ci.callArgs.push_back(argVal);
                        }
                        ci.strImm = "__tamarin_println_float";
                    } else if (argTy->isInteger() && argTy->bitWidth() == 64) {
                        ci.strImm = "__tamarin_println_i64";
                        ci.callArgs.push_back(argVal);
                    } else {
                        if (argTy->isInteger() && argTy->bitWidth() < 32) {
                            Instruction castInst;
                            castInst.opcode = Opcode::Cast;
                            castInst.result = nextValueId();
                            castInst.type   = checker_.context().getI32();
                            castInst.op1    = argVal;
                            emit(castInst);
                            ci.callArgs.push_back(castInst.result);
                        } else {
                            ci.callArgs.push_back(argVal);
                        }
                        ci.strImm = "__tamarin_println_int";
                    }
                    emit(ci);
                }
                return InvalidValue;
            }

            // Builtin print()
            if (call.callee == "print" || call.callee == "io::print" || call.callee == "__builtin_print") {
                for (auto& arg : call.args) {
                    auto argVal = lowerExpr(*arg);
                    auto argTy = checker_.getExprType(arg.get());
                    Instruction ci;
                    ci.opcode = Opcode::Call;
                    ci.result = InvalidValue;
                    ci.type   = checker_.context().getVoid();
                    if (!argTy || argTy->isArrayView() || argTy->isArray()) {
                        ci.strImm = "__tamarin_print_str";
                        ci.callArgs.push_back(argVal);
                    } else if (argTy->isPointer()) {
                        ci.strImm = "__tamarin_print_cstr";
                        ci.callArgs.push_back(argVal);
                    } else if (argTy->isBool()) {
                        ci.strImm = "__tamarin_print_bool";
                        ci.callArgs.push_back(argVal);
                    } else if (argTy->isFloat()) {
                        if (argTy->bitWidth() == 32) {
                            Instruction castInst;
                            castInst.opcode = Opcode::Cast;
                            castInst.result = nextValueId();
                            castInst.type   = checker_.context().getF64();
                            castInst.op1    = argVal;
                            emit(castInst);
                            ci.callArgs.push_back(castInst.result);
                        } else {
                            ci.callArgs.push_back(argVal);
                        }
                        ci.strImm = "__tamarin_print_float";
                    } else if (argTy->isInteger() && argTy->bitWidth() == 64) {
                        ci.strImm = "__tamarin_print_i64";
                        ci.callArgs.push_back(argVal);
                    } else {
                        if (argTy->isInteger() && argTy->bitWidth() < 32) {
                            Instruction castInst;
                            castInst.opcode = Opcode::Cast;
                            castInst.result = nextValueId();
                            castInst.type   = checker_.context().getI32();
                            castInst.op1    = argVal;
                            emit(castInst);
                            ci.callArgs.push_back(castInst.result);
                        } else {
                            ci.callArgs.push_back(argVal);
                        }
                        ci.strImm = "__tamarin_print_int";
                    }
                    emit(ci);
                }
                return InvalidValue;
            }

            // Builtin getInput() and readLine()
            if (call.callee == "getInput" || call.callee == "io::getInput" || call.callee == "__builtin_get_input" ||
                call.callee == "readLine" || call.callee == "io::readLine") {
                if (call.args.empty()) {
                    Instruction ci;
                    ci.opcode = Opcode::Call;
                    ci.result = nextValueId();
                    ci.type   = checker_.context().getArrayView(checker_.context().getU8(), /*isConst=*/true);
                    ci.strImm = "__tamarin_get_input";
                    emit(ci);
                    return ci.result;
                }
                auto bVal = lowerExpr(*call.args[0]);
                ValueId maxBytesVal = InvalidValue;
                if (call.args.size() >= 2) {
                    maxBytesVal = lowerExpr(*call.args[1]);
                } else {
                    Instruction getLenInst;
                    getLenInst.opcode = Opcode::GetLen;
                    getLenInst.result = nextValueId();
                    getLenInst.op1    = bVal;
                    getLenInst.type   = checker_.context().getUsize();
                    emit(getLenInst);
                    maxBytesVal = getLenInst.result;
                }
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getI32();
                ci.strImm = "__tamarin_get_input_buf";
                ci.callArgs = {bVal, maxBytesVal};
                emit(ci);
                return ci.result;
            }

            // Builtin file operations
            if (call.callee == "openFile" || call.callee == "io::openFile" || call.callee == "file::open" || call.callee == "__builtin_file_open") {
                auto pVal = lowerExpr(*call.args[0]);
                auto mVal = lowerExpr(*call.args[1]);
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getI64();
                ci.strImm = "__tamarin_file_open";
                ci.callArgs = {pVal, mVal};
                emit(ci);
                return ci.result;
            }
            if (call.callee == "closeFile" || call.callee == "io::closeFile" || call.callee == "file::close" || call.callee == "__builtin_file_close") {
                auto hVal = lowerExpr(*call.args[0]);
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getI32();
                ci.strImm = "__tamarin_file_close";
                ci.callArgs = {hVal};
                emit(ci);
                return ci.result;
            }
            if (call.callee == "readFile" || call.callee == "io::readFile" || call.callee == "file::read" || call.callee == "__builtin_read_file") {
                auto pVal = lowerExpr(*call.args[0]);
                auto bVal = lowerExpr(*call.args[1]);
                auto mVal = lowerExpr(*call.args[2]);
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getI32();
                ci.strImm = "__tamarin_read_file";
                ci.callArgs = {pVal, bVal, mVal};
                emit(ci);
                return ci.result;
            }
            if (call.callee == "writeFile" || call.callee == "io::writeFile" || call.callee == "file::write" || call.callee == "__builtin_write_file") {
                auto pVal = lowerExpr(*call.args[0]);
                auto tVal = lowerExpr(*call.args[1]);
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getI32();
                ci.strImm = "__tamarin_write_file";
                ci.callArgs = {pVal, tVal};
                emit(ci);
                return ci.result;
            }
            if (call.callee == "appendFile" || call.callee == "io::appendFile" || call.callee == "file::append" || call.callee == "__builtin_append_file") {
                auto pVal = lowerExpr(*call.args[0]);
                auto tVal = lowerExpr(*call.args[1]);
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getI32();
                ci.strImm = "__tamarin_append_file";
                ci.callArgs = {pVal, tVal};
                emit(ci);
                return ci.result;
            }
            if (call.callee == "fileExists" || call.callee == "io::fileExists" || call.callee == "file::exists" || call.callee == "__builtin_file_exists") {
                auto pVal = lowerExpr(*call.args[0]);
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getBool();
                ci.strImm = "__tamarin_file_exists";
                ci.callArgs = {pVal};
                emit(ci);
                return ci.result;
            }
            if (call.callee == "removeFile" || call.callee == "io::removeFile" || call.callee == "file::remove" || call.callee == "__builtin_file_remove") {
                auto pVal = lowerExpr(*call.args[0]);
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getI32();
                ci.strImm = "__tamarin_file_remove";
                ci.callArgs = {pVal};
                emit(ci);
                return ci.result;
            }
            if (call.callee == "fileRead" || call.callee == "__builtin_file_read") {
                auto hVal = lowerExpr(*call.args[0]);
                auto bVal = lowerExpr(*call.args[1]);
                auto mVal = lowerExpr(*call.args[2]);
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getI32();
                ci.strImm = "__tamarin_file_read";
                ci.callArgs = {hVal, bVal, mVal};
                emit(ci);
                return ci.result;
            }
            if (call.callee == "fileWrite" || call.callee == "__builtin_file_write") {
                auto hVal = lowerExpr(*call.args[0]);
                auto tVal = lowerExpr(*call.args[1]);
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = nextValueId();
                ci.type   = checker_.context().getI32();
                ci.strImm = "__tamarin_file_write";
                ci.callArgs = {hVal, tVal};
                emit(ci);
                return ci.result;
            }
            if (call.callee == "fileFlush" || call.callee == "__builtin_file_flush") {
                auto hVal = lowerExpr(*call.args[0]);
                Instruction ci;
                ci.opcode = Opcode::Call;
                ci.result = InvalidValue;
                ci.type   = checker_.context().getVoid();
                ci.strImm = "__tamarin_file_flush";
                ci.callArgs = {hVal};
                emit(ci);
                return InvalidValue;
            }

            // Dynamic Heap & Memory Builtins
            if (call.callee == "__builtin_alloc" || call.callee == "mem::alloc") {
                auto cntVal = lowerExpr(*call.args[0]);
                auto resTy = checker_.getExprType(&expr);
                Instruction mi;
                mi.opcode = Opcode::MemAlloc;
                mi.result = nextValueId();
                mi.type   = resTy;
                mi.op1    = cntVal;
                emit(mi);
                return mi.result;
            }
            if (call.callee == "__builtin_realloc" || call.callee == "mem::realloc") {
                auto sliceVal = lowerExpr(*call.args[0]);
                auto cntVal = lowerExpr(*call.args[1]);
                auto resTy = checker_.getExprType(&expr);
                Instruction mi;
                mi.opcode = Opcode::MemRealloc;
                mi.result = nextValueId();
                mi.type   = resTy;
                mi.op1    = sliceVal;
                mi.op2    = cntVal;
                emit(mi);
                return mi.result;
            }
            if (call.callee == "__builtin_free" || call.callee == "mem::free") {
                auto sliceVal = lowerExpr(*call.args[0]);
                Instruction mi;
                mi.opcode = Opcode::MemFree;
                mi.op1    = sliceVal;
                emit(mi);
                return InvalidValue;
            }
            if (call.callee == "__builtin_memcpy" || call.callee == "mem::copy") {
                auto dstVal = lowerExpr(*call.args[0]);
                auto dstOff = lowerExpr(*call.args[1]);
                auto srcVal = lowerExpr(*call.args[2]);
                auto srcOff = lowerExpr(*call.args[3]);
                auto cntVal = lowerExpr(*call.args[4]);
                auto dstTy = checker_.getExprType(call.args[0].get());
                const sema::Type* elemTy = (dstTy && dstTy->elementType) ? dstTy->elementType : checker_.context().getI8();
                Instruction mi;
                mi.opcode = Opcode::MemCopy;
                mi.type   = elemTy;
                mi.callArgs = { dstVal, dstOff, srcVal, srcOff, cntVal };
                emit(mi);
                return InvalidValue;
            }
            if (call.callee == "__builtin_memmove" || call.callee == "mem::move") {
                auto dstVal = lowerExpr(*call.args[0]);
                auto dstOff = lowerExpr(*call.args[1]);
                auto srcVal = lowerExpr(*call.args[2]);
                auto srcOff = lowerExpr(*call.args[3]);
                auto cntVal = lowerExpr(*call.args[4]);
                auto dstTy = checker_.getExprType(call.args[0].get());
                const sema::Type* elemTy = (dstTy && dstTy->elementType) ? dstTy->elementType : checker_.context().getI8();
                Instruction mi;
                mi.opcode = Opcode::MemMove;
                mi.type   = elemTy;
                mi.callArgs = { dstVal, dstOff, srcVal, srcOff, cntVal };
                emit(mi);
                return InvalidValue;
            }
            if (call.callee == "__builtin_memset" || call.callee == "mem::set") {
                auto dstVal = lowerExpr(*call.args[0]);
                auto dstOff = lowerExpr(*call.args[1]);
                auto valVal = lowerExpr(*call.args[2]);
                auto cntVal = lowerExpr(*call.args[3]);
                auto dstTy = checker_.getExprType(call.args[0].get());
                const sema::Type* elemTy = (dstTy && dstTy->elementType) ? dstTy->elementType : checker_.context().getI8();
                Instruction mi;
                mi.opcode = Opcode::MemSet;
                mi.type   = elemTy;
                mi.callArgs = { dstVal, dstOff, valVal, cntVal };
                emit(mi);
                return InvalidValue;
            }
            if (call.callee == "__builtin_get_unchecked" || call.callee == "mem::get_unchecked") {
                auto sVal = lowerExpr(*call.args[0]);
                auto idxVal = lowerExpr(*call.args[1]);
                auto resTy = checker_.getExprType(&expr);
                Instruction li;
                li.opcode = Opcode::ArrayLoad;
                li.result = nextValueId();
                li.type   = resTy;
                li.op1    = sVal;
                li.op2    = idxVal;
                emit(li);
                return li.result;
            }
            if (call.callee == "__builtin_set_unchecked" || call.callee == "mem::set_unchecked") {
                auto sVal = lowerExpr(*call.args[0]);
                auto idxVal = lowerExpr(*call.args[1]);
                auto valVal = lowerExpr(*call.args[2]);
                const sema::Type* elemTy = nullptr;
                if (!call.typeArgs.empty()) {
                    elemTy = checker_.resolveType(*call.typeArgs[0]);
                } else {
                    auto arrTy = checker_.getExprType(call.args[0].get());
                    if (arrTy && arrTy->isReference()) arrTy = arrTy->elementType;
                    if (arrTy && arrTy->elementType) elemTy = arrTy->elementType;
                }
                auto valTy = checker_.getExprType(call.args[2].get());
                if (elemTy && valTy && !(*elemTy == *valTy)) {
                    valVal = emitCastIfNeeded(valVal, valTy, elemTy);
                }
                Instruction si;
                si.opcode = Opcode::ArrayStore;
                si.result = InvalidValue;
                si.type   = checker_.context().getVoid();
                si.op1    = sVal;
                si.op2    = idxVal;
                si.op3    = valVal;
                emit(si);
                return InvalidValue;
            }
            if (call.callee == "__builtin_drop_at") {
                const sema::Type* elemTy = !call.typeArgs.empty() ? checker_.resolveType(*call.typeArgs[0]) : nullptr;
                auto sVal = lowerExpr(*call.args[0]);
                auto idxVal = lowerExpr(*call.args[1]);
                if (!elemTy || !elemTy->hasNonTrivialDestructor()) {
                    return InvalidValue;
                }
                Instruction gep;
                gep.opcode = Opcode::GetArrayElemPtr;
                gep.result = nextValueId();
                gep.op1    = sVal;
                gep.op2    = idxVal;
                gep.type   = elemTy;
                emit(gep);
                emitDestroyValue(gep.result, elemTy);
                return InvalidValue;
            }
            if (call.callee == "__builtin_drop_slice") {
                const sema::Type* elemTy = !call.typeArgs.empty() ? checker_.resolveType(*call.typeArgs[0]) : nullptr;
                auto sVal = lowerExpr(*call.args[0]);
                auto cntVal = lowerExpr(*call.args[1]);
                if (!elemTy || !elemTy->hasNonTrivialDestructor()) {
                    return InvalidValue;
                }
                auto i64Ty = checker_.context().getI64();
                auto cntTy = checker_.getExprType(call.args[1].get());
                ValueId cnt64 = emitCastIfNeeded(cntVal, cntTy, i64Ty);
                Instruction idxPtr;
                idxPtr.opcode = Opcode::Alloca;
                idxPtr.result = nextValueId();
                idxPtr.type   = i64Ty;
                emit(idxPtr);
                Instruction initStore;
                initStore.opcode = Opcode::Store;
                initStore.op1    = idxPtr.result;
                initStore.op2    = cnt64;
                emit(initStore);

                auto condBB = currentFunction_->createBlock(nextLabel("drop_slice_cond"));
                auto bodyBB = currentFunction_->createBlock(nextLabel("drop_slice_body"));
                auto exitBB = currentFunction_->createBlock(nextLabel("drop_slice_exit"));
                Instruction jmpCond;
                jmpCond.opcode = Opcode::Jump;
                jmpCond.label1 = condBB->label;
                emit(jmpCond);

                setInsertBlock(condBB);
                Instruction cur;
                cur.opcode = Opcode::Load;
                cur.result = nextValueId();
                cur.op1    = idxPtr.result;
                cur.type   = i64Ty;
                emit(cur);
                Instruction gt0;
                gt0.opcode = Opcode::ICmpSGt;
                gt0.result = nextValueId();
                gt0.op1    = cur.result;
                gt0.op2    = emitIntConstant(0, i64Ty);
                gt0.type   = checker_.context().getBool();
                emit(gt0);
                Instruction br;
                br.opcode = Opcode::Branch;
                br.op1    = gt0.result;
                br.label1 = bodyBB->label;
                br.label2 = exitBB->label;
                emit(br);

                setInsertBlock(bodyBB);
                Instruction dec;
                dec.opcode = Opcode::Sub;
                dec.result = nextValueId();
                dec.op1    = cur.result;
                dec.op2    = emitIntConstant(1, i64Ty);
                dec.type   = i64Ty;
                emit(dec);
                Instruction storeDec;
                storeDec.opcode = Opcode::Store;
                storeDec.op1    = idxPtr.result;
                storeDec.op2    = dec.result;
                emit(storeDec);
                Instruction gep;
                gep.opcode = Opcode::GetArrayElemPtr;
                gep.result = nextValueId();
                gep.op1    = sVal;
                gep.op2    = dec.result;
                gep.type   = elemTy;
                emit(gep);
                emitDestroyValue(gep.result, elemTy);
                Instruction jmpBack;
                jmpBack.opcode = Opcode::Jump;
                jmpBack.label1 = condBB->label;
                emit(jmpBack);

                setInsertBlock(exitBB);
                return InvalidValue;
            }
            if (call.callee == "__builtin_atomic_load") {
                auto ptrVal = getStructPointer(*call.args[0]);
                auto valTy = checker_.getExprType(call.args[0].get());
                if (valTy && valTy->isReference()) valTy = valTy->elementType;
                if (!call.typeArgs.empty()) {
                    valTy = checker_.resolveType(*call.typeArgs[0]);
                }
                Instruction loadInst;
                loadInst.opcode = Opcode::AtomicLoad;
                loadInst.result = nextValueId();
                loadInst.op1    = ptrVal;
                loadInst.type   = valTy ? valTy : checker_.context().getI32();
                emit(loadInst);
                return loadInst.result;
            }
            if (call.callee == "__builtin_atomic_store") {
                auto ptrVal = getStructPointer(*call.args[0]);
                auto valId = lowerExpr(*call.args[1]);
                auto valTy = checker_.getExprType(call.args[1].get());
                Instruction storeInst;
                storeInst.opcode = Opcode::AtomicStore;
                storeInst.op1    = ptrVal;
                storeInst.op2    = valId;
                storeInst.type   = valTy;
                emit(storeInst);
                return InvalidValue;
            }
            if (call.callee == "__builtin_atomic_add" || call.callee == "__builtin_atomic_sub") {
                auto ptrVal = getStructPointer(*call.args[0]);
                auto valId = lowerExpr(*call.args[1]);
                auto valTy = checker_.getExprType(call.args[0].get());
                if (valTy && valTy->isReference()) valTy = valTy->elementType;
                if (!call.typeArgs.empty()) {
                    valTy = checker_.resolveType(*call.typeArgs[0]);
                }
                Instruction rmwInst;
                rmwInst.opcode = Opcode::AtomicRMW;
                rmwInst.result = nextValueId();
                rmwInst.op1    = ptrVal;
                rmwInst.op2    = valId;
                rmwInst.type   = valTy;
                rmwInst.intImm = (call.callee == "__builtin_atomic_sub") ? 1 : 0;
                emit(rmwInst);
                return rmwInst.result;
            }
            if (call.callee == "__builtin_atomic_cmpxchg") {
                auto ptrVal = getStructPointer(*call.args[0]);
                auto expVal = lowerExpr(*call.args[1]);
                auto desVal = lowerExpr(*call.args[2]);
                Instruction cmpxInst;
                cmpxInst.opcode = Opcode::AtomicCmpXchg;
                cmpxInst.result = nextValueId();
                cmpxInst.op1    = ptrVal;
                cmpxInst.op2    = expVal;
                cmpxInst.op3    = desVal;
                cmpxInst.type   = checker_.context().getBool();
                emit(cmpxInst);
                return cmpxInst.result;
            }

            auto sym = checker_.symbols().lookup(call.callee);
            const sema::Type* fnTy = sym ? sym->type : checker_.findGlobalFunction(call.callee);

            // If not a global function, check if it's an unqualified method call on 'this'
            const sema::MethodType* thisMethod = nullptr;
            if (!fnTy && !call.calleeExpr && currentRecord_) {
                thisMethod = currentRecord_->findMethod(call.callee, call.args.size());
                if (!thisMethod) {
                    thisMethod = currentRecord_->findMethod(call.callee);
                }
            }

            // Rvalue constructor syntax `Vec2(1, 2)` without `new`
            if (!fnTy && !thisMethod && !call.calleeExpr) {
                if (const sema::Type* recTy = checker_.context().findRecord(call.callee)) {
                    return lowerConstructRecord(*recTy, call.args);
                }
            }

            std::vector<ValueId> args;
            if (thisMethod) {
                args.push_back(currentThisValue_); // this receiver
                for (size_t i = 0; i < call.args.size(); ++i) {
                    const sema::Type* expectedParamTy = (i < thisMethod->paramTypes.size()) ? thisMethod->paramTypes[i] : nullptr;
                    args.push_back(lowerCallArg(*call.args[i], expectedParamTy));
                }

                auto retTy = checker_.getExprType(&expr);
                if (thisMethod->isAsync && retTy && !retTy->isTask()) {
                    retTy = checker_.context().getTask(retTy);
                }
                if (thisMethod->isVirtual) {
                    Instruction cv;
                    cv.opcode   = Opcode::CallVirtual;
                    cv.result   = (retTy && !retTy->isVoid()) ? nextValueId() : InvalidValue;
                    cv.type     = retTy;
                    cv.op1      = currentThisValue_;
                    cv.intImm   = thisMethod->vtableSlot;
                    cv.strImm   = call.callee;
                    cv.callArgs = std::move(args);
                    emit(cv);
                    return cv.result;
                } else {
                    std::string recName = (thisMethod && !thisMethod->definingClass.empty()) ? thisMethod->definingClass : currentRecord_->structName;
                    Instruction callInst;
                    callInst.opcode   = Opcode::Call;
                    callInst.result   = (retTy && !retTy->isVoid()) ? nextValueId() : InvalidValue;
                    callInst.type     = retTy;
                    callInst.strImm   = sema::mangleMethodName(recName, call.callee, call.args.size());
                    callInst.callArgs = std::move(args);
                    emit(callInst);
                    return callInst.result;
                }
            } else {
                ValueId indirectFnPtr = InvalidValue;
                if (call.calleeExpr) {
                    indirectFnPtr = lowerExpr(*call.calleeExpr);
                    fnTy = checker_.getExprType(call.calleeExpr.get());
                } else {
                    auto* b = lookupBinding(call.callee);
                    if (b && b->type && b->type->isFunction()) {
                        Instruction loadFn;
                        loadFn.opcode = Opcode::Load;
                        loadFn.result = nextValueId();
                        loadFn.op1    = b->ptr;
                        loadFn.type   = b->type;
                        emit(loadFn);
                        indirectFnPtr = loadFn.result;
                    }
                }

                for (size_t i = 0; i < call.args.size(); ++i) {
                    const sema::Type* expectedParamTy = (fnTy && i < fnTy->paramTypes.size()) ? fnTy->paramTypes[i] : nullptr;
                    args.push_back(lowerCallArg(*call.args[i], expectedParamTy));
                }

                auto retTy = checker_.getExprType(&expr);
                if (sym && sym->isAsync) {
                    retTy = checker_.context().getTask(fnTy ? fnTy->returnType : checker_.context().getVoid());
                } else if (fnTy && fnTy->returnType && fnTy->returnType->isReference()) {
                    retTy = fnTy->returnType;
                }
                Instruction callInst;
                callInst.opcode   = Opcode::Call;
                callInst.result   = (retTy && !retTy->isVoid()) ? nextValueId() : InvalidValue;
                callInst.type     = retTy;
                if (indirectFnPtr != InvalidValue) {
                    callInst.op1  = indirectFnPtr;
                } else {
                    callInst.strImm = call.callee;
                }
                callInst.callArgs = std::move(args);
                emit(callInst);
                return callInst.result;
            }
        }
        case ExprKind::Index: {
            auto& idx = static_cast<IndexExpr&>(expr);
            auto arrTy = checker_.getExprType(idx.array.get());
            if (arrTy && arrTy->isReference()) arrTy = arrTy->elementType;

            if (idx.index && idx.index->kind == ExprKind::Range) {
                auto& range = static_cast<RangeExpr&>(*idx.index);
                auto elemTy = (arrTy && arrTy->elementType) ? arrTy->elementType : checker_.context().getI32();
                bool isView = arrTy && arrTy->isArrayView();
                auto i64Ty = checker_.context().getI64();
                auto boolTy = checker_.context().getBool();

                ValueId arrVal = lowerExpr(*idx.array);

                // Determine base length
                ValueId lenVal = InvalidValue;
                if (isView) {
                    Instruction getLen;
                    getLen.opcode = Opcode::GetLen;
                    getLen.result = nextValueId();
                    getLen.op1    = arrVal;
                    getLen.type   = i64Ty;
                    emit(getLen);
                    lenVal = getLen.result;
                } else if (arrTy && arrTy->arraySize >= 0) {
                    lenVal = emitIntConstant(arrTy->arraySize, i64Ty);
                } else {
                    lenVal = emitIntConstant(0, i64Ty);
                }

                // Start offset
                ValueId startVal = InvalidValue;
                if (range.start) {
                    startVal = lowerExpr(*range.start);
                    startVal = emitCastIfNeeded(startVal, checker_.getExprType(range.start.get()), i64Ty);
                } else {
                    startVal = emitIntConstant(0, i64Ty);
                }

                // End offset
                ValueId endVal = InvalidValue;
                if (range.end) {
                    endVal = lowerExpr(*range.end);
                    endVal = emitCastIfNeeded(endVal, checker_.getExprType(range.end.get()), i64Ty);
                } else {
                    endVal = lenVal;
                }

                // Runtime slice bounds checks: require 0 <= start <= end <= len
                if (arrTy && (isView || arrTy->arraySize >= 0) && currentFunction_) {
                    ValueId zero64 = emitIntConstant(0, i64Ty);

                    Instruction badStartNeg;
                    badStartNeg.opcode = Opcode::ICmpSLt;
                    badStartNeg.result = nextValueId();
                    badStartNeg.op1    = startVal;
                    badStartNeg.op2    = zero64;
                    badStartNeg.type   = boolTy;
                    emit(badStartNeg);

                    Instruction badEndLtStart;
                    badEndLtStart.opcode = Opcode::ICmpSLt;
                    badEndLtStart.result = nextValueId();
                    badEndLtStart.op1    = endVal;
                    badEndLtStart.op2    = startVal;
                    badEndLtStart.type   = boolTy;
                    emit(badEndLtStart);

                    Instruction badEndGtLen;
                    badEndGtLen.opcode = Opcode::ICmpSGt;
                    badEndGtLen.result = nextValueId();
                    badEndGtLen.op1    = endVal;
                    badEndGtLen.op2    = lenVal;
                    badEndGtLen.type   = boolTy;
                    emit(badEndGtLen);

                    Instruction bad12;
                    bad12.opcode = Opcode::Or;
                    bad12.result = nextValueId();
                    bad12.op1    = badStartNeg.result;
                    bad12.op2    = badEndLtStart.result;
                    bad12.type   = boolTy;
                    emit(bad12);

                    Instruction anyBad;
                    anyBad.opcode = Opcode::Or;
                    anyBad.result = nextValueId();
                    anyBad.op1    = bad12.result;
                    anyBad.op2    = badEndGtLen.result;
                    anyBad.type   = boolTy;
                    emit(anyBad);

                    auto failBlk = currentFunction_->createBlock(nextLabel("slice_fail"));
                    auto okBlk   = currentFunction_->createBlock(nextLabel("slice_ok"));

                    Instruction br;
                    br.opcode = Opcode::Branch;
                    br.op1    = anyBad.result;
                    br.label1 = failBlk->label;
                    br.label2 = okBlk->label;
                    emit(br);

                    setInsertBlock(failBlk);
                    Instruction errCall;
                    errCall.opcode = Opcode::Call;
                    errCall.result = InvalidValue;
                    errCall.type   = checker_.context().getVoid();
                    errCall.strImm = "__tamarin_bounds_error";
                    emit(errCall);

                    const sema::Type* fnRetTy = currentFunction_->returnType;
                    ValueId trapRetVal = InvalidValue;
                    if (fnRetTy && !fnRetTy->isVoid()) {
                        if (fnRetTy->isBool()) {
                            trapRetVal = emitBoolConstant(false);
                        } else if (fnRetTy->isInteger() || fnRetTy->isPointer() ||
                                   fnRetTy->isHandle() || fnRetTy->isTask()) {
                            trapRetVal = emitIntConstant(0, fnRetTy);
                        } else if (fnRetTy->isFloat()) {
                            trapRetVal = emitFloatConstant(0.0, fnRetTy);
                        } else {
                            Instruction dummyAlloca;
                            dummyAlloca.opcode = Opcode::Alloca;
                            dummyAlloca.result = nextValueId();
                            dummyAlloca.type   = fnRetTy;
                            emit(dummyAlloca);

                            Instruction dummyLoad;
                            dummyLoad.opcode = Opcode::Load;
                            dummyLoad.result = nextValueId();
                            dummyLoad.op1    = dummyAlloca.result;
                            dummyLoad.type   = fnRetTy;
                            emit(dummyLoad);
                            trapRetVal = dummyLoad.result;
                        }
                    }
                    Instruction trapRet;
                    trapRet.opcode = Opcode::Return;
                    trapRet.op1    = trapRetVal;
                    emit(trapRet);

                    setInsertBlock(okBlk);
                }

                // sliceLen = end - start
                Instruction subInst;
                subInst.opcode = Opcode::Sub;
                subInst.result = nextValueId();
                subInst.op1    = endVal;
                subInst.op2    = startVal;
                subInst.type   = i64Ty;
                emit(subInst);
                ValueId sliceLen = subInst.result;

                // slicePtr = GetArrayElemPtr(arrVal, startVal)
                Instruction gep;
                gep.opcode = Opcode::GetArrayElemPtr;
                gep.result = nextValueId();
                gep.op1    = arrVal;
                gep.op2    = startVal;
                gep.type   = elemTy;
                emit(gep);

                // MakeView(slicePtr, sliceLen)
                Instruction mkView;
                mkView.opcode = Opcode::MakeView;
                mkView.result = nextValueId();
                mkView.op1    = gep.result;
                mkView.op2    = sliceLen;
                mkView.type   = checker_.context().getArrayView(elemTy, arrTy ? arrTy->isConst : false);
                emit(mkView);

                return mkView.result;
            }
            if (arrTy && arrTy->isSIMDVector()) {
                auto vecVal = lowerExpr(*idx.array);
                auto idxVal = lowerExpr(*idx.index);
                idxVal = emitCastIfNeeded(idxVal, checker_.getExprType(idx.index.get()), checker_.context().getI32());
                Instruction ext;
                ext.opcode = Opcode::VecExtract;
                ext.result = nextValueId();
                ext.op1    = vecVal;
                ext.op2    = idxVal;
                ext.type   = arrTy->elementType;
                emit(ext);
                return ext.result;
            }
            if (arrTy && arrTy->isRecord()) {
                auto objPtr = getStructPointer(*idx.array);
                auto idxVal = lowerExpr(*idx.index);
                auto retTy = checker_.getExprType(&expr);
                std::string recName = arrTy->structName;
                std::string methodName = !idx.overloadedMethod.empty() ? idx.overloadedMethod : "get";
                Instruction callInst;
                callInst.opcode = Opcode::Call;
                callInst.result = (retTy && !retTy->isVoid()) ? nextValueId() : InvalidValue;
                callInst.type   = retTy;
                callInst.strImm = sema::mangleMethodName(recName, methodName);
                callInst.callArgs = { objPtr, idxVal };
                emit(callInst);
                return callInst.result;
            }
            if (arrTy && arrTy->isSlab()) {
                auto slabPtr = getStructPointer(*idx.array);
                auto hVal = lowerExpr(*idx.index);
                auto elemTy = checker_.getExprType(&expr);
                Instruction getInst;
                getInst.opcode = Opcode::SlabGet;
                getInst.result = nextValueId();
                getInst.type   = checker_.context().getReference(elemTy);
                getInst.op1    = slabPtr;
                getInst.op2    = hVal;
                emit(getInst);

                if (elemTy && (elemTy->isRecord() || elemTy->isArray())) {
                    return getInst.result;
                }
                Instruction load;
                load.opcode = Opcode::Load;
                load.result = nextValueId();
                load.op1    = getInst.result;
                load.type   = elemTy;
                emit(load);
                return load.result;
            }

            auto arrVal = lowerExpr(*idx.array);
            auto idxVal = lowerExpr(*idx.index);
            auto elemTy = checker_.getExprType(&expr);

            // Explicit bounds check instruction if known size or view
            if (arrTy && (arrTy->isArrayView() || arrTy->arraySize >= 0)) {
                Instruction chk;
                chk.opcode = Opcode::BoundsCheck;
                chk.op1    = idxVal;
                chk.op2    = arrVal;
                emit(chk);
            }

            if (elemTy && elemTy->isArray()) {
                Instruction gep;
                gep.opcode = Opcode::GetArrayElemPtr;
                gep.result = nextValueId();
                gep.op1    = arrVal;
                gep.op2    = idxVal;
                gep.type   = elemTy;
                emit(gep);
                return gep.result;
            }

            Instruction load;
            load.opcode = Opcode::ArrayLoad;
            load.result = nextValueId();
            load.op1    = arrVal;
            load.op2    = idxVal;
            load.type   = elemTy ? elemTy : checker_.context().getI32();
            emit(load);
            return load.result;
        }
        case ExprKind::Cast: {
            auto& c = static_cast<CastExpr&>(expr);
            auto targetTy = checker_.resolveType(*c.targetType);
            auto operand = lowerExpr(*c.operand);
            auto opTy = checker_.getExprType(c.operand.get());
            return emitCastIfNeeded(operand, opTy, targetTy);
        }
        case ExprKind::Field: {
            auto& fe = static_cast<FieldExpr&>(expr);

            // Structure-of-Arrays (SoA) field load
            if (auto soaRes = tryEmitSoAFieldPtr(fe)) {
                Instruction load;
                load.opcode = Opcode::Load;
                load.result = nextValueId();
                load.op1    = soaRes->first;
                load.type   = soaRes->second;
                emit(load);
                return load.result;
            }

            auto baseTy = checker_.getExprType(fe.object.get());
            if (baseTy && baseTy->isReference()) baseTy = baseTy->elementType;
            if (baseTy && baseTy->isSIMDVector()) {
                auto vecVal = lowerExpr(*fe.object);
                uint32_t lane = 0;
                if (fe.fieldName == "x" || fe.fieldName == "r") lane = 0;
                else if (fe.fieldName == "y" || fe.fieldName == "g") lane = 1;
                else if (fe.fieldName == "z" || fe.fieldName == "b") lane = 2;
                else if (fe.fieldName == "w" || fe.fieldName == "a") lane = 3;

                Instruction ext;
                ext.opcode = Opcode::VecExtract;
                ext.result = nextValueId();
                ext.op1    = vecVal;
                ext.intImm = static_cast<int64_t>(lane);
                ext.type   = baseTy->elementType;
                emit(ext);
                return ext.result;
            }
            if (baseTy && (baseTy->isArrayView() || baseTy->isArray())) {
                auto arrVal = lowerExpr(*fe.object);
                if (fe.fieldName == "len" || fe.fieldName == "length") {
                    Instruction lenInst;
                    lenInst.opcode = Opcode::GetLen;
                    lenInst.result = nextValueId();
                    lenInst.op1    = arrVal;
                    lenInst.type   = checker_.context().getU64();
                    emit(lenInst);
                    return lenInst.result;
                }
                if (fe.fieldName == "ptr") {
                    auto retTy = checker_.getExprType(&expr);
                    if (baseTy->isArrayView()) {
                        Instruction castPtr;
                        castPtr.opcode = Opcode::Cast;
                        castPtr.result = nextValueId();
                        castPtr.op1    = arrVal;
                        castPtr.type   = retTy;
                        emit(castPtr);
                        return castPtr.result;
                    }
                    Instruction gep;
                    gep.opcode = Opcode::GetArrayElemPtr;
                    gep.result = nextValueId();
                    gep.op1    = arrVal;
                    gep.op2    = emitIntConstant(0, checker_.context().getI64());
                    gep.type   = retTy;
                    emit(gep);
                    return gep.result;
                }
            }
            if (baseTy && baseTy->isHandle()) {
                auto hVal = lowerExpr(*fe.object);
                auto retTy = checker_.getExprType(&expr);
                if (fe.fieldName == "slot" || fe.fieldName == "slot_index") {
                    Instruction tr;
                    tr.opcode = Opcode::Cast;
                    tr.result = nextValueId();
                    tr.type   = retTy;
                    tr.op1    = hVal;
                    emit(tr);
                    return tr.result;
                }
                if (fe.fieldName == "generation" || fe.fieldName == "gen") {
                    Instruction shr;
                    shr.opcode = Opcode::LShr;
                    shr.result = nextValueId();
                    shr.type   = checker_.context().getU64();
                    shr.op1    = hVal;
                    shr.op2    = emitIntConstant(32, checker_.context().getI32());
                    emit(shr);

                    Instruction tr;
                    tr.opcode = Opcode::Cast;
                    tr.result = nextValueId();
                    tr.type   = retTy;
                    tr.op1    = shr.result;
                    emit(tr);
                    return tr.result;
                }
            }

            auto structPtr = getStructPointer(*fe.object);
            if (!baseTy || !baseTy->isRecord()) return InvalidValue;
            int fieldIdx = baseTy->getFieldIndex(fe.fieldName);
            auto f = baseTy->findField(fe.fieldName);
            auto fieldTy = f ? f->type : checker_.context().getI32();

            Instruction gfp;
            gfp.opcode = Opcode::GetFieldPtr;
            gfp.result = nextValueId();
            gfp.op1    = structPtr;
            gfp.intImm = fieldIdx;
            gfp.type   = fieldTy;
            gfp.strImm = baseTy->structName;
            emit(gfp);

            if (fieldTy && fieldTy->isArray()) {
                auto lenVal = emitIntConstant(fieldTy->arraySize, checker_.context().getI32());
                Instruction mkView;
                mkView.opcode = Opcode::MakeView;
                mkView.result = nextValueId();
                mkView.op1    = gfp.result;
                mkView.op2    = lenVal;
                mkView.type   = checker_.context().getArrayView(fieldTy->elementType);
                emit(mkView);
                return mkView.result;
            }

            Instruction load;
            load.opcode = Opcode::Load;
            load.result = nextValueId();
            load.op1    = gfp.result;
            load.type   = fieldTy;
            emit(load);
            return load.result;
        }
        case ExprKind::CompoundInit: {
            auto& cie = static_cast<CompoundInitExpr&>(expr);
            auto structTy = checker_.getExprType(&expr);
            if (!structTy || !structTy->isRecord()) return InvalidValue;

            Instruction allocaInst;
            allocaInst.opcode = Opcode::Alloca;
            allocaInst.result = nextValueId();
            allocaInst.type   = structTy;
            emit(allocaInst);

            // Initialize _vptr if polymorphic
            if (structTy->isPolymorphic) {
                Instruction gv;
                gv.opcode = Opcode::GetVTablePtr;
                gv.result = nextValueId();
                gv.strImm = structTy->structName;
                gv.type   = checker_.context().getReference(checker_.context().getI8());
                emit(gv);

                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1    = allocaInst.result;
                gfp.intImm = 0;
                gfp.type   = gv.type;
                gfp.strImm = structTy->structName;
                emit(gfp);

                Instruction st;
                st.opcode = Opcode::Store;
                st.op1    = gfp.result;
                st.op2    = gv.result;
                emit(st);
            }

            for (size_t i = 0; i < cie.fields.size(); ++i) {
                auto& f = cie.fields[i];
                int fIdx = -1;
                const sema::StructFieldType* sft = nullptr;
                if (!f.fieldName.empty()) {
                    fIdx = structTy->getFieldIndex(f.fieldName);
                    sft = structTy->findField(f.fieldName);
                } else {
                    int userOffset = structTy->isPolymorphic ? 1 : 0;
                    fIdx = static_cast<int>(i) + userOffset;
                    if (fIdx >= 0 && static_cast<size_t>(fIdx) < structTy->structFields.size()) sft = &structTy->structFields[fIdx];
                }
                if (fIdx < 0 || !sft) continue;

                auto valId = lowerExpr(*f.value);
                auto valTy = checker_.getExprType(f.value.get());
                valId = emitCastIfNeeded(valId, valTy, sft->type);

                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1    = allocaInst.result;
                gfp.intImm = fIdx;
                gfp.type   = sft->type;
                gfp.strImm = structTy->structName;
                emit(gfp);

                Instruction store;
                store.opcode = Opcode::Store;
                store.op1    = gfp.result;
                store.op2    = valId;
                emit(store);
            }

            Instruction load;
            load.opcode = Opcode::Load;
            load.result = nextValueId();
            load.op1    = allocaInst.result;
            load.type   = structTy;
            emit(load);
            return load.result;
        }
        case ExprKind::ArrayInit:
            return InvalidValue;

        case ExprKind::This: {
            return currentThisValue_;
        }

        case ExprKind::Construct: {
            auto& ce = static_cast<ConstructExpr&>(expr);
            if (ce.typeName == "float4" || ce.typeName == "float8" ||
                ce.typeName == "int4" || ce.typeName == "int8" || ce.typeName == "int16") {
                const sema::Type* simdTy = nullptr;
                if (ce.typeName == "float4") simdTy = checker_.context().getFloat4();
                else if (ce.typeName == "float8") simdTy = checker_.context().getFloat8();
                else if (ce.typeName == "int4") simdTy = checker_.context().getInt4();
                else if (ce.typeName == "int8") simdTy = checker_.context().getInt8();
                else if (ce.typeName == "int16") simdTy = checker_.context().getInt16();

                const sema::Type* elemTy = (simdTy && simdTy->elementType) ? simdTy->elementType : checker_.context().getF32();

                if (ce.args.size() == 1) {
                    auto scalarVal = lowerExpr(*ce.args[0]);
                    scalarVal = emitCastIfNeeded(scalarVal, checker_.getExprType(ce.args[0].get()), elemTy);
                    Instruction splat;
                    splat.opcode = Opcode::VecSplat;
                    splat.result = nextValueId();
                    splat.op1    = scalarVal;
                    splat.type   = simdTy;
                    emit(splat);
                    return splat.result;
                }

                ValueId currentVec = InvalidValue;
                for (size_t i = 0; i < ce.args.size(); ++i) {
                    auto compVal = lowerExpr(*ce.args[i]);
                    compVal = emitCastIfNeeded(compVal, checker_.getExprType(ce.args[i].get()), elemTy);
                    if (i == 0) {
                        Instruction splat;
                        splat.opcode = Opcode::VecSplat;
                        splat.result = nextValueId();
                        splat.op1    = compVal;
                        splat.type   = simdTy;
                        emit(splat);
                        currentVec = splat.result;
                    } else {
                        Instruction ins;
                        ins.opcode = Opcode::VecInsert;
                        ins.result = nextValueId();
                        ins.op1    = currentVec;
                        ins.op2    = compVal;
                        ins.intImm = static_cast<int64_t>(i);
                        ins.type   = simdTy;
                        emit(ins);
                        currentVec = ins.result;
                    }
                }
                return currentVec;
            }

            auto recTy = checker_.context().findRecord(ce.typeName);
            if (!recTy) return InvalidValue;
            return lowerConstructRecord(*recTy, ce.args);
        }

        case ExprKind::MethodCall: {
            auto& mc = static_cast<MethodCallExpr&>(expr);
            auto objTy = checker_.getExprType(mc.object.get());
            if (objTy && objTy->isReference()) objTy = objTy->elementType;
            if (!objTy) return InvalidValue;

            if (objTy->isSlab()) {
                auto slabPtr = getStructPointer(*mc.object);
                auto retTy = checker_.getExprType(&expr);
                const std::string& method = mc.methodName;

                if (method == "insert") {
                    ValueId valPtr = InvalidValue;
                    auto argTy = checker_.getExprType(mc.args[0].get());
                    if (argTy && (argTy->isRecord() || argTy->isArray())) {
                        valPtr = getStructPointer(*mc.args[0]);
                    } else {
                        auto val = lowerExpr(*mc.args[0]);
                        Instruction alc;
                        alc.opcode = Opcode::Alloca;
                        alc.result = nextValueId();
                        alc.type   = argTy;
                        emit(alc);

                        Instruction st;
                        st.opcode = Opcode::Store;
                        st.op1    = alc.result;
                        st.op2    = val;
                        emit(st);
                        valPtr = alc.result;
                    }
                    Instruction ins;
                    ins.opcode = Opcode::SlabInsert;
                    ins.result = nextValueId();
                    ins.type   = retTy;
                    ins.op1    = slabPtr;
                    ins.op2    = valPtr;
                    emit(ins);
                    return ins.result;
                }
                if (method == "get") {
                    auto hVal = lowerExpr(*mc.args[0]);
                    Instruction getInst;
                    getInst.opcode = Opcode::SlabGet;
                    getInst.result = nextValueId();
                    getInst.type   = retTy;
                    getInst.op1    = slabPtr;
                    getInst.op2    = hVal;
                    emit(getInst);
                    return getInst.result;
                }
                if (method == "is_valid") {
                    auto hVal = lowerExpr(*mc.args[0]);
                    Instruction ivInst;
                    ivInst.opcode = Opcode::SlabIsValid;
                    ivInst.result = nextValueId();
                    ivInst.type   = retTy;
                    ivInst.op1    = slabPtr;
                    ivInst.op2    = hVal;
                    emit(ivInst);
                    return ivInst.result;
                }
                if (method == "try_get") {
                    auto hVal = lowerExpr(*mc.args[0]);
                    auto outPtr = getStructPointer(*mc.args[1]);
                    Instruction tgInst;
                    tgInst.opcode = Opcode::SlabTryGet;
                    tgInst.result = nextValueId();
                    tgInst.type   = retTy;
                    tgInst.op1    = slabPtr;
                    tgInst.op2    = hVal;
                    tgInst.op3    = outPtr;
                    emit(tgInst);
                    return tgInst.result;
                }
                if (method == "remove") {
                    auto hVal = lowerExpr(*mc.args[0]);
                    Instruction rmInst;
                    rmInst.opcode = Opcode::SlabRemove;
                    rmInst.result = nextValueId();
                    rmInst.type   = retTy;
                    rmInst.op1    = slabPtr;
                    rmInst.op2    = hVal;
                    if (objTy->elementType && objTy->elementType->hasNonTrivialDestructor()) {
                        ensureDestructor(objTy->elementType);
                        rmInst.strImm = objTy->elementType->destructorName();
                    }
                    emit(rmInst);
                    return rmInst.result;
                }
                if (method == "count") {
                    Instruction cntInst;
                    cntInst.opcode = Opcode::SlabCount;
                    cntInst.result = nextValueId();
                    cntInst.type   = retTy;
                    cntInst.op1    = slabPtr;
                    emit(cntInst);
                    return cntInst.result;
                }
                if (method == "capacity") {
                    Instruction capInst;
                    capInst.opcode = Opcode::SlabCapacity;
                    capInst.result = nextValueId();
                    capInst.type   = retTy;
                    capInst.op1    = slabPtr;
                    emit(capInst);
                    return capInst.result;
                }
                if (method == "clear") {
                    Instruction clrInst;
                    clrInst.opcode = Opcode::SlabClear;
                    clrInst.op1    = slabPtr;
                    if (objTy->elementType && objTy->elementType->hasNonTrivialDestructor()) {
                        ensureDestructor(objTy->elementType);
                        clrInst.strImm = objTy->elementType->destructorName();
                    }
                    emit(clrInst);
                    return InvalidValue;
                }
            }

            if (objTy->isHandle()) {
                auto hVal = lowerExpr(*mc.object);
                auto retTy = checker_.getExprType(&expr);
                const std::string& method = mc.methodName;
                if (method == "is_valid") {
                    Instruction shr;
                    shr.opcode = Opcode::LShr;
                    shr.result = nextValueId();
                    shr.type   = checker_.context().getU64();
                    shr.op1    = hVal;
                    shr.op2    = emitIntConstant(32, checker_.context().getI32());
                    emit(shr);

                    Instruction tr;
                    tr.opcode = Opcode::Cast;
                    tr.result = nextValueId();
                    tr.type   = checker_.context().getU32();
                    tr.op1    = shr.result;
                    emit(tr);

                    Instruction cmp;
                    cmp.opcode = Opcode::ICmpNe;
                    cmp.result = nextValueId();
                    cmp.type   = retTy;
                    cmp.op1    = tr.result;
                    cmp.op2    = emitIntConstant(0, checker_.context().getU32());
                    emit(cmp);
                    return cmp.result;
                }
                if (method == "slot" || method == "slot_index") {
                    Instruction tr;
                    tr.opcode = Opcode::Cast;
                    tr.result = nextValueId();
                    tr.type   = retTy;
                    tr.op1    = hVal;
                    emit(tr);
                    return tr.result;
                }
                if (method == "generation" || method == "gen") {
                    Instruction shr;
                    shr.opcode = Opcode::LShr;
                    shr.result = nextValueId();
                    shr.type   = checker_.context().getU64();
                    shr.op1    = hVal;
                    shr.op2    = emitIntConstant(32, checker_.context().getI32());
                    emit(shr);

                    Instruction tr;
                    tr.opcode = Opcode::Cast;
                    tr.result = nextValueId();
                    tr.type   = retTy;
                    tr.op1    = shr.result;
                    emit(tr);
                    return tr.result;
                }
            }

            auto objPtr = getStructPointer(*mc.object);
            if (!objTy || !objTy->isRecord()) return InvalidValue;

            const sema::MethodType* m = objTy->findMethod(mc.methodName, mc.args.size());
            if (!m) m = objTy->findMethod(mc.methodName);
            auto retTy = checker_.getExprType(&expr);

            std::vector<ValueId> args;
            args.push_back(objPtr); // this
            for (size_t i = 0; i < mc.args.size(); ++i) {
                const sema::Type* expectedParamTy = (m && i < m->paramTypes.size()) ? m->paramTypes[i] : nullptr;
                args.push_back(lowerCallArg(*mc.args[i], expectedParamTy));
            }

            if (m && m->isVirtual) {
                Instruction cv;
                cv.opcode   = Opcode::CallVirtual;
                cv.result   = (retTy && !retTy->isVoid()) ? nextValueId() : InvalidValue;
                cv.type     = retTy;
                cv.op1      = objPtr;
                cv.intImm   = m->vtableSlot;
                cv.strImm   = mc.methodName;
                cv.callArgs = std::move(args);
                emit(cv);
                return cv.result;
            } else {
                std::string recName = (m && !m->definingClass.empty()) ? m->definingClass : objTy->structName;
                Instruction call;
                call.opcode   = Opcode::Call;
                call.result   = (retTy && !retTy->isVoid()) ? nextValueId() : InvalidValue;
                call.type     = retTy;
                call.strImm   = sema::mangleMethodName(recName, mc.methodName, mc.args.size());
                call.callArgs = std::move(args);
                emit(call);
                return call.result;
            }
        }
        case ExprKind::Match: {
            return lowerMatchExpr(static_cast<MatchExpr&>(expr));
        }
        case ExprKind::Try: {
            return lowerTryExpr(static_cast<TryExpr&>(expr));
        }
        case ExprKind::Ternary: {
            return lowerTernaryExpr(static_cast<TernaryExpr&>(expr));
        }
        case ExprKind::Tuple: {
            auto& te = static_cast<TupleExpr&>(expr);
            auto tupleTy = checker_.getExprType(&expr);
            if (!tupleTy) return InvalidValue;

            Instruction allocaInst;
            allocaInst.opcode = Opcode::Alloca;
            allocaInst.result = nextValueId();
            allocaInst.type   = tupleTy;
            emit(allocaInst);

            for (size_t i = 0; i < te.elements.size(); ++i) {
                auto elemVal = lowerExpr(*te.elements[i]);
                auto elemTy = (i < tupleTy->tupleElements.size()) ? tupleTy->tupleElements[i] : checker_.getExprType(te.elements[i].get());

                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1    = allocaInst.result;
                gfp.intImm = static_cast<int64_t>(i);
                gfp.type   = elemTy;
                emit(gfp);

                Instruction store;
                store.opcode = Opcode::Store;
                store.op1    = gfp.result;
                store.op2    = elemVal;
                emit(store);
            }

            Instruction load;
            load.opcode = Opcode::Load;
            load.result = nextValueId();
            load.op1    = allocaInst.result;
            load.type   = tupleTy;
            emit(load);
            return load.result;
        }
        case ExprKind::TupleIndex: {
            auto& tie = static_cast<TupleIndexExpr&>(expr);
            auto elemTy = checker_.getExprType(&expr);
            auto tupPtr = getStructPointer(*tie.tuple);

            Instruction gfp;
            gfp.opcode = Opcode::GetFieldPtr;
            gfp.result = nextValueId();
            gfp.op1    = tupPtr;
            gfp.intImm = static_cast<int64_t>(tie.index);
            gfp.type   = elemTy;
            emit(gfp);

            Instruction load;
            load.opcode = Opcode::Load;
            load.result = nextValueId();
            load.op1    = gfp.result;
            load.type   = elemTy;
            emit(load);
            return load.result;
        }
        case ExprKind::Lambda: {
            return lowerLambda(static_cast<LambdaExpr&>(expr));
        }
        case ExprKind::Sizeof: {
            // sizeof is already folded during semantic analysis.
            auto& se = static_cast<SizeofExpr&>(expr);
            return emitIntConstant(static_cast<int64_t>(se.evaluatedSize), checker_.context().getU64());
        }
        case ExprKind::Range: {
            return InvalidValue;
        }
        case ExprKind::Await: {
            auto& aw = static_cast<AwaitExpr&>(expr);
            auto taskVal = lowerExpr(*aw.operand);
            auto taskTy = checker_.getExprType(aw.operand.get());
            const sema::Type* innerTy = (taskTy && taskTy->isTask() && taskTy->elementType)
                                            ? taskTy->elementType
                                            : checker_.context().getI32();

            Instruction awaitInst;
            awaitInst.opcode = Opcode::AsyncTaskAwait;
            awaitInst.result = nextValueId();
            awaitInst.op1    = taskVal;
            awaitInst.type   = checker_.context().getReference(innerTy, false);
            emit(awaitInst);

            ValueId resVal = InvalidValue;
            if (!innerTy->isVoid()) {
                Instruction loadInst;
                loadInst.opcode = Opcode::Load;
                loadInst.result = nextValueId();
                loadInst.op1    = awaitInst.result;
                loadInst.type   = innerTy;
                emit(loadInst);
                resVal = loadInst.result;
            }

            // Free immediately ONLY for direct rvalue call/temporary task expressions;
            // named Task<T> bindings are cleaned up deterministically via scope-exit RAII.
            if (aw.operand->kind == ExprKind::Call ||
                aw.operand->kind == ExprKind::MethodCall ||
                aw.operand->kind == ExprKind::Ternary ||
                aw.operand->kind == ExprKind::Match) {
                Instruction freeInst;
                freeInst.opcode = Opcode::AsyncTaskFree;
                freeInst.op1    = taskVal;
                emit(freeInst);
            }

            return resVal;
        }
    }
    return InvalidValue;
}

ValueId IRBuilder::getStructPointer(Expr& objExpr) {
    if (objExpr.kind == ExprKind::This) {
        return currentThisValue_;
    }
    if (objExpr.kind == ExprKind::Unary) {
        auto& un = static_cast<UnaryExpr&>(objExpr);
        if (un.op == UnaryOp::Deref) {
            return lowerExpr(*un.operand);
        }
    }
    if (objExpr.kind == ExprKind::TupleIndex) {
        auto& tie = static_cast<TupleIndexExpr&>(objExpr);
        auto basePtr = getStructPointer(*tie.tuple);
        auto elemTy = checker_.getExprType(&objExpr);

        Instruction gfp;
        gfp.opcode = Opcode::GetFieldPtr;
        gfp.result = nextValueId();
        gfp.op1    = basePtr;
        gfp.intImm = static_cast<int64_t>(tie.index);
        gfp.type   = elemTy;
        emit(gfp);
        if (elemTy && elemTy->isReference()) {
            Instruction loadRef;
            loadRef.opcode = Opcode::Load;
            loadRef.result = nextValueId();
            loadRef.op1    = gfp.result;
            loadRef.type   = elemTy;
            emit(loadRef);
            return loadRef.result;
        }
        return gfp.result;
    }
    if (objExpr.kind == ExprKind::Identifier) {
        auto& id = static_cast<IdentifierExpr&>(objExpr);
        auto* b = lookupBinding(id.name);
        if (b) {
            if (b->type && b->type->isReference()) {
                Instruction loadRef;
                loadRef.opcode = Opcode::Load;
                loadRef.result = nextValueId();
                loadRef.op1    = b->ptr;
                loadRef.type   = b->type;
                emit(loadRef);
                return loadRef.result;
            }
            return b->ptr;
        }
        if (currentRecord_ && currentRecord_->findField(id.name)) {
            int fIdx = currentRecord_->getFieldIndex(id.name);
            auto f = currentRecord_->findField(id.name);
            Instruction gfp;
            gfp.opcode = Opcode::GetFieldPtr;
            gfp.result = nextValueId();
            gfp.op1    = currentThisValue_;
            gfp.intImm = fIdx;
            gfp.type   = f ? f->type : nullptr;
            gfp.strImm = currentRecord_->structName;
            emit(gfp);
            return gfp.result;
        }
        auto git = globals_.find(id.name);
        if (git != globals_.end()) {
            Instruction gptr;
            gptr.opcode = Opcode::GlobalPtr;
            gptr.result = nextValueId();
            gptr.strImm = git->second.name;
            gptr.type   = checker_.context().getReference(git->second.type, false, true);
            emit(gptr);
            return gptr.result;
        }
        return InvalidValue;
    } else if (objExpr.kind == ExprKind::Field) {
        auto& innerFe = static_cast<FieldExpr&>(objExpr);
        if (auto soaRes = tryEmitSoAFieldPtr(innerFe)) {
            if (soaRes->second && soaRes->second->isReference()) {
                Instruction loadRef;
                loadRef.opcode = Opcode::Load;
                loadRef.result = nextValueId();
                loadRef.op1    = soaRes->first;
                loadRef.type   = soaRes->second;
                emit(loadRef);
                return loadRef.result;
            }
            return soaRes->first;
        }
        auto basePtr = getStructPointer(*innerFe.object);
        auto baseTy = checker_.getExprType(innerFe.object.get());
        if (baseTy && baseTy->isReference()) baseTy = baseTy->elementType;
        if (!baseTy || !baseTy->isRecord()) return InvalidValue;
        int fieldIdx = baseTy->getFieldIndex(innerFe.fieldName);
        auto f = baseTy->findField(innerFe.fieldName);
        Instruction gfp;
        gfp.opcode = Opcode::GetFieldPtr;
        gfp.result = nextValueId();
        gfp.op1    = basePtr;
        gfp.intImm = fieldIdx;
        gfp.type   = f ? f->type : nullptr;
        gfp.strImm = baseTy->structName;
        emit(gfp);
        if (f && f->type && f->type->isReference()) {
            Instruction loadRef;
            loadRef.opcode = Opcode::Load;
            loadRef.result = nextValueId();
            loadRef.op1    = gfp.result;
            loadRef.type   = f->type;
            emit(loadRef);
            return loadRef.result;
        }
        return gfp.result;
    } else if (objExpr.kind == ExprKind::Index) {
        auto& idx = static_cast<IndexExpr&>(objExpr);
        auto arrTy = checker_.getExprType(idx.array.get());
        if (arrTy && arrTy->isReference()) arrTy = arrTy->elementType;
        if (arrTy && arrTy->isSlab()) {
            auto slabPtr = getStructPointer(*idx.array);
            auto hVal = lowerExpr(*idx.index);
            auto elemTy = checker_.getExprType(&objExpr);
            Instruction getInst;
            getInst.opcode = Opcode::SlabGet;
            getInst.result = nextValueId();
            getInst.type   = checker_.context().getReference(elemTy);
            getInst.op1    = slabPtr;
            getInst.op2    = hVal;
            emit(getInst);
            return getInst.result;
        }

        ValueId arrVal = lowerExpr(*idx.array);
        auto idxVal = lowerExpr(*idx.index);
        auto elemTy = checker_.getExprType(&objExpr);

        // Bounds check if known size or view
        if (arrTy && (arrTy->isArrayView() || arrTy->arraySize >= 0)) {
            Instruction chk;
            chk.opcode = Opcode::BoundsCheck;
            chk.op1    = idxVal;
            chk.op2    = arrVal;
            emit(chk);
        }

        Instruction gep;
        gep.opcode = Opcode::GetArrayElemPtr;
        gep.result = nextValueId();
        gep.op1    = arrVal;
        gep.op2    = idxVal;
        gep.type   = elemTy;
        emit(gep);
        if (elemTy && elemTy->isReference()) {
            Instruction loadRef;
            loadRef.opcode = Opcode::Load;
            loadRef.result = nextValueId();
            loadRef.op1    = gep.result;
            loadRef.type   = elemTy;
            emit(loadRef);
            return loadRef.result;
        }
        return gep.result;
    } else {
        auto valTy = checker_.getExprType(&objExpr);
        if (valTy && valTy->isReference()) {
            return lowerExpr(objExpr);
        }
        auto valId = lowerExpr(objExpr);
        Instruction allocaInst;
        allocaInst.opcode = Opcode::Alloca;
        allocaInst.result = nextValueId();
        allocaInst.type   = valTy;
        emit(allocaInst);

        Instruction store;
        store.opcode = Opcode::Store;
        store.op1    = allocaInst.result;
        store.op2    = valId;
        emit(store);
        return allocaInst.result;
    }
}

std::pair<ValueId, const sema::Type*> IRBuilder::getLValuePointer(Expr& expr) {
    if (expr.kind == ExprKind::Identifier) {
        auto& id = static_cast<IdentifierExpr&>(expr);
        auto* b = lookupBinding(id.name);
        if (b) {
            if (b->type && b->type->isRef()) {
                Instruction loadRef;
                loadRef.opcode = Opcode::Load;
                loadRef.result = nextValueId();
                loadRef.op1    = b->ptr;
                loadRef.type   = b->type;
                emit(loadRef);
                return { loadRef.result, b->type->elementType };
            }
            return { b->ptr, b->type };
        }
        if (currentRecord_ && currentRecord_->findField(id.name)) {
            int fIdx = currentRecord_->getFieldIndex(id.name);
            auto f = currentRecord_->findField(id.name);
            auto fTy = f ? f->type : checker_.context().getI32();
            Instruction gfp;
            gfp.opcode = Opcode::GetFieldPtr;
            gfp.result = nextValueId();
            gfp.op1    = currentThisValue_;
            gfp.intImm = fIdx;
            gfp.type   = fTy;
            gfp.strImm = currentRecord_->structName;
            emit(gfp);
            return { gfp.result, fTy };
        }
        auto git = globals_.find(id.name);
        if (git != globals_.end()) {
            Instruction gptr;
            gptr.opcode = Opcode::GlobalPtr;
            gptr.result = nextValueId();
            gptr.strImm = git->second.name;
            gptr.type   = checker_.context().getReference(git->second.type, false, true);
            emit(gptr);
            return { gptr.result, git->second.type };
        }
    } else if (expr.kind == ExprKind::Unary) {
        auto& un = static_cast<UnaryExpr&>(expr);
        if (un.op == UnaryOp::Deref) {
            auto ptrVal = lowerExpr(*un.operand);
            auto opTy = checker_.getExprType(un.operand.get());
            auto elemTy = (opTy && opTy->isReference()) ? opTy->elementType : checker_.getExprType(&expr);
            return { ptrVal, elemTy };
        }
    } else if (expr.kind == ExprKind::Field) {
        auto& fe = static_cast<FieldExpr&>(expr);
        if (auto soaRes = tryEmitSoAFieldPtr(fe)) {
            return *soaRes;
        }
        auto structPtr = getStructPointer(*fe.object);
        auto baseTy = checker_.getExprType(fe.object.get());
        if (baseTy && baseTy->isReference()) baseTy = baseTy->elementType;
        int fieldIdx = baseTy ? baseTy->getFieldIndex(fe.fieldName) : 0;
        auto f = baseTy ? baseTy->findField(fe.fieldName) : nullptr;
        auto fieldTy = f ? f->type : checker_.context().getI32();

        Instruction gfp;
        gfp.opcode = Opcode::GetFieldPtr;
        gfp.result = nextValueId();
        gfp.op1    = structPtr;
        gfp.intImm = fieldIdx;
        gfp.type   = fieldTy;
        gfp.strImm = baseTy ? baseTy->structName : "";
        emit(gfp);
        return { gfp.result, fieldTy };
    } else if (expr.kind == ExprKind::TupleIndex) {
        auto& tie = static_cast<TupleIndexExpr&>(expr);
        auto basePtr = getStructPointer(*tie.tuple);
        auto elemTy = checker_.getExprType(&expr);

        Instruction gfp;
        gfp.opcode = Opcode::GetFieldPtr;
        gfp.result = nextValueId();
        gfp.op1    = basePtr;
        gfp.intImm = static_cast<int64_t>(tie.index);
        gfp.type   = elemTy;
        emit(gfp);
        return { gfp.result, elemTy };
    } else if (expr.kind == ExprKind::Index) {
        auto& idx = static_cast<IndexExpr&>(expr);
        auto arrTy = checker_.getExprType(idx.array.get());
        if (arrTy && arrTy->isReference()) arrTy = arrTy->elementType;
        auto elemTy = checker_.getExprType(&expr);

        if (arrTy && arrTy->isSlab()) {
            auto slabPtr = getStructPointer(*idx.array);
            auto hVal = lowerExpr(*idx.index);
            Instruction getInst;
            getInst.opcode = Opcode::SlabGet;
            getInst.result = nextValueId();
            getInst.type   = checker_.context().getReference(elemTy);
            getInst.op1    = slabPtr;
            getInst.op2    = hVal;
            emit(getInst);
            return { getInst.result, elemTy };
        }

        auto arrVal = lowerExpr(*idx.array);
        auto idxVal = lowerExpr(*idx.index);

        if (arrTy && (arrTy->isArrayView() || arrTy->arraySize >= 0)) {
            Instruction chk;
            chk.opcode = Opcode::BoundsCheck;
            chk.op1    = idxVal;
            chk.op2    = arrVal;
            emit(chk);
        }

        Instruction gep;
        gep.opcode = Opcode::GetArrayElemPtr;
        gep.result = nextValueId();
        gep.op1    = arrVal;
        gep.op2    = idxVal;
        gep.type   = elemTy;
        emit(gep);
        return { gep.result, elemTy };
    }
    if (expr.kind == ExprKind::Call) {
        auto& call = static_cast<CallExpr&>(expr);
        auto sym = checker_.symbols().lookup(call.callee);
        const sema::Type* fnTy = sym ? sym->type : checker_.findGlobalFunction(call.callee);
        if (fnTy && fnTy->returnType && fnTy->returnType->isReference()) {
            auto val = lowerExpr(expr);
            return { val, fnTy->returnType->elementType };
        }
    }
    auto exprTy = checker_.getExprType(&expr);
    if (exprTy && exprTy->isReference()) {
        auto val = lowerExpr(expr);
        return { val, exprTy->elementType };
    }
    return { InvalidValue, nullptr };
}

ValueId IRBuilder::lowerMatchExpr(MatchExpr& expr) {
    if (!expr.expr) return InvalidValue;
    auto resultTy = checker_.getExprType(&expr);
    if (!resultTy) resultTy = checker_.context().getI32();
    return lowerMatchImpl(*expr.expr, expr.cases, resultTy);
}

ValueId IRBuilder::lowerTryExpr(TryExpr& expr) {
    if (!currentBlock_ || isCurrentBlockTerminated() || !expr.operand) {
        return InvalidValue;
    }

    auto exprTy = checker_.getExprType(expr.operand.get());
    if (!exprTy || !exprTy->isEnum()) {
        return InvalidValue;
    }

    ValueId val = lowerExpr(*expr.operand);
    if (expr.operand->kind == ExprKind::Identifier && exprTy->hasNonTrivialDestructor()) {
        const auto& id = static_cast<const IdentifierExpr&>(*expr.operand);
        markVariableMoved(id.name);
    }

    ValueId trySlotPtr = InvalidValue;
    ValueId tagVal = InvalidValue;

    if (exprTy->isNicheOptimized) {
        Instruction tagInst;
        tagInst.opcode = Opcode::TagGet;
        tagInst.result = nextValueId();
        tagInst.op1    = val;
        tagInst.type   = checker_.context().getI32();
        emit(tagInst);
        tagVal = tagInst.result;
    } else {
        Instruction trySlot;
        trySlot.opcode = Opcode::Alloca;
        trySlot.result = nextValueId();
        trySlot.type   = exprTy;
        emit(trySlot);
        trySlotPtr = trySlot.result;

        Instruction store;
        store.opcode = Opcode::Store;
        store.op1    = trySlotPtr;
        store.op2    = val;
        emit(store);

        Instruction tagInst;
        tagInst.opcode = Opcode::TagGet;
        tagInst.result = nextValueId();
        tagInst.op1    = trySlotPtr;
        tagInst.type   = checker_.context().getI32();
        emit(tagInst);
        tagVal = tagInst.result;
    }

    // Tag 0 is Ok/Some (success). Tag 1 is Err/None (error).
    Instruction cmp;
    cmp.opcode = Opcode::ICmpEq;
    cmp.result = nextValueId();
    cmp.type   = checker_.context().getBool();
    cmp.op1    = tagVal;
    cmp.op2    = emitIntConstant(0);
    emit(cmp);

    auto successBlock = currentFunction_->createBlock(nextLabel("try_ok"));
    auto errBlock     = currentFunction_->createBlock(nextLabel("try_err"));

    Instruction br;
    br.opcode = Opcode::Branch;
    br.op1    = cmp.result;
    br.label1 = successBlock->label;
    br.label2 = errBlock->label;
    emit(br);

    // In errBlock: convert Err/None to enclosing return Result/Option type and return (or store async result)
    setInsertBlock(errBlock);
    const sema::Type* fnRetTy = isCurrentFunctionAsync_
        ? currentAsyncUnderlyingRetTy_
        : (currentFunction_ ? currentFunction_->returnType : nullptr);

    ValueId retErrVal = val;
    if (fnRetTy && *fnRetTy != *exprTy) {
        if (fnRetTy->isEnum() && fnRetTy->enumVariants.size() >= 2) {
            if (fnRetTy->isNicheOptimized) {
                retErrVal = emitIntConstant(0, fnRetTy);
            } else {
                Instruction resSlot;
                resSlot.opcode = Opcode::Alloca;
                resSlot.result = nextValueId();
                resSlot.type   = fnRetTy;
                emit(resSlot);

                Instruction tagSet;
                tagSet.opcode = Opcode::TagSet;
                tagSet.op1    = resSlot.result;
                tagSet.type   = fnRetTy;
                tagSet.intImm = 1;
                emit(tagSet);

                const auto& dstErrVar = fnRetTy->enumVariants[1];
                if (!dstErrVar.payloadTypes.empty() && exprTy->enumVariants.size() >= 2) {
                    const auto& srcErrVar = exprTy->enumVariants[1];
                    int64_t srcOffset = 0;
                    int64_t dstOffset = 0;
                    size_t copyCount = std::min(srcErrVar.payloadTypes.size(), dstErrVar.payloadTypes.size());
                    for (size_t k = 0; k < copyCount; ++k) {
                        const sema::Type* srcPTy = srcErrVar.payloadTypes[k];
                        const sema::Type* dstPTy = dstErrVar.payloadTypes[k];
                        if (!srcPTy || !dstPTy) continue;

                        size_t sa = std::max<size_t>(1, srcPTy->alignment());
                        srcOffset = (srcOffset + sa - 1) & ~(sa - 1);
                        size_t da = std::max<size_t>(1, dstPTy->alignment());
                        dstOffset = (dstOffset + da - 1) & ~(da - 1);

                        Instruction srcPtr;
                        srcPtr.opcode  = Opcode::VariantPayloadPtr;
                        srcPtr.result  = nextValueId();
                        srcPtr.op1     = trySlotPtr;
                        srcPtr.intImm  = static_cast<int64_t>(k);
                        srcPtr.intImm2 = srcOffset;
                        srcPtr.type    = exprTy;
                        emit(srcPtr);

                        Instruction ldErr;
                        ldErr.opcode = Opcode::Load;
                        ldErr.result = nextValueId();
                        ldErr.op1    = srcPtr.result;
                        ldErr.type   = srcPTy;
                        emit(ldErr);

                        ValueId castedErr = emitCastIfNeeded(ldErr.result, srcPTy, dstPTy);

                        Instruction dstPtr;
                        dstPtr.opcode  = Opcode::VariantPayloadPtr;
                        dstPtr.result  = nextValueId();
                        dstPtr.op1     = resSlot.result;
                        dstPtr.intImm  = static_cast<int64_t>(k);
                        dstPtr.intImm2 = dstOffset;
                        dstPtr.type    = fnRetTy;
                        emit(dstPtr);

                        Instruction stErr;
                        stErr.opcode = Opcode::Store;
                        stErr.op1    = dstPtr.result;
                        stErr.op2    = castedErr;
                        emit(stErr);

                        srcOffset += static_cast<int64_t>(srcPTy->size());
                        dstOffset += static_cast<int64_t>(dstPTy->size());
                    }
                }

                Instruction ldRes;
                ldRes.opcode = Opcode::Load;
                ldRes.result = nextValueId();
                ldRes.op1    = resSlot.result;
                ldRes.type   = fnRetTy;
                emit(ldRes);
                retErrVal = ldRes.result;
            }
        } else {
            retErrVal = emitCastIfNeeded(val, exprTy, fnRetTy);
        }
    }

    if (isCurrentFunctionAsync_) {
        if (currentAsyncResultPtr_ != InvalidValue && fnRetTy && !fnRetTy->isVoid()) {
            Instruction stAsync;
            stAsync.opcode = Opcode::Store;
            stAsync.op1    = currentAsyncResultPtr_;
            stAsync.op2    = retErrVal;
            emit(stAsync);
        }
        emitCleanupsUpTo(0);
        Instruction retInst;
        retInst.opcode = Opcode::Return;
        retInst.op1    = InvalidValue;
        emit(retInst);
    } else {
        emitCleanupsUpTo(0);
        Instruction retInst;
        retInst.opcode = Opcode::Return;
        retInst.op1    = retErrVal;
        emit(retInst);
    }
    currentBlock_ = nullptr;

    // In successBlock: extract payload 0
    setInsertBlock(successBlock);
    if (exprTy->isNicheOptimized) {
        return val;
    } else {
        Instruction gfp;
        gfp.opcode = Opcode::VariantPayloadPtr;
        gfp.result = nextValueId();
        gfp.op1    = trySlotPtr;
        gfp.intImm = 0;
        gfp.intImm2 = 0;
        gfp.type   = exprTy;
        emit(gfp);

        const sema::Type* innerTy = (!exprTy->enumVariants.empty() && !exprTy->enumVariants[0].payloadTypes.empty())
                                      ? exprTy->enumVariants[0].payloadTypes[0]
                                      : checker_.context().getI32();

        Instruction loadPayload;
        loadPayload.opcode = Opcode::Load;
        loadPayload.result = nextValueId();
        loadPayload.op1    = gfp.result;
        loadPayload.type   = innerTy;
        emit(loadPayload);
        return loadPayload.result;
    }
}

ValueId IRBuilder::lowerTernaryExpr(TernaryExpr& expr) {
    if (!currentBlock_ || isCurrentBlockTerminated() || !expr.condition) {
        return InvalidValue;
    }

    auto resultTy = checker_.getExprType(&expr);
    if (!resultTy) resultTy = checker_.context().getI32();

    // Allocate result slot for short-circuit branch merge
    Instruction resultSlot;
    resultSlot.opcode = Opcode::Alloca;
    resultSlot.result = nextValueId();
    resultSlot.type   = resultTy;
    emit(resultSlot);

    ValueId condVal = lowerExpr(*expr.condition);
    auto condTy = checker_.getExprType(expr.condition.get());
    if (condTy && !condTy->isBool()) {
        condVal = emitCastIfNeeded(condVal, condTy, checker_.context().getBool());
    }

    auto thenBlock  = currentFunction_->createBlock(nextLabel("tern.then"));
    auto elseBlock  = currentFunction_->createBlock(nextLabel("tern.else"));
    auto mergeBlock = currentFunction_->createBlock(nextLabel("tern.merge"));

    Instruction br;
    br.opcode = Opcode::Branch;
    br.op1    = condVal;
    br.label1 = thenBlock->label;
    br.label2 = elseBlock->label;
    emit(br);

    // Then branch
    setInsertBlock(thenBlock);
    ValueId thenVal = lowerExpr(*expr.thenExpr);
    thenVal = emitCastIfNeeded(thenVal, checker_.getExprType(expr.thenExpr.get()), resultTy);
    Instruction storeThen;
    storeThen.opcode = Opcode::Store;
    storeThen.op1    = resultSlot.result;
    storeThen.op2    = thenVal;
    emit(storeThen);
    if (currentBlock_ && !isCurrentBlockTerminated()) {
        Instruction jmp;
        jmp.opcode = Opcode::Jump;
        jmp.label1 = mergeBlock->label;
        emit(jmp);
    }

    // Else branch
    setInsertBlock(elseBlock);
    ValueId elseVal = lowerExpr(*expr.elseExpr);
    elseVal = emitCastIfNeeded(elseVal, checker_.getExprType(expr.elseExpr.get()), resultTy);
    Instruction storeElse;
    storeElse.opcode = Opcode::Store;
    storeElse.op1    = resultSlot.result;
    storeElse.op2    = elseVal;
    emit(storeElse);
    if (currentBlock_ && !isCurrentBlockTerminated()) {
        Instruction jmp;
        jmp.opcode = Opcode::Jump;
        jmp.label1 = mergeBlock->label;
        emit(jmp);
    }

    // Merge block
    setInsertBlock(mergeBlock);
    Instruction loadRes;
    loadRes.opcode = Opcode::Load;
    loadRes.result = nextValueId();
    loadRes.op1    = resultSlot.result;
    loadRes.type   = resultTy;
    emit(loadRes);
    return loadRes.result;
}

ValueId IRBuilder::lowerLambda(ast::LambdaExpr& expr) {
    std::string lambdaName = nextLabel("__tamarin_lambda");
    auto exprTy = checker_.getExprType(&expr);
    const sema::Type* retTy = (exprTy && exprTy->isFunction() && exprTy->returnType)
                                  ? exprTy->returnType
                                  : checker_.context().getI32();

    const auto* caps = checker_.getLambdaCaptures(&expr);
    ValueId outerThisVal = currentThisValue_;
    const sema::Type* outerRecTy = currentRecord_;
    bool outerMethodConst = isCurrentMethodConst_;
    bool captureThis = false;
    if (outerThisVal != InvalidValue && outerRecTy != nullptr) {
        std::unordered_set<std::string> referencedIds;
        if (expr.exprBody) collectReferencedIdentifiers(*expr.exprBody, referencedIds);
        if (expr.blockBody) collectReferencedIdentifiers(*expr.blockBody, referencedIds);
        if (referencedIds.count("__tamarin_uses_this")) {
            captureThis = true;
        } else {
            for (const auto& id : referencedIds) {
                if (outerRecTy->findField(id) || outerRecTy->findMethod(id)) {
                    captureThis = true;
                    break;
                }
            }
        }
    }

    size_t localCapCount = caps ? caps->size() : 0;
    bool hasCaptures = (localCapCount > 0) || captureThis;

    ValueId envAllocPtr = InvalidValue;
    const sema::Type* envStructTy = nullptr;
    std::vector<const sema::Type*> envElemTypes;
    size_t thisFieldIdx = localCapCount;

    // Pack captured variable addresses (and implicit `this`) into a stack tuple passed as __env,
    // then bind it to FunctionPtr.op1 when returning the closure value.
    if (hasCaptures) {
        if (caps) {
            for (const auto& cap : *caps) {
                envElemTypes.push_back(checker_.context().getReference(cap.type, false));
            }
        }
        if (captureThis) {
            thisFieldIdx = envElemTypes.size();
            envElemTypes.push_back(checker_.context().getReference(outerRecTy, outerMethodConst));
        }
        envStructTy = checker_.context().getTuple(envElemTypes);

        Instruction envAlloca;
        envAlloca.opcode = Opcode::Alloca;
        envAlloca.result = nextValueId();
        envAlloca.type   = envStructTy;
        emit(envAlloca);
        envAllocPtr = envAlloca.result;

        if (caps) {
            for (size_t i = 0; i < caps->size(); ++i) {
                const auto& cap = (*caps)[i];
                const Binding* b = lookupBinding(cap.name);

                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1    = envAlloca.result;
                gfp.intImm = static_cast<int64_t>(i);
                gfp.type   = envElemTypes[i];
                emit(gfp);

                Instruction storeInst;
                storeInst.opcode = Opcode::Store;
                storeInst.op1    = gfp.result;
                storeInst.op2    = b ? b->ptr : InvalidValue;
                emit(storeInst);
            }
        }
        if (captureThis) {
            Instruction gfp;
            gfp.opcode = Opcode::GetFieldPtr;
            gfp.result = nextValueId();
            gfp.op1    = envAlloca.result;
            gfp.intImm = static_cast<int64_t>(thisFieldIdx);
            gfp.type   = envElemTypes[thisFieldIdx];
            emit(gfp);

            Instruction storeInst;
            storeInst.opcode = Opcode::Store;
            storeInst.op1    = gfp.result;
            storeInst.op2    = outerThisVal;
            emit(storeInst);
        }
    }

    auto lambdaFn = currentModule_->createFunction(lambdaName, retTy);
    {
        OutlinedFunctionScope lambdaScope(*this);

        // Param 0: hidden __env (ptr)
        ValueId envParamVal = nextValueId();
        const sema::Type* envPtrTy = hasCaptures
            ? checker_.context().getReference(envStructTy, false)
            : checker_.context().getReference(checker_.context().getI8(), false);
        lambdaFn->params.push_back(IRParam{"__env", envPtrTy, envParamVal});

        for (const auto& param : expr.params) {
            ValueId pVal = nextValueId();
            const sema::Type* pTy = nullptr;
            if (param.type && param.type->kind != ast::TypeNodeKind::Auto) {
                pTy = checker_.resolveType(*param.type);
            } else {
                pTy = checker_.context().getI32();
            }
            if (param.isArray) {
                pTy = checker_.context().getArrayView(pTy, param.isConst);
            }
            lambdaFn->params.push_back(IRParam{param.name, pTy, pVal});
        }

        currentFunction_ = lambdaFn;
        auto entryBlock = lambdaFn->createBlock("entry");
        setInsertBlock(entryBlock);
        pushScope();

        // Bind captures
        if (hasCaptures) {
            if (caps) {
                for (size_t i = 0; i < caps->size(); ++i) {
                    const auto& cap = (*caps)[i];

                    Instruction gfp;
                    gfp.opcode = Opcode::GetFieldPtr;
                    gfp.result = nextValueId();
                    gfp.op1    = envParamVal;
                    gfp.intImm = static_cast<int64_t>(i);
                    gfp.type   = envElemTypes[i];
                    emit(gfp);

                    Instruction loadPtr;
                    loadPtr.opcode = Opcode::Load;
                    loadPtr.result = nextValueId();
                    loadPtr.op1    = gfp.result;
                    loadPtr.type   = envElemTypes[i];
                    emit(loadPtr);

                    Binding b;
                    b.ptr = loadPtr.result;
                    b.type = cap.type;
                    b.isConst = !cap.isMutable;
                    if (cap.type && cap.type->isArray() && cap.type->arraySize >= 0) {
                        b.arrayLenValueId = emitIntConstant(cap.type->arraySize, checker_.context().getI64());
                    }
                    setBinding(cap.name, std::move(b));
                }
            }
            if (captureThis) {
                Instruction gfp;
                gfp.opcode = Opcode::GetFieldPtr;
                gfp.result = nextValueId();
                gfp.op1    = envParamVal;
                gfp.intImm = static_cast<int64_t>(thisFieldIdx);
                gfp.type   = envElemTypes[thisFieldIdx];
                emit(gfp);

                Instruction loadThis;
                loadThis.opcode = Opcode::Load;
                loadThis.result = nextValueId();
                loadThis.op1    = gfp.result;
                loadThis.type   = envElemTypes[thisFieldIdx];
                emit(loadThis);

                currentThisValue_ = loadThis.result;
                currentRecord_ = outerRecTy;
                isCurrentMethodConst_ = outerMethodConst;
            }
        }

        for (size_t i = 0; i < expr.params.size(); ++i) {
            const auto& param = expr.params[i];
            auto pTy = lambdaFn->params[i + 1].type;
            auto pVal = lambdaFn->params[i + 1].valueId;

            Instruction allocaInst;
            allocaInst.opcode = Opcode::Alloca;
            allocaInst.result = nextValueId();
            allocaInst.type   = pTy;
            emit(allocaInst);

            Instruction storeInst;
            storeInst.opcode = Opcode::Store;
            storeInst.op1    = allocaInst.result;
            storeInst.op2    = pVal;
            emit(storeInst);

            Binding b;
            b.ptr = allocaInst.result;
            b.type = pTy;
            b.isConst = param.isConst;
            b.isParameter = true;
            registerParamCleanup(param.name, b);
            setBinding(param.name, std::move(b));
        }

        if (expr.exprBody) {
            ValueId bodyVal = lowerExpr(*expr.exprBody);
            bodyVal = emitCastIfNeeded(bodyVal, checker_.getExprType(expr.exprBody.get()), retTy);
            emitCleanupsUpTo(0);
            Instruction retInst;
            retInst.opcode = Opcode::Return;
            retInst.op1 = (retTy && !retTy->isVoid()) ? bodyVal : InvalidValue;
            emit(retInst);
        } else if (expr.blockBody) {
            lowerStmt(*expr.blockBody);
            if (currentBlock_ && !isCurrentBlockTerminated()) {
                emitCleanupsUpTo(0);
                Instruction retInst;
                retInst.opcode = Opcode::Return;
                retInst.op1 = (retTy && !retTy->isVoid()) ? emitIntConstant(0, retTy) : InvalidValue;
                emit(retInst);
            }
        } else {
            Instruction retInst;
            retInst.opcode = Opcode::Return;
            retInst.op1 = (retTy && !retTy->isVoid()) ? emitIntConstant(0, retTy) : InvalidValue;
            emit(retInst);
        }

        popScope();
    }

    Instruction fptr;
    fptr.opcode = Opcode::FunctionPtr;
    fptr.result = nextValueId();
    fptr.type   = exprTy ? exprTy : checker_.context().getFunction(retTy, {});
    fptr.strImm = lambdaName;
    fptr.op1    = hasCaptures ? envAllocPtr : InvalidValue;
    emit(fptr);
    return fptr.result;
}

} // namespace tamarin::ir
