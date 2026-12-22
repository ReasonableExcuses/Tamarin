// pass_manager.h - TIR pass pipeline orchestration.
#pragma once

#include "tamarin/ir/opt/pass.h"

#include <vector>
#include <memory>

namespace tamarin::ir::opt {

/// Lightweight intra-block integer constant folding and dead pure instruction cleanup.
class ConstantPropDCEPass : public TIRFunctionPass {
public:
    ConstantPropDCEPass() = default;

    std::string_view name() const override { return "constant-prop-dce"; }

    bool runOnFunction(IRFunction& fn, const sema::TypeContext* typeCtx = nullptr) override;
};

/// Runs registered function passes on each function, followed by module passes.
class PassManager {
public:
    PassManager() = default;

    void addFunctionPass(std::unique_ptr<TIRFunctionPass> pass) {
        functionPasses_.push_back(std::move(pass));
    }

    void addModulePass(std::unique_ptr<TIRModulePass> pass) {
        modulePasses_.push_back(std::move(pass));
    }

    /// Executes all registered passes on module; returns true if any pass modified the IR.
    bool run(IRModule& module, const sema::TypeContext* typeCtx = nullptr);

    /// Constructs the default optimization pipeline for optLevel (0 enables no passes; >= 1 enables all default passes).
    static PassManager createDefaultPipeline(int optLevel);

private:
    std::vector<std::unique_ptr<TIRFunctionPass>> functionPasses_;
    std::vector<std::unique_ptr<TIRModulePass>> modulePasses_;
};

} // namespace tamarin::ir::opt
