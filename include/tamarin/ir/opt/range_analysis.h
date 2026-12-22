// range_analysis.h - Symbolic range and loop induction variable analysis.
#pragma once

#include "tamarin/ir/ir.h"
#include "tamarin/sema/types.h"

#include <cstdint>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <algorithm>
#include <optional>
#include <vector>

namespace tamarin::ir::opt {

/// Closed signed int64 interval; hasLower/hasUpper = false denotes -inf/+inf.
struct Interval {
    int64_t min = INT64_MIN;
    int64_t max = INT64_MAX;
    bool hasLower = false;
    bool hasUpper = false;

    Interval() = default;
    Interval(int64_t val) : min(val), max(val), hasLower(true), hasUpper(true) {}
    Interval(int64_t lo, int64_t hi) : min(lo), max(hi), hasLower(true), hasUpper(true) {}

    static Interval unbounded() { return Interval(); }
    static Interval empty() { return Interval(1, 0); }
    static Interval constant(int64_t v) { return Interval(v, v); }
    static Interval nonNegative() {
        Interval i;
        i.min = 0;
        i.hasLower = true;
        return i;
    }
    static Interval bounded(int64_t lo, int64_t hi) { return Interval(lo, hi); }

    [[nodiscard]] bool isEmpty() const noexcept { return hasLower && hasUpper && min > max; }
    [[nodiscard]] bool isConstant() const noexcept { return hasLower && hasUpper && min == max; }
    [[nodiscard]] bool isKnown() const noexcept { return hasLower && hasUpper && min <= max; }
    [[nodiscard]] bool isNonNegative() const noexcept { return hasLower && min >= 0 && (!hasUpper || min <= max); }

    [[nodiscard]] Interval add(const Interval& other) const noexcept;
    [[nodiscard]] Interval sub(const Interval& other) const noexcept;
    [[nodiscard]] Interval mul(const Interval& other) const noexcept;
    [[nodiscard]] Interval intersect(const Interval& other) const noexcept;
    [[nodiscard]] Interval unionWith(const Interval& other) const noexcept;
};

/// Path-sensitive step describing memory derivation from a base storage location.
struct LocationStep {
    enum class Kind { Deref, Field, ArrayElemConst, ArrayElemDyn };
    Kind kind = Kind::Deref;
    int64_t imm = 0;
    ValueId dynIdx = InvalidValue;

    bool operator==(const LocationStep& other) const noexcept {
        return kind == other.kind && imm == other.imm && dynIdx == other.dynIdx;
    }
};

/// Symbolic storage location path distinguishing fields and array elements.
struct LocationPath {
    enum class BaseKind { Unknown, Param, Alloca, Global };
    BaseKind baseKind = BaseKind::Unknown;
    ValueId baseVal = InvalidValue;
    std::string globalName;
    std::vector<LocationStep> steps;
    bool valid = false;

    [[nodiscard]] bool sameAs(const LocationPath& other) const noexcept {
        return valid && other.valid &&
               baseKind == other.baseKind &&
               baseVal == other.baseVal &&
               globalName == other.globalName &&
               steps == other.steps;
    }
};

/// Canonical step-+1 loop induction variable used to bound array accesses in loopBlocks.
struct LoopInductionVar {
    ValueId allocaVar = InvalidValue;    // Non-escaping integer alloca holding the induction variable
    int64_t initVal = 0;                 // Constant entry value agreed across all non-backedge predecessors
    int64_t step = 1;                    // Increment per iteration (currently always 1)
    ValueId boundVal = InvalidValue;     // Upper-bound SSA value (e.g. from GetLen)
    int64_t constBound = -1;             // Exclusive constant upper bound if known, else -1
    ValueId boundedArray = InvalidValue; // Array whose GetLen forms the exclusive bound, if invariant
    std::string condBlock;
    std::string bodyBlock;
    std::string incBlock;
    size_t incStoreIdx = std::numeric_limits<size_t>::max();
    std::unordered_set<std::string> loopBlocks;
};

/// Intra-procedural interval, location-path, and canonical induction-variable analysis.
class RangeAnalysis {
public:
    /// Computes constants, storage paths, canonical loops, and block-scoped value intervals for fn.
    void analyze(IRFunction& fn);

    /// Returns the inferred interval for val (unwrapping widening casts), or unbounded if unknown.
    [[nodiscard]] Interval getInterval(ValueId val) const;
    [[nodiscard]] bool hasInterval(ValueId val) const;

    /// Returns true if idxVal is provably within [0, len(arrVal) - 1] inside block.
    [[nodiscard]] bool isProvenWithinBounds(const BasicBlock* block,
                                            ValueId idxVal,
                                            ValueId arrVal,
                                            const sema::Type* arrTy) const;

    [[nodiscard]] const std::vector<LoopInductionVar>& getInductionVars() const {
        return inductionVars_;
    }

    /// Strips sign-preserving widening integer casts back to the underlying SSA value.
    [[nodiscard]] ValueId unwrapCast(ValueId v) const;
    /// Resolves MakeView and trivial location paths to the underlying base array value.
    [[nodiscard]] ValueId getRootArray(ValueId val) const;

private:
    struct CastInfo {
        ValueId src = InvalidValue;
        const sema::Type* srcType = nullptr;
        const sema::Type* dstType = nullptr;
    };

    struct MakeViewInfo {
        ValueId ptr = InvalidValue;
        ValueId len = InvalidValue;
    };

    std::unordered_map<ValueId, Interval> valueIntervals_;
    std::unordered_map<ValueId, int64_t> constantValues_;
    std::unordered_map<ValueId, const sema::Type*> valueTypes_;
    std::unordered_map<ValueId, const sema::Type*> allocaTypes_;
    std::unordered_map<ValueId, LocationPath> locationPaths_;
    std::unordered_map<ValueId, ValueId> loadPtrMap_;
    std::unordered_map<ValueId, ValueId> castOrigins_;
    std::unordered_map<ValueId, CastInfo> castDetails_;
    std::unordered_map<ValueId, MakeViewInfo> makeViewInfo_;
    std::unordered_map<ValueId, int64_t> knownArraySizes_;
    std::unordered_map<ValueId, ValueId> singleStoreAllocas_;
    std::unordered_map<ValueId, std::string> defBlockMap_;
    std::unordered_set<ValueId> escapedAllocas_;
    std::vector<LoopInductionVar> inductionVars_;
    // Map from body block label to active induction variables
    std::unordered_map<std::string, std::vector<LoopInductionVar>> blockInductionVars_;

    void collectConstantsAndAllocas(IRFunction& fn);
    void identifyCanonicalLoops(IRFunction& fn);
    void propagateBlockIntervals(IRFunction& fn);

    [[nodiscard]] ValueId unwrapWideningCast(ValueId v, bool allowSignedToUnsigned) const;
    [[nodiscard]] int64_t getKnownArraySize(ValueId arrVal, const sema::Type* arrTy) const;
    [[nodiscard]] bool sameArrayIdentity(ValueId arrA,
                                         ValueId arrB,
                                         const std::unordered_set<std::string>& loopBlocks) const;
};

} // namespace tamarin::ir::opt
