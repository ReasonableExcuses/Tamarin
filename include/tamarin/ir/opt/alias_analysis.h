// alias_analysis.h - Memory disjointness and alias analysis for TIR.
#pragma once

#include "tamarin/ir/opt/pass.h"

#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace tamarin::ir::opt {

/// Allocation root class used to prove pointer disjointness.
enum class StorageOrigin {
    DistinctAlloca,
    DistinctRegion,
    DistinctSliceBorrow,
    DynamicHeap,
    ParamRef,
    Unknown
};

/// Base allocation identity tracked through pointer-deriving instructions.
struct PointerProvenance {
    StorageOrigin origin = StorageOrigin::Unknown;
    ValueId baseOriginId = InvalidValue;
    int64_t constantOffset = 0;
};

/// Intra-procedural provenance analysis identifying non-aliasing allocations and mutable ref params.
class AliasAnalysis : public TIRFunctionPass {
public:
    AliasAnalysis() = default;

    std::string_view name() const override { return "alias-analysis"; }

    bool runOnFunction(IRFunction& fn, const sema::TypeContext* typeCtx = nullptr) override;

    /// Returns true if ptrA and ptrB are proven to originate from disjoint storage.
    [[nodiscard]] bool areDisjoint(ValueId ptrA, ValueId ptrB) const;

    /// Returns true if paramVal is a mutable reference parameter treated as noalias.
    [[nodiscard]] bool isParamNoAlias(ValueId paramVal) const;

    /// Returns all SSA values known to originate from distinct non-escaping/unique storage.
    [[nodiscard]] const std::unordered_set<ValueId>& getNoAliasValues() const {
        return noaliasValues_;
    }

private:
    std::unordered_map<ValueId, PointerProvenance> provenanceMap_;
    std::unordered_set<ValueId> noaliasValues_;
    std::unordered_set<ValueId> noaliasParams_;
};

} // namespace tamarin::ir::opt
