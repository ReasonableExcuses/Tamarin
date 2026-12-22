// pass.h - Tamarin IR optimization pass interfaces.
#pragma once

#include "tamarin/ir/ir.h"
#include "tamarin/sema/types.h"

#include <string_view>
#include <memory>

namespace tamarin::ir::opt {

/// Outcome metadata for a pass run.
struct PassResult {
    bool changed = false;
};

/// Optimization or analysis pass operating on a single IRFunction.
class TIRFunctionPass {
public:
    virtual ~TIRFunctionPass() = default;
    virtual std::string_view name() const = 0;
    /// Runs on fn and returns true if the IR was modified (false for pure analyses).
    virtual bool runOnFunction(IRFunction& fn, const sema::TypeContext* typeCtx = nullptr) = 0;
};

/// Optimization or analysis pass operating across an entire IRModule.
class TIRModulePass {
public:
    virtual ~TIRModulePass() = default;
    virtual std::string_view name() const = 0;
    /// Runs on module and returns true if the IR was modified (false for pure analyses).
    virtual bool runOnModule(IRModule& module, const sema::TypeContext* typeCtx = nullptr) = 0;
};

} // namespace tamarin::ir::opt
