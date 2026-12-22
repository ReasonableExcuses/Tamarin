// pass_manager.cpp - TIR pass pipeline and constant-prop/DCE pass.
#include "tamarin/ir/opt/pass_manager.h"
#include "tamarin/ir/opt/bounds_check_elimination.h"
#include "tamarin/ir/opt/alias_analysis.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace tamarin::ir::opt {

namespace {

int getIntWidth(const sema::Type* ty) noexcept {
    if (!ty) return 0;
    switch (ty->kind) {
        case sema::TypeKind::Bool:  return 1;
        case sema::TypeKind::I8:
        case sema::TypeKind::U8:    return 8;
        case sema::TypeKind::I16:
        case sema::TypeKind::U16:   return 16;
        case sema::TypeKind::I32:
        case sema::TypeKind::U32:   return 32;
        case sema::TypeKind::I64:
        case sema::TypeKind::Isize:
        case sema::TypeKind::U64:
        case sema::TypeKind::Usize: return 64;
        default: return 0;
    }
}

uint64_t widthMask(int width) noexcept {
    if (width >= 64) return ~0ULL;
    if (width <= 0) return 0ULL;
    return (1ULL << width) - 1ULL;
}

int64_t wrapIntResult(uint64_t raw, const sema::Type* ty) noexcept {
    int width = getIntWidth(ty);
    if (width == 1) {
        return (raw != 0) ? 1 : 0;
    }
    uint64_t masked = raw & widthMask(width);
    if (ty && ty->isSigned() && width > 0 && width < 64) {
        uint64_t signBit = 1ULL << (width - 1);
        if (masked & signBit) {
            masked |= ~widthMask(width);
        }
    }
    return static_cast<int64_t>(masked);
}

int64_t minSignedForWidth(int width) noexcept {
    if (width == 8) return -128;
    if (width == 16) return -32768;
    if (width == 32) return -2147483648LL;
    return INT64_MIN;
}

// Preconditions for DCE: opcodes listed here have no memory writes, traps, or control-flow effects.
// Integer division/remainder are excluded because zero or INT_MIN/-1 operands can trap.
bool isPureDeadCodeEligible(Opcode op) noexcept {
    switch (op) {
        case Opcode::Nop:
        case Opcode::IConst:
        case Opcode::FConst:
        case Opcode::BoolConst:
        case Opcode::Add:
        case Opcode::Sub:
        case Opcode::Mul:
        case Opcode::FAdd:
        case Opcode::FSub:
        case Opcode::FMul:
        case Opcode::And:
        case Opcode::Or:
        case Opcode::Xor:
        case Opcode::Shl:
        case Opcode::AShr:
        case Opcode::LShr:
        case Opcode::ICmpEq:
        case Opcode::ICmpNe:
        case Opcode::ICmpSLt:
        case Opcode::ICmpSLe:
        case Opcode::ICmpSGt:
        case Opcode::ICmpSGe:
        case Opcode::ICmpULt:
        case Opcode::ICmpULe:
        case Opcode::ICmpUGt:
        case Opcode::ICmpUGe:
        case Opcode::FCmpEq:
        case Opcode::FCmpNe:
        case Opcode::FCmpLt:
        case Opcode::FCmpLe:
        case Opcode::FCmpGt:
        case Opcode::FCmpGe:
        case Opcode::Cast:
        case Opcode::GetLen:
        case Opcode::MakeView:
        case Opcode::GetFieldPtr:
        case Opcode::GetArrayElemPtr:
        case Opcode::GlobalPtr:
        case Opcode::FunctionPtr:
        case Opcode::GetVTablePtr:
        case Opcode::VecSplat:
        case Opcode::VecExtract:
        case Opcode::VecInsert:
        case Opcode::VecShuffle:
        case Opcode::VecReduceAdd:
        case Opcode::VecDot:
            return true;
        default:
            return false;
    }
}

} // namespace

bool ConstantPropDCEPass::runOnFunction(IRFunction& fn, const sema::TypeContext* /*typeCtx*/) {
    bool changed = false;

    // Bounded fixed-point loop interleaving folding and DCE.
    for (int iter = 0; iter < 4; ++iter) {
        bool iterChanged = false;

        std::unordered_map<ValueId, int64_t> intConsts;
        std::unordered_map<ValueId, const sema::Type*> valueTypes;
        for (const auto& param : fn.params) {
            if (param.type) valueTypes[param.valueId] = param.type;
        }
        for (const auto& blk : fn.blocks) {
            for (const auto& inst : blk->instructions) {
                if (inst.result != InvalidValue && inst.type) {
                    valueTypes[inst.result] = inst.type;
                }
                if (inst.opcode == Opcode::IConst && inst.result != InvalidValue) {
                    intConsts[inst.result] = inst.intImm;
                } else if (inst.opcode == Opcode::BoolConst && inst.result != InvalidValue) {
                    intConsts[inst.result] = inst.intImm ? 1 : 0;
                }
            }
        }

        // Fold pure integer casts and binary ops with constant operands, wrapping to dstW.
        // Out-of-range shifts and trapping div/rem (b == 0 or INT_MIN / -1) are left intact.
        for (auto& blk : fn.blocks) {
            for (auto& inst : blk->instructions) {
                if (inst.result == InvalidValue || !inst.type) continue;
                int dstW = getIntWidth(inst.type);
                if (dstW == 0) continue;

                if (inst.opcode == Opcode::Cast) {
                    auto cIt = intConsts.find(inst.op1);
                    auto tIt = valueTypes.find(inst.op1);
                    if (cIt == intConsts.end() || tIt == valueTypes.end()) continue;
                    int srcW = getIntWidth(tIt->second);
                    if (srcW == 0) continue;

                    int64_t val = wrapIntResult(static_cast<uint64_t>(cIt->second), inst.type);
                    inst.opcode = inst.type->isBool() ? Opcode::BoolConst : Opcode::IConst;
                    inst.op1 = InvalidValue;
                    inst.op2 = InvalidValue;
                    inst.op3 = InvalidValue;
                    inst.intImm = val;
                    intConsts[inst.result] = val;
                    iterChanged = true;
                    continue;
                }

                if (inst.type->isBool()) continue;
                auto c1 = intConsts.find(inst.op1);
                auto c2 = intConsts.find(inst.op2);
                if (c1 == intConsts.end() || c2 == intConsts.end()) continue;

                int64_t a = wrapIntResult(static_cast<uint64_t>(c1->second), inst.type);
                int64_t b = wrapIntResult(static_cast<uint64_t>(c2->second), inst.type);
                uint64_t ua = static_cast<uint64_t>(a) & widthMask(dstW);
                uint64_t ub = static_cast<uint64_t>(b) & widthMask(dstW);
                uint64_t out = 0;
                bool folded = true;

                switch (inst.opcode) {
                    case Opcode::Add:  out = ua + ub; break;
                    case Opcode::Sub:  out = ua - ub; break;
                    case Opcode::Mul:  out = ua * ub; break;
                    case Opcode::And:  out = ua & ub; break;
                    case Opcode::Or:   out = ua | ub; break;
                    case Opcode::Xor:  out = ua ^ ub; break;
                    case Opcode::Shl:
                        if (b < 0 || b >= dstW) folded = false;
                        else out = ua << static_cast<unsigned>(b);
                        break;
                    case Opcode::LShr:
                        if (b < 0 || b >= dstW) folded = false;
                        else out = ua >> static_cast<unsigned>(b);
                        break;
                    case Opcode::AShr:
                        if (b < 0 || b >= dstW) folded = false;
                        else out = static_cast<uint64_t>(a >> static_cast<unsigned>(b));
                        break;
                    case Opcode::SDiv:
                        if (b == 0 || (a == minSignedForWidth(dstW) && b == -1)) folded = false;
                        else out = static_cast<uint64_t>(a / b);
                        break;
                    case Opcode::SRem:
                        if (b == 0 || (a == minSignedForWidth(dstW) && b == -1)) folded = false;
                        else out = static_cast<uint64_t>(a % b);
                        break;
                    case Opcode::UDiv:
                        if (ub == 0) folded = false;
                        else out = ua / ub;
                        break;
                    case Opcode::URem:
                        if (ub == 0) folded = false;
                        else out = ua % ub;
                        break;
                    default:
                        folded = false;
                        break;
                }

                if (folded) {
                    int64_t finalVal = wrapIntResult(out, inst.type);
                    inst.opcode = Opcode::IConst;
                    inst.op1 = InvalidValue;
                    inst.op2 = InvalidValue;
                    inst.op3 = InvalidValue;
                    inst.intImm = finalVal;
                    intConsts[inst.result] = finalVal;
                    iterChanged = true;
                }
            }
        }

        // Erase Nops and unused pure instructions.
        // StringConst.op1 encodes byte length rather than an SSA ValueId, so skip it in liveness.
        std::unordered_set<ValueId> usedValues;
        for (const auto& blk : fn.blocks) {
            for (const auto& inst : blk->instructions) {
                if (inst.opcode != Opcode::StringConst && inst.op1 != InvalidValue) {
                    usedValues.insert(inst.op1);
                }
                if (inst.op2 != InvalidValue) usedValues.insert(inst.op2);
                if (inst.op3 != InvalidValue) usedValues.insert(inst.op3);
                for (ValueId arg : inst.callArgs) {
                    if (arg != InvalidValue) usedValues.insert(arg);
                }
            }
        }

        for (auto& blk : fn.blocks) {
            auto oldSize = blk->instructions.size();
            std::erase_if(blk->instructions, [&](const Instruction& inst) {
                if (inst.opcode == Opcode::Nop) return true;
                if (inst.result != InvalidValue && isPureDeadCodeEligible(inst.opcode) &&
                    usedValues.find(inst.result) == usedValues.end()) {
                    return true;
                }
                return false;
            });
            if (blk->instructions.size() != oldSize) {
                iterChanged = true;
            }
        }

        if (!iterChanged) break;
        changed = true;
    }

    return changed;
}

bool PassManager::run(IRModule& module, const sema::TypeContext* typeCtx) {
    bool anyChanged = false;

    // Run function passes on every function
    for (const auto& fn : module.functions) {
        if (!fn) continue;
        for (const auto& pass : functionPasses_) {
            if (pass->runOnFunction(*fn, typeCtx)) {
                anyChanged = true;
            }
        }
    }

    // Run module passes
    for (const auto& pass : modulePasses_) {
        if (pass->runOnModule(module, typeCtx)) {
            anyChanged = true;
        }
    }

    return anyChanged;
}

PassManager PassManager::createDefaultPipeline(int optLevel) {
    PassManager pm;
    if (optLevel >= 1) {
        pm.addFunctionPass(std::make_unique<ConstantPropDCEPass>());
        pm.addFunctionPass(std::make_unique<BoundsCheckEliminationPass>());
        pm.addFunctionPass(std::make_unique<AliasAnalysis>());
    }
    return pm;
}

} // namespace tamarin::ir::opt
