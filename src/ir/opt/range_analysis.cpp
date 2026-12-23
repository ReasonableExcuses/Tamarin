// range_analysis.cpp - Symbolic interval and loop induction analysis.
#include "tamarin/ir/opt/range_analysis.h"

#include <limits>
#include <unordered_set>

namespace tamarin::ir::opt {

namespace {

bool checkedAdd(int64_t a, int64_t b, int64_t& out) noexcept {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) {
        return false;
    }
    out = static_cast<int64_t>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b));
    return true;
}

bool checkedSub(int64_t a, int64_t b, int64_t& out) noexcept {
    if ((b > 0 && a < INT64_MIN + b) || (b < 0 && a > INT64_MAX + b)) {
        return false;
    }
    out = static_cast<int64_t>(static_cast<uint64_t>(a) - static_cast<uint64_t>(b));
    return true;
}

bool checkedMul(int64_t a, int64_t b, int64_t& out) noexcept {
    if (a == 0 || b == 0) {
        out = 0;
        return true;
    }
    if (a == -1) {
        if (b == INT64_MIN) return false;
        out = -b;
        return true;
    }
    if (b == -1) {
        if (a == INT64_MIN) return false;
        out = -a;
        return true;
    }
    if (a > 0) {
        if (b > 0) {
            if (a > INT64_MAX / b) return false;
        } else {
            if (b < INT64_MIN / a) return false;
        }
    } else {
        if (b > 0) {
            if (a < INT64_MIN / b) return false;
        } else {
            if (a < INT64_MAX / b) return false;
        }
    }
    out = a * b;
    return true;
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
        case sema::TypeKind::I128:
        case sema::TypeKind::U128:  return 128;
        default: return 0;
    }
}

int64_t intMaxSignedRepresentable(const sema::Type* ty) noexcept {
    if (!ty) return 0;
    switch (ty->kind) {
        case sema::TypeKind::I8:    return 127;
        case sema::TypeKind::U8:    return 255;
        case sema::TypeKind::I16:   return 32767;
        case sema::TypeKind::U16:   return 65535;
        case sema::TypeKind::I32:   return 2147483647LL;
        case sema::TypeKind::U32:   return 4294967295LL;
        case sema::TypeKind::I64:
        case sema::TypeKind::Isize:
        case sema::TypeKind::U64:
        case sema::TypeKind::Usize:
        case sema::TypeKind::I128:
        case sema::TypeKind::U128:  return INT64_MAX;
        default: return 0;
    }
}

// Conservative may-alias check over symbolic access paths; invalid paths or mismatched
// base kinds/dynamic indices assume aliasing.
bool pathsMayAlias(const LocationPath& a, const LocationPath& b) noexcept {
    if (!a.valid || !b.valid) return true;
    if (a.baseKind != b.baseKind) return true;
    if (a.baseKind == LocationPath::BaseKind::Global) {
        if (a.globalName != b.globalName) return false;
    } else if (a.baseVal != b.baseVal) {
        return false;
    }

    size_t minLen = std::min(a.steps.size(), b.steps.size());
    for (size_t i = 0; i < minLen; ++i) {
        const auto& sa = a.steps[i];
        const auto& sb = b.steps[i];
        if (sa.kind == LocationStep::Kind::Deref && sb.kind == LocationStep::Kind::Deref) {
            continue;
        }
        if (sa.kind == LocationStep::Kind::Field && sb.kind == LocationStep::Kind::Field) {
            if (sa.imm != sb.imm) return false;
            continue;
        }
        if (sa.kind == LocationStep::Kind::ArrayElemConst && sb.kind == LocationStep::Kind::ArrayElemConst) {
            if (sa.imm != sb.imm) return false;
            continue;
        }
        if ((sa.kind == LocationStep::Kind::ArrayElemConst || sa.kind == LocationStep::Kind::ArrayElemDyn) &&
            (sb.kind == LocationStep::Kind::ArrayElemConst || sb.kind == LocationStep::Kind::ArrayElemDyn)) {
            if (sa.kind == LocationStep::Kind::ArrayElemDyn && sb.kind == LocationStep::Kind::ArrayElemDyn &&
                sa.dynIdx == sb.dynIdx) {
                continue;
            }
            return true;
        }
        return true;
    }
    return true;
}

bool isPointerOrAggregateCast(const sema::Type* src, const sema::Type* dst) noexcept {
    if (!src && !dst) return true;
    auto isPtrLike = [](const sema::Type* t) {
        return t && (t->isReference() || t->isArrayView() || t->isArray() || t->isHandle());
    };
    return isPtrLike(src) && isPtrLike(dst);
}

} // namespace

// Overflow-guarded interval arithmetic: overflowing endpoints widen to unbounded (+/-inf)
// instead of wrapping. Analysis runs once over canonical loops without iterative widening/narrowing.
Interval Interval::add(const Interval& other) const noexcept {
    if (isEmpty() || other.isEmpty()) {
        return Interval::empty();
    }
    Interval res;
    int64_t val = 0;
    if (hasLower && other.hasLower && checkedAdd(min, other.min, val)) {
        res.min = val;
        res.hasLower = true;
    }
    if (hasUpper && other.hasUpper && checkedAdd(max, other.max, val)) {
        res.max = val;
        res.hasUpper = true;
    }
    return res;
}

Interval Interval::sub(const Interval& other) const noexcept {
    if (isEmpty() || other.isEmpty()) {
        return Interval::empty();
    }
    Interval res;
    int64_t val = 0;
    if (hasLower && other.hasUpper && checkedSub(min, other.max, val)) {
        res.min = val;
        res.hasLower = true;
    }
    if (hasUpper && other.hasLower && checkedSub(max, other.min, val)) {
        res.max = val;
        res.hasUpper = true;
    }
    return res;
}

Interval Interval::mul(const Interval& other) const noexcept {
    if (isEmpty() || other.isEmpty()) {
        return Interval::empty();
    }
    if (!isKnown() || !other.isKnown()) {
        Interval res;
        int64_t lo = 0;
        if (hasLower && min >= 0 && other.hasLower && other.min >= 0 &&
            checkedMul(min, other.min, lo)) {
            res.min = lo;
            res.hasLower = true;
        }
        return res;
    }
    int64_t p1 = 0, p2 = 0, p3 = 0, p4 = 0;
    if (!checkedMul(min, other.min, p1) ||
        !checkedMul(min, other.max, p2) ||
        !checkedMul(max, other.min, p3) ||
        !checkedMul(max, other.max, p4)) {
        return Interval::unbounded();
    }
    return Interval(std::min({p1, p2, p3, p4}), std::max({p1, p2, p3, p4}));
}

Interval Interval::intersect(const Interval& other) const noexcept {
    if (isEmpty() || other.isEmpty()) {
        return Interval::empty();
    }
    Interval res;
    if (hasLower && other.hasLower) {
        res.min = std::max(min, other.min);
        res.hasLower = true;
    } else if (hasLower) {
        res.min = min;
        res.hasLower = true;
    } else if (other.hasLower) {
        res.min = other.min;
        res.hasLower = true;
    }

    if (hasUpper && other.hasUpper) {
        res.max = std::min(max, other.max);
        res.hasUpper = true;
    } else if (hasUpper) {
        res.max = max;
        res.hasUpper = true;
    } else if (other.hasUpper) {
        res.max = other.max;
        res.hasUpper = true;
    }
    if (res.hasLower && res.hasUpper && res.min > res.max) {
        return Interval::empty();
    }
    return res;
}

Interval Interval::unionWith(const Interval& other) const noexcept {
    if (isEmpty()) return other;
    if (other.isEmpty()) return *this;
    Interval res;
    if (hasLower && other.hasLower) {
        res.min = std::min(min, other.min);
        res.hasLower = true;
    }
    if (hasUpper && other.hasUpper) {
        res.max = std::max(max, other.max);
        res.hasUpper = true;
    }
    return res;
}

void RangeAnalysis::analyze(IRFunction& fn) {
    valueIntervals_.clear();
    constantValues_.clear();
    valueTypes_.clear();
    allocaTypes_.clear();
    locationPaths_.clear();
    loadPtrMap_.clear();
    castOrigins_.clear();
    castDetails_.clear();
    makeViewInfo_.clear();
    knownArraySizes_.clear();
    singleStoreAllocas_.clear();
    defBlockMap_.clear();
    escapedAllocas_.clear();
    inductionVars_.clear();
    blockInductionVars_.clear();

    collectConstantsAndAllocas(fn);
    identifyCanonicalLoops(fn);
    propagateBlockIntervals(fn);
}

Interval RangeAnalysis::getInterval(ValueId val) const {
    val = unwrapCast(val);
    auto it = valueIntervals_.find(val);
    if (it != valueIntervals_.end()) {
        return it->second;
    }
    return Interval::unbounded();
}

bool RangeAnalysis::hasInterval(ValueId val) const {
    val = unwrapCast(val);
    return valueIntervals_.find(val) != valueIntervals_.end();
}

ValueId RangeAnalysis::unwrapCast(ValueId v) const {
    return unwrapWideningCast(v, false);
}

// allowSignedToUnsigned is enabled only for >= 32-bit unsigned comparisons so negative signed
// values cannot be collapsed into non-negative unsigned bounds.
ValueId RangeAnalysis::unwrapWideningCast(ValueId v, bool allowSignedToUnsigned) const {
    std::unordered_set<ValueId> visited;
    while (true) {
        if (!visited.insert(v).second) break;
        auto it = castDetails_.find(v);
        if (it == castDetails_.end()) break;
        const auto& info = it->second;
        const auto* srcTy = info.srcType;
        const auto* dstTy = info.dstType;
        if (!srcTy || !dstTy || !srcTy->isInteger() || !dstTy->isInteger()) {
            break;
        }
        int srcW = intBitWidth(srcTy);
        int dstW = intBitWidth(dstTy);
        if (srcW == 0 || dstW < srcW) {
            break;
        }
        if (srcTy->isSigned() != dstTy->isSigned()) {
            if (!(allowSignedToUnsigned && srcTy->isSigned() && dstTy->isUnsigned() && dstW >= 32)) {
                break;
            }
        }
        v = info.src;
    }
    return v;
}

ValueId RangeAnalysis::getRootArray(ValueId val) const {
    val = unwrapCast(val);
    auto mvIt = makeViewInfo_.find(val);
    if (mvIt != makeViewInfo_.end()) {
        val = mvIt->second.ptr;
    }
    auto pIt = locationPaths_.find(val);
    if (pIt != locationPaths_.end() && pIt->second.valid && pIt->second.steps.empty() &&
        pIt->second.baseVal != InvalidValue) {
        return pIt->second.baseVal;
    }
    return val;
}

int64_t RangeAnalysis::getKnownArraySize(ValueId arrVal, const sema::Type* arrTy) const {
    if (arrTy && arrTy->isReference()) arrTy = arrTy->elementType;
    if (arrTy && arrTy->arraySize >= 0) {
        return arrTy->arraySize;
    }

    auto checkVal = [&](ValueId v) -> int64_t {
        auto kIt = knownArraySizes_.find(v);
        if (kIt != knownArraySizes_.end() && kIt->second >= 0) {
            return kIt->second;
        }
        auto mvIt = makeViewInfo_.find(v);
        if (mvIt != makeViewInfo_.end()) {
            ValueId lenId = unwrapWideningCast(mvIt->second.len, true);
            auto cIt = constantValues_.find(lenId);
            if (cIt != constantValues_.end() && cIt->second >= 0) {
                return cIt->second;
            }
        }
        return -1;
    };

    if (int64_t direct = checkVal(arrVal); direct >= 0) {
        return direct;
    }
    auto ldIt = loadPtrMap_.find(arrVal);
    if (ldIt != loadPtrMap_.end()) {
        auto ssIt = singleStoreAllocas_.find(ldIt->second);
        if (ssIt != singleStoreAllocas_.end()) {
            if (int64_t storedSize = checkVal(ssIt->second); storedSize >= 0) {
                return storedSize;
            }
        }
    }
    return -1;
}

bool RangeAnalysis::sameArrayIdentity(ValueId arrA,
                                      ValueId arrB,
                                      const std::unordered_set<std::string>& loopBlocks) const {
    if (arrA == InvalidValue || arrB == InvalidValue) return false;
    if (arrA == arrB) return true;

    ValueId baseA = arrA;
    ValueId lenA = InvalidValue;
    if (auto it = makeViewInfo_.find(arrA); it != makeViewInfo_.end()) {
        baseA = it->second.ptr;
        lenA = it->second.len;
    }

    ValueId baseB = arrB;
    ValueId lenB = InvalidValue;
    if (auto it = makeViewInfo_.find(arrB); it != makeViewInfo_.end()) {
        baseB = it->second.ptr;
        lenB = it->second.len;
    }

    auto pItA = locationPaths_.find(baseA);
    auto pItB = locationPaths_.find(baseB);
    if (pItA == locationPaths_.end() || pItB == locationPaths_.end()) {
        return false;
    }
    const LocationPath& pathA = pItA->second;
    const LocationPath& pathB = pItB->second;
    if (!pathA.sameAs(pathB)) {
        return false;
    }

    // Dynamic array subscripts in paths are invariant only if defined outside loopBlocks.
    for (const auto& step : pathA.steps) {
        if (step.kind == LocationStep::Kind::ArrayElemDyn) {
            auto defIt = defBlockMap_.find(step.dynIdx);
            if (defIt == defBlockMap_.end() || loopBlocks.count(defIt->second) != 0) {
                return false;
            }
        }
    }

    // If one or both are MakeViews, verify their lengths provably match too.
    if (lenA != InvalidValue || lenB != InvalidValue) {
        if (lenA != InvalidValue && lenB != InvalidValue) {
            ValueId uLenA = unwrapWideningCast(lenA, true);
            ValueId uLenB = unwrapWideningCast(lenB, true);
            if (uLenA == uLenB) return true;
            auto cA = constantValues_.find(uLenA);
            auto cB = constantValues_.find(uLenB);
            if (cA != constantValues_.end() && cB != constantValues_.end() && cA->second == cB->second) {
                return true;
            }
            return false;
        }
        ValueId onlyLen = (lenA != InvalidValue) ? lenA : lenB;
        int64_t otherKnown = getKnownArraySize((lenA != InvalidValue) ? arrB : arrA, nullptr);
        auto cOnly = constantValues_.find(unwrapWideningCast(onlyLen, true));
        if (otherKnown >= 0 && cOnly != constantValues_.end() && cOnly->second == otherKnown) {
            return true;
        }
        return false;
    }

    return true;
}

void RangeAnalysis::collectConstantsAndAllocas(IRFunction& fn) {
    const std::string entryLabel = fn.blocks.empty() ? std::string{} : fn.blocks[0]->label;

    for (const auto& param : fn.params) {
        valueTypes_[param.valueId] = param.type;
        LocationPath path;
        path.baseKind = LocationPath::BaseKind::Param;
        path.baseVal = param.valueId;
        path.valid = true;
        locationPaths_[param.valueId] = std::move(path);
        if (param.type && param.type->arraySize >= 0) {
            knownArraySizes_[param.valueId] = param.type->arraySize;
        }
    }

    std::unordered_map<ValueId, std::pair<ValueId, std::string>> storeCandidate;
    std::unordered_map<ValueId, int> storeCounts;

    for (const auto& blk : fn.blocks) {
        for (const auto& inst : blk->instructions) {
            if (inst.result != InvalidValue) {
                defBlockMap_[inst.result] = blk->label;
                if (inst.type != nullptr) {
                    valueTypes_[inst.result] = inst.type;
                    if (inst.type->isArray() && inst.type->arraySize >= 0) {
                        knownArraySizes_[inst.result] = inst.type->arraySize;
                    }
                }
            }

            if (inst.opcode == Opcode::IConst && inst.result != InvalidValue) {
                constantValues_[inst.result] = inst.intImm;
                valueIntervals_[inst.result] = Interval::constant(inst.intImm);
            } else if ((inst.opcode == Opcode::Alloca || inst.opcode == Opcode::ArrayAlloc ||
                        inst.opcode == Opcode::SoAArrayAlloc) &&
                       inst.result != InvalidValue) {
                allocaTypes_[inst.result] = inst.type;
                LocationPath path;
                path.baseKind = LocationPath::BaseKind::Alloca;
                path.baseVal = inst.result;
                path.valid = true;
                locationPaths_[inst.result] = std::move(path);
                if (inst.opcode == Opcode::ArrayAlloc) {
                    if (inst.intImm >= 0) {
                        knownArraySizes_[inst.result] = inst.intImm;
                    } else if (inst.type && inst.type->arraySize >= 0) {
                        knownArraySizes_[inst.result] = inst.type->arraySize;
                    }
                }
            } else if (inst.opcode == Opcode::GlobalPtr && inst.result != InvalidValue) {
                LocationPath path;
                path.baseKind = LocationPath::BaseKind::Global;
                path.globalName = inst.strImm;
                path.valid = true;
                locationPaths_[inst.result] = std::move(path);
            } else if (inst.opcode == Opcode::Cast && inst.result != InvalidValue) {
                const sema::Type* srcTy = nullptr;
                if (auto it = valueTypes_.find(inst.op1); it != valueTypes_.end()) {
                    srcTy = it->second;
                }
                CastInfo info{inst.op1, srcTy, inst.type};
                castDetails_[inst.result] = info;
                if (unwrapCast(inst.result) != inst.result) {
                    castOrigins_[inst.result] = inst.op1;
                }
                // Propagate non-negative integer constants across widening casts (e.g. `0u64`/`1u64`
                // emitted as `Cast(IConst(0/1), u64)` in canonical `u64` loops).
                if (auto cIt = constantValues_.find(inst.op1); cIt != constantValues_.end() && cIt->second >= 0) {
                    int sw = intBitWidth(srcTy);
                    int dw = intBitWidth(inst.type);
                    if (sw > 0 && dw >= sw) {
                        constantValues_[inst.result] = cIt->second;
                        valueIntervals_[inst.result] = Interval::constant(cIt->second);
                    }
                }
                if (isPointerOrAggregateCast(srcTy, inst.type)) {
                    if (auto pIt = locationPaths_.find(inst.op1); pIt != locationPaths_.end()) {
                        locationPaths_[inst.result] = pIt->second;
                    }
                    if (auto mIt = makeViewInfo_.find(inst.op1); mIt != makeViewInfo_.end()) {
                        makeViewInfo_[inst.result] = mIt->second;
                    }
                    if (auto kIt = knownArraySizes_.find(inst.op1); kIt != knownArraySizes_.end()) {
                        knownArraySizes_[inst.result] = kIt->second;
                    }
                }
            } else if (inst.opcode == Opcode::MakeView && inst.result != InvalidValue) {
                makeViewInfo_[inst.result] = MakeViewInfo{inst.op1, inst.op2};
                ValueId uLen = unwrapWideningCast(inst.op2, true);
                if (auto cIt = constantValues_.find(uLen); cIt != constantValues_.end() && cIt->second >= 0) {
                    knownArraySizes_[inst.result] = cIt->second;
                }
            } else if (inst.opcode == Opcode::Load && inst.result != InvalidValue) {
                loadPtrMap_[inst.result] = inst.op1;
                if (auto pIt = locationPaths_.find(inst.op1); pIt != locationPaths_.end() && pIt->second.valid) {
                    LocationPath path = pIt->second;
                    path.steps.push_back(LocationStep{LocationStep::Kind::Deref, 0, InvalidValue});
                    locationPaths_[inst.result] = std::move(path);
                }
            } else if (inst.opcode == Opcode::GetFieldPtr && inst.result != InvalidValue) {
                if (auto pIt = locationPaths_.find(inst.op1); pIt != locationPaths_.end() && pIt->second.valid) {
                    LocationPath path = pIt->second;
                    path.steps.push_back(LocationStep{LocationStep::Kind::Field, inst.intImm, InvalidValue});
                    locationPaths_[inst.result] = std::move(path);
                }
            } else if (inst.opcode == Opcode::GetArrayElemPtr && inst.result != InvalidValue) {
                if (auto pIt = locationPaths_.find(inst.op1); pIt != locationPaths_.end() && pIt->second.valid) {
                    LocationPath path = pIt->second;
                    ValueId uIdx = unwrapCast(inst.op2);
                    if (auto cIt = constantValues_.find(uIdx); cIt != constantValues_.end()) {
                        path.steps.push_back(LocationStep{LocationStep::Kind::ArrayElemConst, cIt->second, InvalidValue});
                    } else {
                        path.steps.push_back(LocationStep{LocationStep::Kind::ArrayElemDyn, 0, uIdx});
                    }
                    locationPaths_[inst.result] = std::move(path);
                }
            } else if (inst.opcode == Opcode::SoAGetFieldPtr && inst.result != InvalidValue) {
                if (auto pIt = locationPaths_.find(inst.op1); pIt != locationPaths_.end() && pIt->second.valid) {
                    LocationPath path = pIt->second;
                    path.steps.push_back(LocationStep{LocationStep::Kind::Field, inst.intImm, InvalidValue});
                    ValueId uIdx = unwrapCast(inst.op2);
                    if (auto cIt = constantValues_.find(uIdx); cIt != constantValues_.end()) {
                        path.steps.push_back(LocationStep{LocationStep::Kind::ArrayElemConst, cIt->second, InvalidValue});
                    } else {
                        path.steps.push_back(LocationStep{LocationStep::Kind::ArrayElemDyn, 0, uIdx});
                    }
                    locationPaths_[inst.result] = std::move(path);
                }
            } else if (inst.opcode == Opcode::Store && inst.op1 != InvalidValue) {
                storeCounts[inst.op1]++;
                storeCandidate[inst.op1] = {inst.op2, blk->label};
            }
        }
    }

    // Track allocas that escape anywhere (used outside direct Load.op1 or Store.op1).
    for (const auto& blk : fn.blocks) {
        for (const auto& inst : blk->instructions) {
            auto markIfAlloca = [&](ValueId v) {
                if (v != InvalidValue && allocaTypes_.count(v)) {
                    escapedAllocas_.insert(v);
                }
            };
            switch (inst.opcode) {
                case Opcode::Load:
                    // Only safe use is op1 = ptr
                    markIfAlloca(inst.op2);
                    markIfAlloca(inst.op3);
                    break;
                case Opcode::Store:
                    // op1 is the destination slot; passing the alloca address in op2/op3 escapes it.
                    markIfAlloca(inst.op2);
                    markIfAlloca(inst.op3);
                    break;
                case Opcode::StringConst:
                    // op1 is byte length, not a ValueId
                    break;
                default:
                    markIfAlloca(inst.op1);
                    markIfAlloca(inst.op2);
                    markIfAlloca(inst.op3);
                    for (ValueId arg : inst.callArgs) {
                        markIfAlloca(arg);
                    }
                    break;
            }
        }
    }

    for (const auto& [ptr, count] : storeCounts) {
        if (count == 1 && allocaTypes_.count(ptr) && !escapedAllocas_.count(ptr)) {
            auto cIt = storeCandidate.find(ptr);
            if (cIt != storeCandidate.end() && cIt->second.second == entryLabel) {
                singleStoreAllocas_[ptr] = cIt->second.first;
            }
        }
    }
}

void RangeAnalysis::identifyCanonicalLoops(IRFunction& fn) {
    std::unordered_map<ValueId, ValueId> getLenArrayMap;
    std::unordered_map<std::string, const BasicBlock*> blockMap;
    std::unordered_map<std::string, std::vector<const BasicBlock*>> predecessors;

    for (const auto& blk : fn.blocks) {
        blockMap[blk->label] = blk.get();
        for (const auto& inst : blk->instructions) {
            if (inst.opcode == Opcode::GetLen && inst.result != InvalidValue) {
                getLenArrayMap[inst.result] = inst.op1;
            }
        }
    }

    for (const auto& blk : fn.blocks) {
        if (blk->instructions.empty()) continue;
        const auto& term = blk->instructions.back();
        if (term.opcode == Opcode::Jump) {
            predecessors[term.label1].push_back(blk.get());
        } else if (term.opcode == Opcode::Branch) {
            predecessors[term.label1].push_back(blk.get());
            predecessors[term.label2].push_back(blk.get());
        } else if (term.opcode == Opcode::Switch) {
            predecessors[term.label1].push_back(blk.get());
            for (const auto& sc : term.switchCases) {
                predecessors[sc.second].push_back(blk.get());
            }
        }
    }

    const BasicBlock* entryBlock = fn.blocks.empty() ? nullptr : fn.blocks[0].get();

    for (const auto& blk : fn.blocks) {
        if (blk->instructions.empty()) continue;

        const auto& term = blk->instructions.back();
        if (term.opcode != Opcode::Branch) continue;

        ValueId condVal = unwrapCast(term.op1);
        std::string bodyLabel = term.label1;
        std::string exitLabel = term.label2;
        if (bodyLabel == blk->label || bodyLabel == exitLabel) continue;

        const Instruction* cmpInst = nullptr;
        for (const auto& inst : blk->instructions) {
            if (inst.result == condVal) {
                cmpInst = &inst;
                break;
            }
        }
        if (!cmpInst) continue;
        if (cmpInst->opcode != Opcode::ICmpSLt && cmpInst->opcode != Opcode::ICmpULt &&
            cmpInst->opcode != Opcode::ICmpSLe && cmpInst->opcode != Opcode::ICmpULe) {
            continue;
        }

        ValueId lhs = unwrapWideningCast(cmpInst->op1, true);
        ValueId rhs = unwrapCast(cmpInst->op2);

        // Determine if cmpInst->op1 crossed signed->unsigned conversion.
        bool cmpCrossedS2U = (lhs != unwrapCast(cmpInst->op1));
        if (cmpCrossedS2U &&
            cmpInst->opcode != Opcode::ICmpULt && cmpInst->opcode != Opcode::ICmpULe) {
            continue;
        }

        // Trace lhs: must be a Load from a non-escaping integer alloca in condBlock.
        ValueId inductionAlloca = InvalidValue;
        for (const auto& inst : blk->instructions) {
            if (inst.opcode == Opcode::Load && inst.result == lhs) {
                inductionAlloca = inst.op1;
                break;
            }
        }
        if (inductionAlloca == InvalidValue || escapedAllocas_.count(inductionAlloca)) {
            continue;
        }

        auto allocaTyIt = allocaTypes_.find(inductionAlloca);
        if (allocaTyIt == allocaTypes_.end() || !allocaTyIt->second || !allocaTyIt->second->isInteger()) {
            continue;
        }
        const sema::Type* allocaTy = allocaTyIt->second;
        int allocaBits = intBitWidth(allocaTy);
        int64_t allocaMax = intMaxSignedRepresentable(allocaTy);
        if (allocaBits == 0 || allocaMax <= 0) continue;

        // Disallow any store to inductionAlloca inside condBlock itself.
        bool storeInCond = false;
        for (const auto& inst : blk->instructions) {
            if (inst.opcode == Opcode::Store && inst.op1 == inductionAlloca) {
                storeInCond = true;
                break;
            }
        }
        if (storeInCond) continue;

        // Determine upper bound from rhs.
        ValueId boundedArr = InvalidValue;
        int64_t constBound = -1;
        bool hasDynamicBound = false;

        auto glIt = getLenArrayMap.find(rhs);
        if (glIt != getLenArrayMap.end()) {
            if (cmpInst->opcode == Opcode::ICmpSLt || cmpInst->opcode == Opcode::ICmpULt) {
                boundedArr = glIt->second;
            }
        } else {
            auto cIt = constantValues_.find(rhs);
            if (cIt != constantValues_.end()) {
                int64_t c = cIt->second;
                if (cmpInst->opcode == Opcode::ICmpSLe || cmpInst->opcode == Opcode::ICmpULe) {
                    if (!checkedAdd(c, 1, constBound)) {
                        continue;
                    }
                } else {
                    constBound = c;
                }
                if (constBound <= 0 || constBound > allocaMax) {
                    continue;
                }
            } else if (rhs != InvalidValue &&
                       (cmpInst->opcode == Opcode::ICmpULt || cmpInst->opcode == Opcode::ICmpSLt)) {
                auto rhsTyIt = valueTypes_.find(rhs);
                if (rhsTyIt != valueTypes_.end() && rhsTyIt->second &&
                    rhsTyIt->second->isInteger() && allocaBits >= 32 &&
                    intBitWidth(rhsTyIt->second) <= allocaBits) {
                    hasDynamicBound = true;
                }
            }
        }

        if (boundedArr == InvalidValue && constBound <= 0 && !hasDynamicBound) {
            continue;
        }

        // Overflow guard: disallow narrow induction types from wrapping past large or dynamic lengths.
        if (boundedArr != InvalidValue) {
            int64_t knownArrSize = getKnownArraySize(boundedArr, nullptr);
            if (knownArrSize >= 0) {
                if (knownArrSize > allocaMax) {
                    continue;
                }
            } else {
                if (allocaBits < 32) {
                    continue;
                }
            }
        }

        // Collect all blocks belonging to the loop body FIRST (before entry init scan).
        std::unordered_set<std::string> loopBlocks;
        std::vector<std::string> worklist;
        worklist.push_back(bodyLabel);
        loopBlocks.insert(bodyLabel);

        while (!worklist.empty()) {
            std::string curr = worklist.back();
            worklist.pop_back();

            auto bIt = blockMap.find(curr);
            if (bIt == blockMap.end()) continue;
            const auto* currBlk = bIt->second;
            if (currBlk->instructions.empty()) continue;

            const auto& t = currBlk->instructions.back();
            auto addSucc = [&](const std::string& succ) {
                if (succ.empty() || succ == exitLabel || succ == blk->label) return;
                if (loopBlocks.insert(succ).second) {
                    worklist.push_back(succ);
                }
            };

            if (t.opcode == Opcode::Jump) {
                addSucc(t.label1);
            } else if (t.opcode == Opcode::Branch) {
                addSucc(t.label1);
                addSucc(t.label2);
            } else if (t.opcode == Opcode::Switch) {
                addSucc(t.label1);
                for (const auto& sc : t.switchCases) {
                    addSucc(sc.second);
                }
            }
        }

        // Require all non-backedge entry paths into condBlock to agree on the exact same
        // constant initial store to inductionAlloca, stopping each path at its first store.
        auto predIt = predecessors.find(blk->label);
        if (predIt == predecessors.end()) continue;

        std::vector<const BasicBlock*> entryQueue;
        for (const BasicBlock* pred : predIt->second) {
            if (pred != blk.get() && loopBlocks.count(pred->label) == 0) {
                entryQueue.push_back(pred);
            }
        }
        if (entryQueue.empty()) continue;

        std::optional<int64_t> agreedInitVal;
        bool initValid = true;
        std::unordered_set<const BasicBlock*> visitedPre;

        while (!entryQueue.empty() && initValid) {
            const BasicBlock* cur = entryQueue.back();
            entryQueue.pop_back();
            if (!visitedPre.insert(cur).second) continue;

            bool foundStore = false;
            for (auto rIt = cur->instructions.rbegin(); rIt != cur->instructions.rend(); ++rIt) {
                if (rIt->opcode == Opcode::Store && rIt->op1 == inductionAlloca) {
                    foundStore = true;
                    ValueId val = unwrapCast(rIt->op2);
                    auto cIt = constantValues_.find(val);
                    if (cIt == constantValues_.end()) {
                        initValid = false;
                        break;
                    }
                    int64_t c = cIt->second;
                    if (c < 0 || c > allocaMax) {
                        initValid = false;
                        break;
                    }
                    if (!agreedInitVal.has_value()) {
                        agreedInitVal = c;
                    } else if (*agreedInitVal != c) {
                        initValid = false;
                        break;
                    }
                    break; // Stop scanning backwards along this block once store is found
                }
            }

            if (!foundStore && initValid) {
                if (cur == entryBlock) {
                    initValid = false; // Uninitialized induction variable along an entry path
                    break;
                }
                auto pIt = predecessors.find(cur->label);
                if (pIt == predecessors.end() || pIt->second.empty()) {
                    initValid = false;
                    break;
                }
                for (const BasicBlock* pp : pIt->second) {
                    if (pp != blk.get() && loopBlocks.count(pp->label) == 0 && !visitedPre.count(pp)) {
                        entryQueue.push_back(pp);
                    }
                }
            }
        }

        if (!initValid || !agreedInitVal.has_value()) {
            continue;
        }
        int64_t initVal = *agreedInitVal;

        if (constBound > 0 && initVal >= constBound) {
            continue;
        }

        // Verify that inductionAlloca is modified only once in the loop (step +1 in a latch
        // block jumping directly to condBlock with no reads after the store).
        int storeCount = 0;
        bool validIncrement = false;
        std::string incBlockLabel;
        size_t incStoreIdx = std::numeric_limits<size_t>::max();

        // Check whether boundedArr itself could be reassigned/invalidated in the loop.
        bool arrayModified = false;
        LocationPath boundedArrStoragePath;
        bool checkBoundedArrStorage = false;
        if (boundedArr != InvalidValue && getKnownArraySize(boundedArr, nullptr) < 0) {
            // Dynamic view: check the pointer/storage from which the view struct was loaded.
            auto ldIt = loadPtrMap_.find(boundedArr);
            if (ldIt != loadPtrMap_.end()) {
                auto pIt = locationPaths_.find(ldIt->second);
                if (pIt != locationPaths_.end() && pIt->second.valid) {
                    boundedArrStoragePath = pIt->second;
                    checkBoundedArrStorage = true;
                } else {
                    arrayModified = true;
                }
            } else {
                // Unknown dynamic view source; be conservative if not a known-immutable param.
                auto pIt = locationPaths_.find(boundedArr);
                if (pIt == locationPaths_.end() || !pIt->second.valid ||
                    pIt->second.baseKind != LocationPath::BaseKind::Param ||
                    !pIt->second.steps.empty()) {
                    arrayModified = true;
                }
            }
        }

        for (const auto& lbl : loopBlocks) {
            auto bIt = blockMap.find(lbl);
            if (bIt == blockMap.end()) continue;
            const auto* lBlk = bIt->second;

            for (size_t instIdx = 0; instIdx < lBlk->instructions.size(); ++instIdx) {
                const auto& inst = lBlk->instructions[instIdx];

                if (checkBoundedArrStorage) {
                    if (inst.opcode == Opcode::Store) {
                        auto tIt = locationPaths_.find(inst.op1);
                        if (tIt == locationPaths_.end() ||
                            pathsMayAlias(tIt->second, boundedArrStoragePath)) {
                            arrayModified = true;
                        }
                    } else if (inst.opcode == Opcode::Call || inst.opcode == Opcode::CallVirtual) {
                        if (boundedArrStoragePath.baseKind == LocationPath::BaseKind::Global ||
                            escapedAllocas_.count(boundedArrStoragePath.baseVal)) {
                            arrayModified = true;
                        } else if (boundedArrStoragePath.baseKind == LocationPath::BaseKind::Alloca ||
                                   boundedArrStoragePath.baseKind == LocationPath::BaseKind::Param) {
                            for (ValueId arg : inst.callArgs) {
                                auto aIt = locationPaths_.find(arg);
                                if (aIt != locationPaths_.end() &&
                                    pathsMayAlias(aIt->second, boundedArrStoragePath)) {
                                    arrayModified = true;
                                }
                            }
                        }
                    }
                }

                if (inst.opcode == Opcode::Store && inst.op1 == inductionAlloca) {
                    storeCount++;
                    incBlockLabel = lBlk->label;
                    incStoreIdx = instIdx;
                    ValueId rhsVal = unwrapCast(inst.op2);
                    for (size_t pIdx = 0; pIdx < instIdx; ++pIdx) {
                        const auto& prevInst = lBlk->instructions[pIdx];
                        if (prevInst.result == rhsVal && prevInst.opcode == Opcode::Add) {
                            ValueId addOp1 = unwrapCast(prevInst.op1);
                            ValueId addOp2 = unwrapCast(prevInst.op2);
                            auto c1 = constantValues_.find(addOp1);
                            auto c2 = constantValues_.find(addOp2);
                            bool hasOne = (c1 != constantValues_.end() && c1->second == 1) ||
                                          (c2 != constantValues_.end() && c2->second == 1);
                            if (!hasOne) continue;
                            ValueId loadCandidate = (c1 != constantValues_.end() && c1->second == 1)
                                                        ? addOp2
                                                        : addOp1;
                            for (size_t lIdx = 0; lIdx < pIdx; ++lIdx) {
                                const auto& loadInst = lBlk->instructions[lIdx];
                                if (loadInst.result == loadCandidate &&
                                    loadInst.opcode == Opcode::Load &&
                                    loadInst.op1 == inductionAlloca) {
                                    validIncrement = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }

        // Verify latch property: incBlock must unconditionally jump ONLY back to condBlock,
        // and inductionAlloca cannot be loaded/used after incStoreIdx inside incBlock.
        if (validIncrement && storeCount == 1) {
            auto incIt = blockMap.find(incBlockLabel);
            if (incIt == blockMap.end() || incIt->second->instructions.empty()) {
                validIncrement = false;
            } else {
                const auto* incBlk = incIt->second;
                const auto& incTerm = incBlk->instructions.back();
                if (incTerm.opcode != Opcode::Jump || incTerm.label1 != blk->label) {
                    validIncrement = false;
                } else {
                    for (size_t k = incStoreIdx + 1; k < incBlk->instructions.size(); ++k) {
                        const auto& postInst = incBlk->instructions[k];
                        if (postInst.opcode == Opcode::Load && postInst.op1 == inductionAlloca) {
                            validIncrement = false;
                            break;
                        }
                    }
                }
            }
        }

        if (arrayModified) {
            boundedArr = InvalidValue;
        }
        if (boundedArr == InvalidValue && constBound <= 0 && !hasDynamicBound) {
            continue;
        }
        if (storeCount != 1 || !validIncrement) {
            continue;
        }

        LoopInductionVar liv;
        liv.allocaVar = inductionAlloca;
        liv.initVal = initVal;
        liv.step = 1;
        liv.boundVal = rhs;
        liv.constBound = constBound;
        liv.boundedArray = boundedArr;
        liv.condBlock = blk->label;
        liv.bodyBlock = bodyLabel;
        liv.incBlock = incBlockLabel;
        liv.incStoreIdx = incStoreIdx;
        liv.loopBlocks = std::move(loopBlocks);

        inductionVars_.push_back(liv);
        for (const auto& lbl : liv.loopBlocks) {
            blockInductionVars_[lbl].push_back(liv);
        }
    }
}

void RangeAnalysis::propagateBlockIntervals(IRFunction& fn) {
    for (const auto& blk : fn.blocks) {
        auto it = blockInductionVars_.find(blk->label);
        if (it == blockInductionVars_.end()) continue;

        for (const auto& liv : it->second) {
            size_t limit = blk->instructions.size();
            if (blk->label == liv.incBlock && liv.incStoreIdx < limit) {
                limit = liv.incStoreIdx;
            }
            for (size_t i = 0; i < limit; ++i) {
                const auto& inst = blk->instructions[i];
                if (inst.opcode == Opcode::Load && inst.op1 == liv.allocaVar && inst.result != InvalidValue) {
                    if (liv.constBound > 0) {
                        Interval bounded = Interval::bounded(liv.initVal, liv.constBound - 1);
                        if (!bounded.isEmpty()) {
                            valueIntervals_[inst.result] = bounded;
                        }
                    } else {
                        Interval iv;
                        iv.min = liv.initVal;
                        iv.hasLower = true;
                        valueIntervals_[inst.result] = iv;
                    }
                }
            }
        }
    }
}

bool RangeAnalysis::isProvenWithinBounds(const BasicBlock* block,
                                         ValueId idxVal,
                                         ValueId arrVal,
                                         const sema::Type* arrTy) const {
    if (arrTy && arrTy->isReference()) arrTy = arrTy->elementType;

    const int64_t knownArrSize = getKnownArraySize(arrVal, arrTy);
    const ValueId exactUnwrappedIdx = unwrapCast(idxVal);
    const ValueId wideUnwrappedIdx = unwrapWideningCast(idxVal, true);

    // Constant index against a known array size.
    auto checkConstIdx = [&](ValueId cand) -> bool {
        auto cIt = constantValues_.find(cand);
        if (cIt != constantValues_.end() && cIt->second >= 0 &&
            knownArrSize >= 0 && cIt->second < knownArrSize) {
            return true;
        }
        return false;
    };
    if (checkConstIdx(exactUnwrappedIdx) || checkConstIdx(wideUnwrappedIdx)) {
        return true;
    }

    // Canonical induction variable bounded by arrVal or a constant <= knownArrSize.
    if (block) {
        auto it = blockInductionVars_.find(block->label);
        if (it != blockInductionVars_.end()) {
            for (const auto& liv : it->second) {
                if (liv.initVal < 0) continue;

                bool idxLoadedFromLiv = false;
                size_t limit = block->instructions.size();
                if (block->label == liv.incBlock && liv.incStoreIdx < limit) {
                    limit = liv.incStoreIdx;
                }
                for (size_t i = 0; i < limit; ++i) {
                    const auto& inst = block->instructions[i];
                    if (inst.opcode == Opcode::Load && inst.op1 == liv.allocaVar &&
                        (inst.result == idxVal ||
                         inst.result == exactUnwrappedIdx ||
                         inst.result == wideUnwrappedIdx)) {
                        idxLoadedFromLiv = true;
                        break;
                    }
                }
                if (!idxLoadedFromLiv) continue;

                if (liv.boundedArray != InvalidValue &&
                    sameArrayIdentity(liv.boundedArray, arrVal, liv.loopBlocks)) {
                    return true;
                }

                if (liv.constBound > 0 && knownArrSize >= 0 && liv.constBound <= knownArrSize) {
                    return true;
                }
            }
        }
    }

    // General interval bound (exact sign-preserving cast chain only).
    auto checkIntervalIdx = [&](ValueId cand) -> bool {
        auto ivIt = valueIntervals_.find(cand);
        if (ivIt == valueIntervals_.end()) return false;
        const auto& iv = ivIt->second;
        if (!iv.isEmpty() && iv.hasLower && iv.min >= 0 && iv.hasUpper &&
            knownArrSize >= 0 && iv.max < knownArrSize) {
            return true;
        }
        return false;
    };
    if (checkIntervalIdx(exactUnwrappedIdx)) {
        return true;
    }

    return false;
}

} // namespace tamarin::ir::opt
