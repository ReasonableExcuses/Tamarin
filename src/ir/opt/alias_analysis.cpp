// alias_analysis.cpp - Memory disjointness and provenance analysis.
#include "tamarin/ir/opt/alias_analysis.h"

namespace tamarin::ir::opt {

bool AliasAnalysis::runOnFunction(IRFunction& fn, const sema::TypeContext* /*typeCtx*/) {
    provenanceMap_.clear();
    noaliasValues_.clear();
    noaliasParams_.clear();

    // Mutable ref parameters are treated as exclusive (noalias) under Tamarin's memory model;
    // const ref parameters remain Unknown because callers may pass aliased storage.
    for (const auto& param : fn.params) {
        if (!param.type) continue;
        if (param.type->isRef() && !param.type->isConstRef) {
            PointerProvenance prov;
            prov.origin = StorageOrigin::ParamRef;
            prov.baseOriginId = param.valueId;
            provenanceMap_[param.valueId] = prov;
            noaliasParams_.insert(param.valueId);
            noaliasValues_.insert(param.valueId);
        }
    }

    // Track fresh allocation roots and propagate provenance through direct pointer derivations.
    // Loads, phis, and call results are left Unknown (conservative may-alias).
    for (const auto& blk : fn.blocks) {
        for (const auto& inst : blk->instructions) {
            if (inst.result == InvalidValue) continue;

            switch (inst.opcode) {
                case Opcode::Alloca: {
                    PointerProvenance prov;
                    prov.origin = StorageOrigin::DistinctAlloca;
                    prov.baseOriginId = inst.result;
                    provenanceMap_[inst.result] = prov;
                    noaliasValues_.insert(inst.result);
                    break;
                }
                case Opcode::ArrayAlloc:
                case Opcode::SoAArrayAlloc: {
                    PointerProvenance prov;
                    prov.origin = StorageOrigin::DistinctAlloca;
                    prov.baseOriginId = inst.result;
                    provenanceMap_[inst.result] = prov;
                    noaliasValues_.insert(inst.result);
                    break;
                }
                case Opcode::RegionAlloc: {
                    PointerProvenance prov;
                    prov.origin = StorageOrigin::DistinctRegion;
                    prov.baseOriginId = inst.result;
                    provenanceMap_[inst.result] = prov;
                    noaliasValues_.insert(inst.result);
                    break;
                }
                case Opcode::MemAlloc: {
                    PointerProvenance prov;
                    prov.origin = StorageOrigin::DynamicHeap;
                    prov.baseOriginId = inst.result;
                    provenanceMap_[inst.result] = prov;
                    noaliasValues_.insert(inst.result);
                    break;
                }
                case Opcode::Cast:
                case Opcode::MakeView:
                case Opcode::GetArrayElemPtr:
                case Opcode::GetFieldPtr:
                case Opcode::SoAGetFieldPtr:
                case Opcode::VariantPayloadPtr: {
                    auto it = provenanceMap_.find(inst.op1);
                    if (it != provenanceMap_.end()) {
                        provenanceMap_[inst.result] = it->second;
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }

    return false; // Analysis pass only; does not modify IR structure
}

// Returns true only when both pointers trace to known, disjoint storage roots;
// identical values or Unknown provenance conservatively may-alias.
bool AliasAnalysis::areDisjoint(ValueId ptrA, ValueId ptrB) const {
    if (ptrA == ptrB) return false;

    auto itA = provenanceMap_.find(ptrA);
    auto itB = provenanceMap_.find(ptrB);

    if (itA == provenanceMap_.end() || itB == provenanceMap_.end()) {
        return false;
    }

    const auto& provA = itA->second;
    const auto& provB = itB->second;

    // Distinct stack allocas never overlap
    if (provA.origin == StorageOrigin::DistinctAlloca && provB.origin == StorageOrigin::DistinctAlloca) {
        return provA.baseOriginId != provB.baseOriginId;
    }

    // Stack alloca vs distinct region or heap never overlap
    if (provA.origin == StorageOrigin::DistinctAlloca &&
        (provB.origin == StorageOrigin::DistinctRegion || provB.origin == StorageOrigin::DynamicHeap)) {
        return true;
    }
    if (provB.origin == StorageOrigin::DistinctAlloca &&
        (provA.origin == StorageOrigin::DistinctRegion || provA.origin == StorageOrigin::DynamicHeap)) {
        return true;
    }

    // Stack alloca vs function param reference/view never overlap
    if ((provA.origin == StorageOrigin::DistinctAlloca && provB.origin == StorageOrigin::ParamRef) ||
        (provB.origin == StorageOrigin::DistinctAlloca && provA.origin == StorageOrigin::ParamRef)) {
        return true;
    }

    // Dynamic heap vs distinct region never overlap
    if ((provA.origin == StorageOrigin::DynamicHeap && provB.origin == StorageOrigin::DistinctRegion) ||
        (provB.origin == StorageOrigin::DynamicHeap && provA.origin == StorageOrigin::DistinctRegion)) {
        return true;
    }

    // Distinct dynamic heap allocations never overlap
    if (provA.origin == StorageOrigin::DynamicHeap && provB.origin == StorageOrigin::DynamicHeap) {
        return provA.baseOriginId != provB.baseOriginId;
    }

    // Distinct region allocations never overlap
    if (provA.origin == StorageOrigin::DistinctRegion && provB.origin == StorageOrigin::DistinctRegion) {
        return provA.baseOriginId != provB.baseOriginId;
    }

    // Distinct param references or views do not alias in Tamarin's memory model
    if (provA.origin == StorageOrigin::ParamRef && provB.origin == StorageOrigin::ParamRef) {
        return provA.baseOriginId != provB.baseOriginId;
    }

    return false;
}

bool AliasAnalysis::isParamNoAlias(ValueId paramVal) const {
    return noaliasParams_.find(paramVal) != noaliasParams_.end();
}

} // namespace tamarin::ir::opt
