// bounds_check_elimination.cpp - Redundant bounds-check elimination pass.
#include "tamarin/ir/opt/bounds_check_elimination.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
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

bool isSignedIntType(const sema::Type* ty) noexcept {
    if (!ty) return false;
    switch (ty->kind) {
        case sema::TypeKind::I8:
        case sema::TypeKind::I16:
        case sema::TypeKind::I32:
        case sema::TypeKind::I64:
        case sema::TypeKind::Isize:
            return true;
        default:
            return false;
    }
}

bool isICmpOpcode(Opcode op) noexcept {
    switch (op) {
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
            return true;
        default:
            return false;
    }
}

Opcode negateICmp(Opcode op) noexcept {
    switch (op) {
        case Opcode::ICmpEq:  return Opcode::ICmpNe;
        case Opcode::ICmpNe:  return Opcode::ICmpEq;
        case Opcode::ICmpSLt: return Opcode::ICmpSGe;
        case Opcode::ICmpSLe: return Opcode::ICmpSGt;
        case Opcode::ICmpSGt: return Opcode::ICmpSLe;
        case Opcode::ICmpSGe: return Opcode::ICmpSLt;
        case Opcode::ICmpULt: return Opcode::ICmpUGe;
        case Opcode::ICmpULe: return Opcode::ICmpUGt;
        case Opcode::ICmpUGt: return Opcode::ICmpULe;
        case Opcode::ICmpUGe: return Opcode::ICmpULt;
        default:              return op;
    }
}

Opcode swapICmp(Opcode op) noexcept {
    switch (op) {
        case Opcode::ICmpEq:  return Opcode::ICmpEq;
        case Opcode::ICmpNe:  return Opcode::ICmpNe;
        case Opcode::ICmpSLt: return Opcode::ICmpSGt;
        case Opcode::ICmpSLe: return Opcode::ICmpSGe;
        case Opcode::ICmpSGt: return Opcode::ICmpSLt;
        case Opcode::ICmpSGe: return Opcode::ICmpSLe;
        case Opcode::ICmpULt: return Opcode::ICmpUGt;
        case Opcode::ICmpULe: return Opcode::ICmpUGe;
        case Opcode::ICmpUGt: return Opcode::ICmpULt;
        case Opcode::ICmpUGe: return Opcode::ICmpULe;
        default:              return op;
    }
}

struct BlockGuardFacts {
    std::unordered_map<ValueId, int64_t> minSliceLen;
    std::unordered_map<ValueId, std::unordered_set<ValueId>> minSliceLenSym;
    std::unordered_map<ValueId, Interval> refinedIntervals;
    std::unordered_map<ValueId, std::unordered_set<int64_t>> excludedValues;
    // Wrap-free inequalities proven on dominating edge:
    //   symLe[a] contains b  =>  a <= b  (unsigned)
    //   subBound[cap][base] contains bound  =>  base <= cap - bound  (unsigned, with bound <= cap)
    std::unordered_map<ValueId, std::unordered_set<ValueId>> symLe;
    std::unordered_map<ValueId, std::unordered_map<ValueId, std::unordered_set<ValueId>>> subLe;

    void applyMinLen(ValueId arrKey, int64_t k) {
        if (k <= 0) return;
        auto it = minSliceLen.find(arrKey);
        if (it == minSliceLen.end() || k > it->second) {
            minSliceLen[arrKey] = k;
        }
    }

    void refineInterval(ValueId varKey, const Interval& iv) {
        if (iv.isEmpty()) return;
        auto it = refinedIntervals.find(varKey);
        if (it == refinedIntervals.end()) {
            refinedIntervals[varKey] = iv;
        } else {
            it->second = it->second.intersect(iv);
        }
    }
};

struct DominatorInfo {
    std::vector<std::vector<size_t>> preds;
    std::vector<std::vector<uint64_t>> dom; // dom[b] bitset of blocks dominating b
    size_t words = 0;

    bool dominates(size_t a, size_t b) const noexcept {
        if (a >= dom.size() || b >= dom.size()) return false;
        return (dom[b][a >> 6] & (1ULL << (a & 63))) != 0;
    }
};

DominatorInfo computeDominators(const IRFunction& fn,
                                const std::unordered_map<std::string, size_t>& labelToIdx) {
    DominatorInfo info;
    const size_t n = fn.blocks.size();
    info.preds.resize(n);
    info.words = (n + 63) / 64;
    info.dom.assign(n, std::vector<uint64_t>(info.words, ~0ULL));
    if (n == 0) return info;

    // Mask out unused high bits in the final word.
    const uint64_t lastMask = (n & 63) == 0 ? ~0ULL : ((1ULL << (n & 63)) - 1ULL);
    for (size_t b = 0; b < n; ++b) {
        info.dom[b][info.words - 1] &= lastMask;
    }

    for (size_t b = 0; b < n; ++b) {
        const auto& insts = fn.blocks[b]->instructions;
        if (insts.empty()) continue;
        const auto& term = insts.back();
        if (term.opcode == Opcode::Jump) {
            auto it = labelToIdx.find(term.label1);
            if (it != labelToIdx.end()) info.preds[it->second].push_back(b);
        } else if (term.opcode == Opcode::Branch) {
            auto it1 = labelToIdx.find(term.label1);
            auto it2 = labelToIdx.find(term.label2);
            if (it1 != labelToIdx.end()) info.preds[it1->second].push_back(b);
            if (it2 != labelToIdx.end() && (it1 == labelToIdx.end() || it2->second != it1->second)) {
                info.preds[it2->second].push_back(b);
            }
        }
    }

    std::fill(info.dom[0].begin(), info.dom[0].end(), 0ULL);
    info.dom[0][0] = 1ULL;

    bool changed = true;
    std::vector<uint64_t> tmp(info.words);
    while (changed) {
        changed = false;
        for (size_t b = 1; b < n; ++b) {
            if (info.preds[b].empty()) {
                // Unreachable block: dominated only by itself.
                std::fill(tmp.begin(), tmp.end(), 0ULL);
                tmp[b >> 6] |= (1ULL << (b & 63));
            } else {
                std::copy(info.dom[info.preds[b][0]].begin(), info.dom[info.preds[b][0]].end(), tmp.begin());
                for (size_t k = 1; k < info.preds[b].size(); ++k) {
                    const auto& pd = info.dom[info.preds[b][k]];
                    for (size_t w = 0; w < info.words; ++w) tmp[w] &= pd[w];
                }
                tmp[b >> 6] |= (1ULL << (b & 63));
            }
            if (tmp != info.dom[b]) {
                info.dom[b] = tmp;
                changed = true;
            }
        }
    }
    return info;
}

const Instruction* findLastStoreTo(const BasicBlock* blk, ValueId ptr) {
    for (size_t i = blk->instructions.size(); i-- > 0;) {
        const auto& inst = blk->instructions[i];
        if (inst.opcode == Opcode::Store && inst.op1 == ptr) {
            return &inst;
        }
    }
    return nullptr;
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
    std::unordered_map<ValueId, int> storeCounts;
    std::unordered_map<ValueId, ValueId> singleStoreVal;
    std::unordered_map<std::string, size_t> labelToIdx;

    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        labelToIdx[fn.blocks[b]->label] = b;
    }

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
                storeCounts[inst.op1]++;
                singleStoreVal[inst.op1] = inst.op2;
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

    std::unordered_map<ValueId, ValueId> immutableSlotVal;
    for (const auto& [slot, cnt] : storeCounts) {
        if (cnt == 1 && escapedAllocas.count(slot) == 0) {
            immutableSlotVal[slot] = singleStoreVal[slot];
        }
    }

    RangeAnalysis ra;
    ra.analyze(fn);

    // Sound multi-store alloca interval union for non-escaped integer slots:
    // if every Store(slot, val) has a known bounded interval (from IConst or RangeAnalysis),
    // any Load(slot) lies in the union of those intervals.
    std::unordered_map<ValueId, Interval> slotUnionIntervals;
    {
        std::unordered_map<ValueId, std::vector<ValueId>> storesBySlot;
        for (const auto& blk : fn.blocks) {
            for (const auto& inst : blk->instructions) {
                if (inst.opcode == Opcode::Store && escapedAllocas.count(inst.op1) == 0) {
                    storesBySlot[inst.op1].push_back(inst.op2);
                }
            }
        }
        for (const auto& [slot, vals] : storesBySlot) {
            Interval acc = Interval::empty();
            bool allBounded = !vals.empty();
            for (ValueId v : vals) {
                Interval viv = Interval::unbounded();
                if (auto cIt = intConsts.find(v); cIt != intConsts.end()) {
                    viv = Interval::constant(cIt->second);
                } else if (ra.hasInterval(v)) {
                    viv = ra.getInterval(v);
                }
                if (!viv.isKnown()) {
                    allBounded = false;
                    break;
                }
                acc = acc.isEmpty() ? viv : acc.unionWith(viv);
            }
            if (allBounded && acc.isKnown()) {
                slotUnionIntervals[slot] = acc;
            }
        }
    }

    // Record which blocks store to each non-escaped alloca so dominated guard proofs
    // can safely match Load(slot) values that are not modified between guard and use.
    std::vector<std::vector<size_t>> succs(fn.blocks.size());
    std::unordered_map<ValueId, std::unordered_set<size_t>> slotStoreBlocks;
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        const auto& insts = fn.blocks[b]->instructions;
        for (const auto& inst : insts) {
            if (inst.opcode == Opcode::Store && escapedAllocas.count(inst.op1) == 0) {
                slotStoreBlocks[inst.op1].insert(b);
            }
        }
        if (insts.empty()) continue;
        const auto& term = insts.back();
        if (term.opcode == Opcode::Jump) {
            auto it = labelToIdx.find(term.label1);
            if (it != labelToIdx.end()) succs[b].push_back(it->second);
        } else if (term.opcode == Opcode::Branch) {
            auto it1 = labelToIdx.find(term.label1);
            auto it2 = labelToIdx.find(term.label2);
            if (it1 != labelToIdx.end()) succs[b].push_back(it1->second);
            if (it2 != labelToIdx.end() && (it1 == labelToIdx.end() || it2->second != it1->second)) {
                succs[b].push_back(it2->second);
            }
        }
    }

    // Resolve immutable slice / value identity across single-store slots and widening casts.
    auto resolveStableVal = [&](ValueId v, bool unwrapWiden) -> ValueId {
        for (int depth = 0; depth < 8; ++depth) {
            auto dIt = defs.find(v);
            if (dIt == defs.end()) break;
            const Instruction* d = dIt->second;
            if (d->opcode == Opcode::Load) {
                auto sIt = immutableSlotVal.find(d->op1);
                if (sIt != immutableSlotVal.end()) {
                    v = sIt->second;
                    continue;
                }
            } else if (unwrapWiden && d->opcode == Opcode::Cast) {
                auto stIt = valueTypes.find(d->op1);
                auto dtIt = valueTypes.find(d->result);
                if (stIt != valueTypes.end() && dtIt != valueTypes.end()) {
                    int sw = intBitWidth(stIt->second);
                    int dw = intBitWidth(dtIt->second);
                    if (sw > 0 && dw >= sw &&
                        (isUnsignedIntType(stIt->second) || d->op1 != InvalidValue)) {
                        // Unsigned widen or exact-width cast (e.g. i64 <-> u64 for GetLen).
                        if (isUnsignedIntType(stIt->second) || dw == sw) {
                            v = d->op1;
                            continue;
                        }
                    }
                }
            }
            break;
        }
        return v;
    };

    auto getGetLenTarget = [&](ValueId v) -> ValueId {
        // Unwrap widening casts and unsigned/equal-width casts around GetLen.
        for (int depth = 0; depth < 6; ++depth) {
            auto dIt = defs.find(v);
            if (dIt == defs.end()) break;
            const Instruction* d = dIt->second;
            if (d->opcode == Opcode::GetLen) {
                return resolveStableVal(d->op1, false);
            }
            if (d->opcode == Opcode::Cast) {
                auto stIt = valueTypes.find(d->op1);
                auto dtIt = valueTypes.find(d->result);
                if (stIt != valueTypes.end() && dtIt != valueTypes.end()) {
                    int sw = intBitWidth(stIt->second);
                    int dw = intBitWidth(dtIt->second);
                    if (sw > 0 && dw >= sw) {
                        v = d->op1;
                        continue;
                    }
                }
            }
            break;
        }
        return InvalidValue;
    };

    // Compute exact dominators and collect guard facts on single-predecessor branch targets.
    DominatorInfo domInfo = computeDominators(fn, labelToIdx);
    const size_t numBlocks = fn.blocks.size();
    std::vector<BlockGuardFacts> edgeFacts(numBlocks);

    // Soundness check: verify a non-escaped slot is NOT modified inside any block dominated
    // by `guardTarget` that can reach `useBlk` (including `guardTarget` and `useBlk` themselves).
    auto isSlotCleanFromGuardToUse = [&](size_t guardTarget, size_t useBlk, ValueId key) -> bool {
        auto stIt = slotStoreBlocks.find(key);
        if (stIt == slotStoreBlocks.end()) return true; // not a mutable slot (param/SSA)
        if (immutableSlotVal.count(key) > 0) return true;
        // Reverse BFS from useBlk stopped at guardTarget (only visits dominated region).
        std::vector<size_t> work{useBlk};
        std::unordered_set<size_t> seen{useBlk};
        while (!work.empty()) {
            size_t cur = work.back();
            work.pop_back();
            if (stIt->second.count(cur) > 0) return false;
            if (cur == guardTarget) continue;
            for (size_t p : domInfo.preds[cur]) {
                if (domInfo.dominates(guardTarget, p) && seen.insert(p).second) {
                    work.push_back(p);
                }
            }
        }
        return true;
    };

    struct AtomicCond {
        ValueId condVal = InvalidValue;
        bool wantTrue = false;
    };

    // De Morgan extraction for Tamarin's lowered `||` (when wantTrue=false) and `&&` (wantTrue=true).
    auto extractConjuncts = [&](size_t blkIdx, ValueId condVal, bool wantTrue,
                                std::vector<AtomicCond>& out) {
        std::unordered_set<uint64_t> visited;
        auto rec = [&](auto&& self, size_t b, ValueId cv, bool wt, int depth) -> void {
            if (depth > 32 || cv == InvalidValue) return;
            uint64_t visitKey = (static_cast<uint64_t>(b) << 32) ^ static_cast<uint64_t>(cv) ^ (wt ? 1ULL : 0ULL);
            if (!visited.insert(visitKey).second) return;

            auto dIt = defs.find(cv);
            if (dIt == defs.end()) return;
            const Instruction* d = dIt->second;
            if (isICmpOpcode(d->opcode)) {
                out.push_back(AtomicCond{cv, wt});
                return;
            }
            if (d->opcode != Opcode::Load) return;
            ValueId boolSlot = d->op1;
            const BasicBlock* blk = fn.blocks[b].get();

            // Local store in the same block before Load(boolSlot).
            if (const Instruction* st = findLastStoreTo(blk, boolSlot)) {
                self(self, b, st->op2, wt, depth + 1);
                return;
            }

            // Two-predecessor short-circuit diamond:
            //   P1: store b, c1; branch c1, (B if !wt else P2), (P2 if !wt else B)
            //   P2: store b, c2; jump B
            if (domInfo.preds[b].size() != 2) return;
            size_t pA = domInfo.preds[b][0];
            size_t pB = domInfo.preds[b][1];
            auto tryDiamond = [&](size_t pShort, size_t pRhs) -> bool {
                const BasicBlock* shortBlk = fn.blocks[pShort].get();
                const BasicBlock* rhsBlk = fn.blocks[pRhs].get();
                if (shortBlk->instructions.empty() || rhsBlk->instructions.empty()) return false;
                const auto& stTerm = shortBlk->instructions.back();
                const auto& rTerm = rhsBlk->instructions.back();
                if (stTerm.opcode != Opcode::Branch || rTerm.opcode != Opcode::Jump) return false;
                if (rTerm.label1 != blk->label) return false;
                const Instruction* shortStore = findLastStoreTo(shortBlk, boolSlot);
                const Instruction* rhsStore = findLastStoreTo(rhsBlk, boolSlot);
                if (!shortStore || !rhsStore) return false;
                if (shortStore->op2 != stTerm.op1) return false;
                // For `||` with wantTrue=false: short-circuit jumps to B on TRUE, rhs on FALSE.
                // For `&&` with wantTrue=true:  short-circuit jumps to B on FALSE, rhs on TRUE.
                bool matchOr = (!wt && stTerm.label1 == blk->label && stTerm.label2 == rhsBlk->label);
                bool matchAnd = (wt && stTerm.label2 == blk->label && stTerm.label1 == rhsBlk->label);
                if (!matchOr && !matchAnd) return false;
                self(self, pShort, shortStore->op2, wt, depth + 1);
                self(self, pRhs, rhsStore->op2, wt, depth + 1);
                return true;
            };
            if (!tryDiamond(pA, pB)) {
                tryDiamond(pB, pA);
            }
        };
        rec(rec, blkIdx, condVal, wantTrue, 0);
    };

    auto applyAtomicFact = [&](BlockGuardFacts& facts, const AtomicCond& ac) {
        auto dIt = defs.find(ac.condVal);
        if (dIt == defs.end() || !isICmpOpcode(dIt->second->opcode)) return;
        const Instruction* cmp = dIt->second;
        Opcode op = ac.wantTrue ? cmp->opcode : negateICmp(cmp->opcode);
        ValueId lhs = cmp->op1;
        ValueId rhs = cmp->op2;

        auto getConst = [&](ValueId v, int64_t& out) -> bool {
            ValueId rv = resolveStableVal(v, true);
            auto cIt = intConsts.find(rv);
            if (cIt != intConsts.end()) {
                out = cIt->second;
                return true;
            }
            return false;
        };

        auto recordSliceCmp = [&](ValueId arrKey, Opcode sop, ValueId other) -> bool {
            if (arrKey == InvalidValue) return false;
            int64_t k = 0;
            if (getConst(other, k)) {
                if (k < 0) return false;
                switch (sop) {
                    case Opcode::ICmpUGe:
                    case Opcode::ICmpSGe:
                        facts.applyMinLen(arrKey, k);
                        return true;
                    case Opcode::ICmpUGt:
                    case Opcode::ICmpSGt:
                        if (k < INT64_MAX) facts.applyMinLen(arrKey, k + 1);
                        return true;
                    case Opcode::ICmpEq:
                        facts.applyMinLen(arrKey, k);
                        return true;
                    default:
                        return false;
                }
            }
            ValueId symKey = resolveStableVal(other, true);
            if (symKey != InvalidValue && (sop == Opcode::ICmpUGe || sop == Opcode::ICmpSGe || sop == Opcode::ICmpEq)) {
                facts.minSliceLenSym[arrKey].insert(symKey);
                return true;
            }
            if (symKey != InvalidValue && (sop == Opcode::ICmpUGt || sop == Opcode::ICmpSGt)) {
                facts.minSliceLenSym[arrKey].insert(symKey);
                return true;
            }
            return false;
        };

        ValueId lhsArr = getGetLenTarget(lhs);
        if (lhsArr != InvalidValue && recordSliceCmp(lhsArr, op, rhs)) return;
        ValueId rhsArr = getGetLenTarget(rhs);
        if (rhsArr != InvalidValue && recordSliceCmp(rhsArr, swapICmp(op), lhs)) return;

        // Recognize `u64` single-store/param alias in `srcOff = op - dist`.
        auto recordScalarCmp = [&](ValueId varVal, Opcode sop, int64_t k) {
            ValueId varKey = resolveStableVal(varVal, true);
            auto dVar = defs.find(varKey);
            // If loaded from a non-immutable alloca, don't record a cross-block scalar fact.
            if (dVar != defs.end() && dVar->second->opcode == Opcode::Load) {
                return;
            }
            switch (sop) {
                case Opcode::ICmpSLt:
                    if (k > INT64_MIN) {
                        Interval iv; iv.hasUpper = true; iv.max = k - 1;
                        facts.refineInterval(varKey, iv);
                    }
                    break;
                case Opcode::ICmpSLe: {
                    Interval iv; iv.hasUpper = true; iv.max = k;
                    facts.refineInterval(varKey, iv);
                    break;
                }
                case Opcode::ICmpSGt:
                    if (k < INT64_MAX) {
                        Interval iv; iv.hasLower = true; iv.min = k + 1;
                        facts.refineInterval(varKey, iv);
                    }
                    break;
                case Opcode::ICmpSGe: {
                    Interval iv; iv.hasLower = true; iv.min = k;
                    facts.refineInterval(varKey, iv);
                    break;
                }
                case Opcode::ICmpULt:
                    if (k > 0) facts.refineInterval(varKey, Interval::bounded(0, k - 1));
                    break;
                case Opcode::ICmpULe:
                    if (k >= 0) facts.refineInterval(varKey, Interval::bounded(0, k));
                    break;
                case Opcode::ICmpUGt:
                    if (k >= 0 && k < INT64_MAX) {
                        Interval iv; iv.hasLower = true; iv.min = k + 1;
                        facts.refineInterval(varKey, iv);
                    }
                    break;
                case Opcode::ICmpUGe:
                    if (k >= 0) {
                        Interval iv; iv.hasLower = true; iv.min = k;
                        facts.refineInterval(varKey, iv);
                    }
                    break;
                case Opcode::ICmpEq:
                    facts.refineInterval(varKey, Interval::constant(k));
                    break;
                case Opcode::ICmpNe:
                    facts.excludedValues[varKey].insert(k);
                    break;
                default:
                    break;
            }
        };

        int64_t k = 0;
        if (getConst(rhs, k)) {
            recordScalarCmp(lhs, op, k);
        } else if (getConst(lhs, k)) {
            recordScalarCmp(rhs, swapICmp(op), k);
        } else {
            // Track `Sub(a, b)` equality to a fresh value too, e.g. `srcOff = op - dist`.
            auto checkSubBase = [&](ValueId val) -> ValueId {
                ValueId u = resolveStableVal(val, true);
                auto dU = defs.find(u);
                if (dU != defs.end() && dU->second->opcode == Opcode::Load &&
                    escapedAllocas.count(dU->second->op1) == 0) {
                    return dU->second->op1; // canonical non-escaped slot key
                }
                return u;
            };
            // Symbolic unsigned comparisons: a <= b / a < b / a >= b / a > b.
            auto recordSymLe = [&](ValueId lo, ValueId hi) {
                ValueId loKey = checkSubBase(lo);
                ValueId hiKey = checkSubBase(hi);
                if (loKey == InvalidValue || hiKey == InvalidValue) return;
                facts.symLe[loKey].insert(hiKey);
                // Recognize `bound <= cap - base` or `base <= cap - bound` (wrap-free iff base/bound <= cap).
                ValueId rvHi = resolveStableVal(hi, true);
                auto dHi = defs.find(rvHi);
                if (dHi != defs.end() && dHi->second->opcode == Opcode::Sub) {
                    ValueId capKey = checkSubBase(dHi->second->op1);
                    ValueId subKey = checkSubBase(dHi->second->op2);
                    if (capKey != InvalidValue && subKey != InvalidValue) {
                        facts.subLe[capKey][subKey].insert(loKey);
                        facts.subLe[capKey][loKey].insert(subKey);
                    }
                }
            };
            if (op == Opcode::ICmpULe || op == Opcode::ICmpULt) {
                recordSymLe(lhs, rhs);
            } else if (op == Opcode::ICmpUGe || op == Opcode::ICmpUGt) {
                recordSymLe(rhs, lhs);
            }
        }
    };

    for (size_t b = 0; b < numBlocks; ++b) {
        const auto& insts = fn.blocks[b]->instructions;
        if (insts.empty()) continue;
        const auto& term = insts.back();
        if (term.opcode != Opcode::Branch) continue;
        auto tIt = labelToIdx.find(term.label1);
        auto fIt = labelToIdx.find(term.label2);
        if (tIt != labelToIdx.end() && tIt->second != b &&
            domInfo.preds[tIt->second].size() == 1 && domInfo.preds[tIt->second][0] == b) {
            std::vector<AtomicCond> conjs;
            extractConjuncts(b, term.op1, true, conjs);
            for (const auto& ac : conjs) applyAtomicFact(edgeFacts[tIt->second], ac);
        }
        if (fIt != labelToIdx.end() && fIt->second != b &&
            domInfo.preds[fIt->second].size() == 1 && domInfo.preds[fIt->second][0] == b) {
            std::vector<AtomicCond> conjs;
            extractConjuncts(b, term.op1, false, conjs);
            for (const auto& ac : conjs) applyAtomicFact(edgeFacts[fIt->second], ac);
        }
    }

    // Aggregate dominating guard facts per block.
    std::vector<BlockGuardFacts> domFacts(numBlocks);
    for (size_t b = 0; b < numBlocks; ++b) {
        for (size_t d = 0; d < numBlocks; ++d) {
            if (!domInfo.dominates(d, b)) continue;
            const auto& ef = edgeFacts[d];
            if (ef.minSliceLen.empty() && ef.minSliceLenSym.empty() &&
                ef.refinedIntervals.empty() && ef.excludedValues.empty() &&
                ef.symLe.empty() && ef.subLe.empty()) {
                continue;
            }
            for (const auto& [arr, k] : ef.minSliceLen) domFacts[b].applyMinLen(arr, k);
            for (const auto& [arr, syms] : ef.minSliceLenSym) {
                domFacts[b].minSliceLenSym[arr].insert(syms.begin(), syms.end());
            }
            for (const auto& [var, iv] : ef.refinedIntervals) domFacts[b].refineInterval(var, iv);
            for (const auto& [var, ex] : ef.excludedValues) {
                domFacts[b].excludedValues[var].insert(ex.begin(), ex.end());
            }
            for (const auto& [lo, his] : ef.symLe) {
                if (!isSlotCleanFromGuardToUse(d, b, lo)) continue;
                for (ValueId hi : his) {
                    if (isSlotCleanFromGuardToUse(d, b, hi)) {
                        domFacts[b].symLe[lo].insert(hi);
                    }
                }
            }
            for (const auto& [cap, m] : ef.subLe) {
                if (!isSlotCleanFromGuardToUse(d, b, cap)) continue;
                for (const auto& [sub, bounds] : m) {
                    if (!isSlotCleanFromGuardToUse(d, b, sub)) continue;
                    for (ValueId bd : bounds) {
                        if (isSlotCleanFromGuardToUse(d, b, bd)) {
                            domFacts[b].subLe[cap][sub].insert(bd);
                        }
                    }
                }
            }
        }
    }

    // Compute a sound conservative interval for an index expression in block `bIdx`.
    auto computeIndexInterval = [&](size_t bIdx, ValueId startVal,
                                    const std::unordered_map<ValueId, ValueId>& loadCanonical) -> Interval {
        const auto& facts = domFacts[bIdx];
        auto resolveLocal = [&](ValueId v) -> ValueId {
            for (int depth = 0; depth < 8; ++depth) {
                auto lIt = loadCanonical.find(v);
                if (lIt != loadCanonical.end() && lIt->second != v) {
                    v = lIt->second;
                    continue;
                }
                break;
            }
            return v;
        };

        std::function<Interval(ValueId, int)> eval = [&](ValueId v, int depth) -> Interval {
            if (depth > 8 || v == InvalidValue) return Interval::unbounded();
            v = resolveLocal(v);
            ValueId sv = resolveStableVal(v, false);

            Interval iv = Interval::unbounded();
            auto applyTyRange = [&](ValueId tv) {
                auto tIt = valueTypes.find(tv);
                if (tIt == valueTypes.end() || !tIt->second) return;
                switch (tIt->second->kind) {
                    case sema::TypeKind::U8:  iv = iv.intersect(Interval::bounded(0, 255)); break;
                    case sema::TypeKind::U16: iv = iv.intersect(Interval::bounded(0, 65535)); break;
                    case sema::TypeKind::U32: iv = iv.intersect(Interval::bounded(0, static_cast<int64_t>(UINT32_MAX))); break;
                    default: break;
                }
            };
            applyTyRange(v);
            applyTyRange(sv);

            if (auto cIt = intConsts.find(v); cIt != intConsts.end()) {
                iv = iv.intersect(Interval::constant(cIt->second));
            }
            if (ra.hasInterval(v)) {
                iv = iv.intersect(ra.getInterval(v));
            }
            if (ra.hasInterval(sv)) {
                iv = iv.intersect(ra.getInterval(sv));
            }
            if (auto fIt = facts.refinedIntervals.find(v); fIt != facts.refinedIntervals.end()) {
                iv = iv.intersect(fIt->second);
            }
            if (auto fIt = facts.refinedIntervals.find(resolveStableVal(v, true));
                fIt != facts.refinedIntervals.end()) {
                iv = iv.intersect(fIt->second);
            }
            if (auto dSlot = defs.find(v); dSlot != defs.end() && dSlot->second->opcode == Opcode::Load) {
                if (auto uIt = slotUnionIntervals.find(dSlot->second->op1); uIt != slotUnionIntervals.end()) {
                    iv = iv.intersect(uIt->second);
                }
            }

            // Refine off excluded constants (e.g., `i != 28` on `[0, 28]` -> `[0, 27]`).
            auto applyExclusions = [&](ValueId ev) {
                auto eIt = facts.excludedValues.find(ev);
                if (eIt == facts.excludedValues.end()) return;
                while (iv.hasLower && eIt->second.count(iv.min)) {
                    if (iv.min == INT64_MAX) { iv = Interval::empty(); return; }
                    iv.min++;
                }
                while (iv.hasUpper && eIt->second.count(iv.max)) {
                    if (iv.max == INT64_MIN) { iv = Interval::empty(); return; }
                    iv.max--;
                }
            };
            applyExclusions(v);
            applyExclusions(resolveStableVal(v, true));

            auto dIt = defs.find(sv);
            if (dIt == defs.end()) return iv;
            const Instruction* d = dIt->second;

            if (d->opcode == Opcode::Cast) {
                auto stIt = valueTypes.find(d->op1);
                auto dtIt = valueTypes.find(d->result);
                if (stIt != valueTypes.end() && dtIt != valueTypes.end()) {
                    int sw = intBitWidth(stIt->second);
                    int dw = intBitWidth(dtIt->second);
                    if (sw > 0 && dw >= sw) {
                        Interval sub = eval(d->op1, depth + 1);
                        if (isUnsignedIntType(stIt->second) && sub.isNonNegative()) {
                            iv = iv.intersect(sub);
                        } else if (isSignedIntType(stIt->second) && isSignedIntType(dtIt->second)) {
                            iv = iv.intersect(sub);
                        } else if (isSignedIntType(stIt->second) && isUnsignedIntType(dtIt->second) &&
                                   sub.isNonNegative()) {
                            iv = iv.intersect(sub);
                        }
                    }
                }
            } else if (d->opcode == Opcode::And) {
                int64_t mask = -1;
                if (auto c2 = intConsts.find(resolveLocal(d->op2)); c2 != intConsts.end() && c2->second >= 0) {
                    mask = c2->second;
                } else if (auto c1 = intConsts.find(resolveLocal(d->op1)); c1 != intConsts.end() && c1->second >= 0) {
                    mask = c1->second;
                }
                if (mask >= 0) {
                    iv = iv.intersect(Interval::bounded(0, mask));
                }
            } else if (d->opcode == Opcode::Add) {
                Interval a = eval(d->op1, depth + 1);
                Interval b = eval(d->op2, depth + 1);
                if (a.isKnown() && b.isKnown()) {
                    // Only combine when addition cannot overflow signed int64 or the result type.
                    bool loOk = !((b.min > 0 && a.min > INT64_MAX - b.min) ||
                                  (b.min < 0 && a.min < INT64_MIN - b.min));
                    bool hiOk = !((b.max > 0 && a.max > INT64_MAX - b.max) ||
                                  (b.max < 0 && a.max < INT64_MIN - b.max));
                    if (loOk && hiOk) {
                        int64_t lo = a.min + b.min;
                        int64_t hi = a.max + b.max;
                        int w = intBitWidth(d->type);
                        int64_t typeMin = (w == 32 && isSignedIntType(d->type)) ? INT32_MIN : INT64_MIN;
                        int64_t typeMax = (w == 32 && isSignedIntType(d->type)) ? INT32_MAX : INT64_MAX;
                        if (w == 32 && isUnsignedIntType(d->type)) { typeMin = 0; typeMax = UINT32_MAX; }
                        if (lo >= typeMin && hi <= typeMax) {
                            iv = iv.intersect(Interval::bounded(lo, hi));
                        }
                    }
                }
            } else if (d->opcode == Opcode::Sub) {
                Interval a = eval(d->op1, depth + 1);
                Interval b = eval(d->op2, depth + 1);
                if (a.isKnown() && b.isKnown()) {
                    bool loOk = !((b.max < 0 && a.min > INT64_MAX + b.max) ||
                                  (b.max > 0 && a.min < INT64_MIN + b.max));
                    bool hiOk = !((b.min < 0 && a.max > INT64_MAX + b.min) ||
                                  (b.min > 0 && a.max < INT64_MIN + b.min));
                    if (loOk && hiOk) {
                        int64_t lo = a.min - b.max;
                        int64_t hi = a.max - b.min;
                        int w = intBitWidth(d->type);
                        int64_t typeMin = (w == 32 && isSignedIntType(d->type)) ? INT32_MIN : INT64_MIN;
                        int64_t typeMax = (w == 32 && isSignedIntType(d->type)) ? INT32_MAX : INT64_MAX;
                        if (w == 32 && isUnsignedIntType(d->type)) { typeMin = 0; typeMax = UINT32_MAX; }
                        if (lo >= typeMin && hi <= typeMax) {
                            iv = iv.intersect(Interval::bounded(lo, hi));
                        }
                    }
                }
            }
            return iv;
        };

        return eval(startVal, 0);
    };

    bool changed = false;

    for (size_t bIdx = 0; bIdx < numBlocks; ++bIdx) {
        auto& blk = fn.blocks[bIdx];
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
            // when a dominating early-return guard proves len(arr) >= K > max(idx) >= min(idx) >= 0,
            // or when an earlier BoundsCheck in this exact basic block strictly dominates this one.
            bool provenByGuard = false;
            {
                ValueId stableArr = resolveStableVal(arrVal, false);
                auto mIt = domFacts[bIdx].minSliceLen.find(stableArr);
                if (mIt != domFacts[bIdx].minSliceLen.end()) {
                    Interval idxIv = computeIndexInterval(bIdx, idxVal, loadCanonical);
                    if (idxIv.isKnown() && idxIv.min >= 0 && idxIv.max < mIt->second) {
                        provenByGuard = true;
                    }
                }

                // Symbolic wrap-free `base + k < len(arr)` proof for canonical loop induction variables.
                if (!provenByGuard) {
                    const auto& facts = domFacts[bIdx];
                    auto keyForVal = [&](ValueId v) -> ValueId {
                        ValueId u = resolveStableVal(v, true);
                        auto dU = defs.find(u);
                        if (dU != defs.end() && dU->second->opcode == Opcode::Load &&
                            escapedAllocas.count(dU->second->op1) == 0) {
                            return dU->second->op1;
                        }
                        return u;
                    };
                    auto symLeTransitive = [&](ValueId lo, ValueId hi) -> bool {
                        if (lo == hi) return true;
                        auto it1 = facts.symLe.find(lo);
                        if (it1 != facts.symLe.end() && it1->second.count(hi)) return true;
                        // Follow `lo = x - d` => `lo <= x` (when `d <= x` or checked unsigned no-wrap).
                        ValueId loExpr = lo;
                        if (auto sIt = immutableSlotVal.find(loExpr); sIt != immutableSlotVal.end()) {
                            loExpr = sIt->second;
                        }
                        auto dLo = defs.find(loExpr);
                        if (dLo != defs.end() && dLo->second->opcode == Opcode::Sub) {
                            ValueId x = keyForVal(dLo->second->op1);
                            ValueId d = keyForVal(dLo->second->op2);
                            auto xd = facts.symLe.find(d);
                            if (xd != facts.symLe.end() && xd->second.count(x)) {
                                if (x == hi) return true;
                                auto it2 = facts.symLe.find(x);
                                if (it2 != facts.symLe.end() && it2->second.count(hi)) return true;
                            }
                        }
                        return false;
                    };

                    auto hasCapCovering = [&](ValueId arrKey, ValueId baseKey, ValueId boundKey) -> bool {
                        auto checkCap = [&](ValueId capKey) -> bool {
                            auto subMapIt = facts.subLe.find(capKey);
                            if (subMapIt == facts.subLe.end()) return false;
                            for (const auto& [sub, bounds] : subMapIt->second) {
                                if (!bounds.count(boundKey) && !bounds.count(baseKey)) continue;
                                bool matchBaseBound = (symLeTransitive(baseKey, sub) && bounds.count(boundKey));
                                bool matchBoundBase = (bounds.count(baseKey) && symLeTransitive(boundKey, sub));
                                if ((matchBaseBound || matchBoundBase) && symLeTransitive(sub, capKey)) {
                                    return true;
                                }
                            }
                            return false;
                        };
                        // Recognize `if (len(arr) >= cap)` / `cap <= len(arr)` via either `minSliceLenSym`
                        // or a direct `GetLen(arr)` key.
                        auto msIt = facts.minSliceLenSym.find(arrKey);
                        if (msIt != facts.minSliceLenSym.end()) {
                            for (ValueId capKey : msIt->second) {
                                if (checkCap(keyForVal(capKey))) return true;
                            }
                        }
                        if (checkCap(keyForVal(arrKey))) return true;
                        for (const auto& [capKey, _] : facts.subLe) {
                            if (getGetLenTarget(capKey) == arrKey && checkCap(capKey)) {
                                return true;
                            }
                            if (auto sIt = immutableSlotVal.find(capKey);
                                sIt != immutableSlotVal.end() && getGetLenTarget(sIt->second) == arrKey &&
                                checkCap(capKey)) {
                                return true;
                            }
                        }
                        return false;
                    };

                    // Extract `(base, k)` where `k` is a Load of a canonical step-+1 LoopInductionVar.
                    ValueId rvIdx = resolveStableVal(idxVal, true);
                    auto dIdx = defs.find(rvIdx);
                    for (const auto& liv : ra.getInductionVars()) {
                        if (liv.initVal < 0 || liv.step != 1 || liv.boundVal == InvalidValue) continue;
                        if (liv.loopBlocks.count(blk->label) == 0) continue;
                        ValueId boundKey = keyForVal(liv.boundVal);

                        auto isLivLoad = [&](ValueId v) -> bool {
                            ValueId u = v;
                            for (int d = 0; d < 4; ++d) {
                                auto dIt = defs.find(u);
                                if (dIt == defs.end()) return false;
                                if (dIt->second->opcode == Opcode::Load && dIt->second->op1 == liv.allocaVar) {
                                    return true;
                                }
                                if (dIt->second->opcode == Opcode::Cast) {
                                    u = dIt->second->op1;
                                    continue;
                                }
                                return false;
                            }
                            return false;
                        };

                        if (isLivLoad(idxVal)) {
                            auto msIt = facts.minSliceLenSym.find(stableArr);
                            if (msIt != facts.minSliceLenSym.end()) {
                                for (ValueId capKey : msIt->second) {
                                    if (symLeTransitive(boundKey, keyForVal(capKey))) {
                                        provenByGuard = true;
                                        break;
                                    }
                                }
                            }
                        } else if (dIdx != defs.end() && dIdx->second->opcode == Opcode::Add) {
                            ValueId candBase = InvalidValue;
                            if (isLivLoad(dIdx->second->op1)) candBase = keyForVal(dIdx->second->op2);
                            else if (isLivLoad(dIdx->second->op2)) candBase = keyForVal(dIdx->second->op1);
                            if (candBase != InvalidValue && hasCapCovering(stableArr, candBase, boundKey)) {
                                provenByGuard = true;
                            }
                        }
                        if (provenByGuard) break;
                    }
                }
            }

            if (ra.isProvenWithinBounds(blk.get(), idxVal, arrVal, arrTy) ||
                provenByGuard ||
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
