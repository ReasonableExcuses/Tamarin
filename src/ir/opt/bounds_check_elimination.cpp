// bounds_check_elimination.cpp - Redundant bounds-check elimination pass.
#include "tamarin/ir/opt/bounds_check_elimination.h"

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace tamarin::ir::opt {

namespace {

constexpr int64_t kMaxDominatedOffset = 4096;

bool isUnsignedIntType(const sema::Type* ty) noexcept {
    if (!ty) return false;
    switch (ty->kind) {
        case sema::TypeKind::U8:
        case sema::TypeKind::U16:
        case sema::TypeKind::U32:
        case sema::TypeKind::U64:
        case sema::TypeKind::Usize:
            return true;
        default:
            return false;
    }
}

int intBitWidth(const sema::Type* ty) noexcept {
    if (!ty) return 0;
    switch (ty->kind) {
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

bool isPowerOfTwoPositive(int64_t v) noexcept {
    return v > 0 && (static_cast<uint64_t>(v) & (static_cast<uint64_t>(v) - 1)) == 0;
}

struct OffsetKey {
    ValueId base = InvalidValue;
    int64_t offset = 0;
    uint64_t lowZeroMask = 0;     // Proven zero low bits in `base` (e.g. x * 4 -> 0b11).
    bool boundedToU32 = false;    // Proven 0 <= base <= UINT32_MAX, so +k (k <= 4096) cannot wrap i64/u64.
};

struct CheckedEntry {
    ValueId arrKey = InvalidValue;
    ValueId idxKey = InvalidValue;
    OffsetKey offKey;
    bool hasOffsetKey = false;
};

} // namespace

bool BoundsCheckEliminationPass::runOnFunction(IRFunction& fn, const sema::TypeContext* /*typeCtx*/) {
    std::unordered_map<ValueId, const sema::Type*> valueTypes;
    std::unordered_map<ValueId, int64_t> intConsts;
    std::unordered_map<ValueId, const Instruction*> defs;
    std::unordered_set<ValueId> escapedAllocas;

    for (const auto& param : fn.params) {
        valueTypes[param.valueId] = param.type;
    }
    for (const auto& blk : fn.blocks) {
        for (const auto& inst : blk->instructions) {
            if (inst.result != InvalidValue) {
                if (inst.type != nullptr) {
                    valueTypes[inst.result] = inst.type;
                }
                defs[inst.result] = &inst;
                if (inst.opcode == Opcode::IConst) {
                    intConsts[inst.result] = inst.intImm;
                } else if (inst.opcode == Opcode::Cast && intConsts.count(inst.op1) > 0 && intConsts[inst.op1] >= 0) {
                    int sw = intBitWidth(valueTypes[inst.op1]);
                    int dw = intBitWidth(inst.type);
                    if (sw > 0 && dw >= sw) {
                        intConsts[inst.result] = intConsts[inst.op1];
                    }
                }
            }
            // Conservatively treat any alloca whose address is passed/stored/taken outside
            // direct Load/Store dst as escaped so intra-block store forwarding stays sound.
            if (inst.opcode == Opcode::Store) {
                escapedAllocas.insert(inst.op2);
            } else if (inst.opcode != Opcode::Load && inst.opcode != Opcode::BoundsCheck &&
                       inst.opcode != Opcode::GetLen) {
                if (inst.op1 != InvalidValue) escapedAllocas.insert(inst.op1);
                if (inst.op2 != InvalidValue) escapedAllocas.insert(inst.op2);
                if (inst.op3 != InvalidValue) escapedAllocas.insert(inst.op3);
                for (ValueId arg : inst.callArgs) {
                    escapedAllocas.insert(arg);
                }
            }
        }
    }

    RangeAnalysis ra;
    ra.analyze(fn);

    bool changed = false;

    for (auto& blk : fn.blocks) {
        // Per-block known values stored into non-escaped allocas (cleared on intervening writes).
        std::unordered_map<ValueId, ValueId> allocaValues;
        std::unordered_map<ValueId, ValueId> loadCanonical;
        std::vector<CheckedEntry> checked;

        auto resolveVal = [&](ValueId v) -> ValueId {
            for (int depth = 0; depth < 8; ++depth) {
                auto it = loadCanonical.find(v);
                if (it == loadCanonical.end() || it->second == v) break;
                v = it->second;
            }
            return v;
        };

        auto getLowZeroMask = [&](ValueId v) -> uint64_t {
            v = resolveVal(v);
            auto dIt = defs.find(v);
            if (dIt == defs.end()) return 0;
            const Instruction* d = dIt->second;
            if (d->opcode == Opcode::Mul) {
                auto c1 = intConsts.find(resolveVal(d->op1));
                auto c2 = intConsts.find(resolveVal(d->op2));
                int64_t mult = 0;
                if (c2 != intConsts.end()) mult = c2->second;
                else if (c1 != intConsts.end()) mult = c1->second;
                if (isPowerOfTwoPositive(mult)) {
                    return static_cast<uint64_t>(mult) - 1;
                }
            } else if (d->opcode == Opcode::Shl) {
                auto c2 = intConsts.find(resolveVal(d->op2));
                if (c2 != intConsts.end() && c2->second > 0 && c2->second < 63) {
                    return (1ULL << c2->second) - 1;
                }
            }
            return 0;
        };

        auto isBoundedToU32 = [&](ValueId v) -> bool {
            v = resolveVal(v);
            auto tIt = valueTypes.find(v);
            const sema::Type* ty = (tIt != valueTypes.end()) ? tIt->second : nullptr;
            int w = intBitWidth(ty);
            if (w > 0 && w <= 32 && isUnsignedIntType(ty)) {
                return true;
            }
            if (ra.hasInterval(v)) {
                Interval iv = ra.getInterval(v);
                if (!iv.isEmpty() && iv.hasLower && iv.min >= 0 &&
                    iv.hasUpper && iv.max <= static_cast<int64_t>(UINT32_MAX)) {
                    return true;
                }
            }
            return false;
        };

        auto decomposeOffset = [&](ValueId v) -> OffsetKey {
            OffsetKey key;
            v = resolveVal(v);

            // Unwrap widening integer cast (always safe for unsigned; signed only if non-negative).
            for (int depth = 0; depth < 4; ++depth) {
                auto dIt = defs.find(v);
                if (dIt == defs.end() || dIt->second->opcode != Opcode::Cast) break;
                const Instruction* d = dIt->second;
                ValueId src = resolveVal(d->op1);
                auto stIt = valueTypes.find(src);
                auto dtIt = valueTypes.find(d->result);
                if (stIt == valueTypes.end() || dtIt == valueTypes.end()) break;
                int sw = intBitWidth(stIt->second);
                int dw = intBitWidth(dtIt->second);
                if (sw == 0 || dw < sw) break;
                if (isUnsignedIntType(stIt->second) ||
                    (ra.hasInterval(src) && ra.getInterval(src).isNonNegative())) {
                    v = src;
                    continue;
                }
                break;
            }

            key.base = v;
            key.offset = 0;
            key.lowZeroMask = getLowZeroMask(v);
            key.boundedToU32 = isBoundedToU32(v);

            auto dIt = defs.find(v);
            if (dIt == defs.end()) return key;
            const Instruction* d = dIt->second;

            if (d->opcode == Opcode::Add || d->opcode == Opcode::Or) {
                ValueId a = resolveVal(d->op1);
                ValueId b = resolveVal(d->op2);
                auto ca = intConsts.find(a);
                auto cb = intConsts.find(b);
                ValueId candBase = InvalidValue;
                int64_t candOff = -1;
                if (cb != intConsts.end() && cb->second >= 0 && cb->second <= kMaxDominatedOffset) {
                    candBase = a;
                    candOff = cb->second;
                } else if (ca != intConsts.end() && ca->second >= 0 && ca->second <= kMaxDominatedOffset) {
                    candBase = b;
                    candOff = ca->second;
                }
                if (candBase != InvalidValue) {
                    uint64_t zmask = getLowZeroMask(candBase);
                    auto resTyIt = valueTypes.find(d->result);
                    int resWidth = (resTyIt != valueTypes.end()) ? intBitWidth(resTyIt->second) : 0;
                    // boundedToU32 is only wrap-free when the addition executes in 64-bit width.
                    bool b32 = (resWidth >= 64) && isBoundedToU32(candBase);
                    bool orExact = (d->opcode == Opcode::Add) ||
                                   ((zmask & static_cast<uint64_t>(candOff)) == static_cast<uint64_t>(candOff));
                    if (orExact && (zmask >= static_cast<uint64_t>(candOff) || b32)) {
                        key.base = candBase;
                        key.offset = candOff;
                        key.lowZeroMask = zmask;
                        key.boundedToU32 = b32;
                    }
                }
            }
            return key;
        };

        auto isDominatedByPriorCheck = [&](ValueId arrKey, ValueId idxKey, const OffsetKey& cur) -> bool {
            for (const auto& prev : checked) {
                if (prev.arrKey != arrKey) continue;
                if (prev.idxKey == idxKey) return true;
                if (prev.hasOffsetKey && prev.offKey.base == cur.base &&
                    cur.offset >= 0 && cur.offset <= prev.offKey.offset) {
                    // Soundness: zero low bits >= prev.offset guarantees base + [0..prev.offset]
                    // cannot carry/wrap; boundedToU32 guarantees base + prev.offset <= UINT32_MAX + 4096.
                    if (prev.offKey.lowZeroMask >= static_cast<uint64_t>(prev.offKey.offset) ||
                        prev.offKey.boundedToU32) {
                        return true;
                    }
                }
            }
            return false;
        };

        for (auto& inst : blk->instructions) {
            if (inst.opcode == Opcode::Store) {
                // TIR Store convention: op1 = dst pointer/alloca, op2 = stored value.
                if (inst.op1 != InvalidValue && escapedAllocas.count(inst.op1) == 0) {
                    allocaValues[inst.op1] = resolveVal(inst.op2);
                } else if (inst.op1 != InvalidValue) {
                    allocaValues.erase(inst.op1);
                }
                continue;
            }
            if (inst.opcode == Opcode::Load) {
                if (inst.result != InvalidValue && inst.op1 != InvalidValue) {
                    auto it = allocaValues.find(inst.op1);
                    if (it != allocaValues.end()) {
                        loadCanonical[inst.result] = it->second;
                    }
                }
                continue;
            }
            if (inst.opcode == Opcode::Call || inst.opcode == Opcode::CallVirtual) {
                // Conservatively invalidate cached escaped values; non-escaped allocas cannot be mutated.
                continue;
            }
            if (inst.opcode != Opcode::BoundsCheck) continue;

            ValueId idxVal = inst.op1;
            ValueId arrVal = inst.op2;
            const sema::Type* arrTy = nullptr;

            auto it = valueTypes.find(arrVal);
            if (it != valueTypes.end()) {
                arrTy = it->second;
                if (arrTy && arrTy->isReference()) {
                    arrTy = arrTy->elementType;
                }
            }

            ValueId arrKey = resolveVal(arrVal);
            ValueId idxKey = resolveVal(idxVal);
            OffsetKey offKey = decomposeOffset(idxKey);

            // Soundness: elide only when RangeAnalysis proves 0 <= idx < len(arr) on all paths,
            // or when an earlier BoundsCheck in this exact basic block strictly dominates this one.
            if (ra.isProvenWithinBounds(blk.get(), idxVal, arrVal, arrTy) ||
                isDominatedByPriorCheck(arrKey, idxKey, offKey)) {
                inst.opcode = Opcode::Nop;
                inst.op1 = InvalidValue;
                inst.op2 = InvalidValue;
                inst.op3 = InvalidValue;
                eliminatedCount_++;
                changed = true;
            } else {
                CheckedEntry entry;
                entry.arrKey = arrKey;
                entry.idxKey = idxKey;
                entry.offKey = offKey;
                entry.hasOffsetKey = (offKey.base != InvalidValue &&
                                      (offKey.lowZeroMask > 0 || offKey.boundedToU32));
                checked.push_back(entry);
            }
        }
    }

    return changed;
}

} // namespace tamarin::ir::opt
