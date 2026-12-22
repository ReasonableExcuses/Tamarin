// llvm_codegen.h - Lowers Tamarin IR to LLVM IR and native artifacts.
#pragma once

#include "tamarin/ir/ir.h"
#include "tamarin/diagnostics/diagnostic_engine.h"
#include "tamarin/target/target_triple.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <ostream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace tamarin::backend {

/// Deduplication key for `!llvm.loop` metadata hints attached to backedges.
struct LoopMetaKey {
    int32_t unrollCount = 0;
    int32_t vectorizeWidth = 0;
    int32_t interleaveCount = 0;
    int32_t vectorizeEnable = 0;

    bool operator<(const LoopMetaKey& o) const {
        return std::tie(unrollCount, vectorizeWidth, interleaveCount, vectorizeEnable) <
               std::tie(o.unrollCount, o.vectorizeWidth, o.interleaveCount, o.vectorizeEnable);
    }
    bool hasHints() const {
        return unrollCount != 0 || vectorizeWidth != 0 || interleaveCount != 0 || vectorizeEnable != 0;
    }
};

/// Selects dynamic or static C/C++ runtime linkage for native outputs.
enum class CrtLinkage {
    Dynamic,
    Static
};

/// Lowers a Tamarin `IRModule` to LLVM IR and compiles it via clang.
class LLVMCodeGen {
public:
    /// Create a code generator targeting the given module and optional clang binary.
    explicit LLVMCodeGen(const ir::IRModule& module, DiagnosticEngine& diag, std::string clangPath = "");

    /// Override the clang executable path and invalidate any cached version probe.
    void setClangPath(std::string path);
    /// Return the active clang executable path.
    const std::string& getClangPath() const;

    /// Set the target triple used for datalayout, ABI classification, and clang flags.
    void setTargetTriple(target::TargetTriple triple) { targetTriple_ = std::move(triple); }
    /// Parse and set the target triple string.
    void setTargetTriple(std::string_view tripleStr) { targetTriple_ = target::TargetTriple::parse(tripleStr); }
    /// Return the active target triple.
    const target::TargetTriple& getTargetTriple() const { return targetTriple_; }

    /// Set the target CPU/arch override (`-mcpu=` on AArch64, `-march=` on x86_64).
    void setTargetCPU(std::string cpu) { targetCPU_ = std::move(cpu); }
    /// Return the configured target CPU/arch override.
    const std::string& getTargetCPU() const { return targetCPU_; }

    /// Enable or disable debug metadata (`DWARF` on Unix, `CodeView` on Windows).
    void setDebugInfo(bool enable, std::string sourceFile = "") {
        debugInfo_ = enable;
        debugSourceFile_ = std::move(sourceFile);
    }
    /// Return whether debug info emission is enabled.
    bool getDebugInfo() const { return debugInfo_; }

    /// Emit LLVM IR assembly (.ll) to the given output stream.
    bool emitLLVMIR(std::ostream& os);

    /// Emit LLVM IR to a file.
    bool emitLLVMIRToFile(const std::filesystem::path& path);

    /// Run LLVM optimization pipeline at the given level (-O1, -O2, -O3) and emit optimized IR.
    bool optimizeLLVMIR(const std::filesystem::path& inputLL,
                        const std::filesystem::path& outputLL,
                        int optLevel);

    /// Compile LLVM IR to native x86-64 assembly via clang (-S).
    bool compileToAssembly(const std::filesystem::path& llPath,
                           const std::filesystem::path& asmPath,
                           int optLevel = 0);

    /// Compile LLVM IR to a native executable via clang at the specified optimization level.
    bool compileToExecutable(const std::filesystem::path& llPath,
                             const std::filesystem::path& exePath,
                             int optLevel = 0);

    /// Compile LLVM IR to a native object file (.obj on Windows, .o on Linux/Darwin).
    bool compileToObject(const std::filesystem::path& llPath,
                         const std::filesystem::path& objPath,
                         int optLevel = 0);

    /// Compile LLVM IR to a dynamic/shared library (.dll on Windows, .so on Linux, .dylib on Darwin).
    bool compileToSharedLibrary(const std::filesystem::path& llPath,
                                const std::filesystem::path& dylibPath,
                                int optLevel = 0);

    /// Compile LLVM IR to a static library archive (.lib on Windows, .a on Linux/Darwin).
    bool compileToStaticLibrary(const std::filesystem::path& llPath,
                                const std::filesystem::path& libPath,
                                int optLevel = 0);

    /// Toggle runtime region memory statistics output at region destruction.
    void setEnableMemoryStats(bool enable) { enableMemoryStats_ = enable; }
    /// Return whether region memory statistics reporting is enabled.
    bool isMemoryStatsEnabled() const { return enableMemoryStats_; }

    /// Enable LLVM `fast` math flags and clang `-ffast-math`.
    void setFastMath(bool enable) { fastMath_ = enable; }
    /// Return whether fast-math lowering is enabled.
    bool isFastMath() const { return fastMath_; }

    /// Configure dynamic or static C/C++ runtime linkage.
    void setCrtLinkage(CrtLinkage linkage) { crtLinkage_ = linkage; }
    /// Return the configured C/C++ runtime linkage mode.
    CrtLinkage getCrtLinkage() const { return crtLinkage_; }
    /// Return true when static runtime linkage is selected.
    bool isStaticLinkage() const { return crtLinkage_ == CrtLinkage::Static; }

    /// Set native libraries to pass when linking executables or shared libraries.
    void setLinkLibraries(std::vector<std::string> libs) { linkLibs_ = std::move(libs); }
    /// Return configured native link libraries.
    const std::vector<std::string>& getLinkLibraries() const { return linkLibs_; }

    /// Set native library search directories (`-L`, plus `-rpath` on non-Windows).
    void setLinkDirectories(std::vector<std::string> dirs) { linkDirs_ = std::move(dirs); }
    /// Return configured native library search directories.
    const std::vector<std::string>& getLinkDirectories() const { return linkDirs_; }

    /// Set extra raw linker flags forwarded to clang.
    void setLinkerFlags(std::vector<std::string> flags) { linkerFlags_ = std::move(flags); }
    /// Return configured extra linker flags.
    const std::vector<std::string>& getLinkerFlags() const { return linkerFlags_; }

    /// Formats native library directories, library names, and linker flags for the compiler/linker command.
    std::string formatNativeLinkFlags() const;

    /// Checks if a struct parameter should be lowered to an invisible pointer under target C ABI.
    bool isStructPassedByPointerInCABI(const sema::Type* ty) const;

    /// Checks if a small struct parameter should be coerced to an integer type under target C ABI (e.g. MSVC x64).
    std::string getCABISmallStructIntType(const sema::Type* ty) const;

private:
    void emitHeader(std::ostream& os);
    void emitRuntimeHelpers(std::ostream& os);
    void emitFunction(const ir::IRFunction& fn, std::ostream& os);
    void emitInstruction(const ir::Instruction& inst, std::ostream& os);

    /// Unified target C ABI lowering classification for parameters and returns.
    enum class CABIKind {
        Direct,       // Pass/return using the lowered LLVM type directly.
        ZeroExtBool,  // Pass/return i1 with zeroext to match C _Bool ABI.
        CoerceSingle, // Pack small aggregate into one scalar/array register type.
        CoercePair,   // Split 9-16B SysV aggregate across two eightbyte types.
        IndirectPtr,  // Pass aggregate via caller-allocated pointer (byval on SysV).
        SRet          // Return aggregate via hidden caller-allocated sret pointer.
    };

    struct CABIArgSpec {
        CABIKind kind = CABIKind::Direct;
        std::string primaryType;
        std::string secondaryType;
        std::string structIRType;
        size_t structSize = 0;
        size_t structAlign = 8;
        bool useByVal = false;
    };

    bool isCABIFunction(const ir::IRFunction& fn) const;
    CABIArgSpec classifyCABIReturn(const sema::Type* ty) const;
    CABIArgSpec classifyCABIParam(const sema::Type* ty) const;
    size_t computeSafeAccessAlign(const sema::Type* ty, ir::ValueId ptrId, size_t minAlign = 1) const;
    int getClangMajorVersion() const;
    std::vector<std::string> buildBaseClangArgs(int optLevel) const;
    void appendNativeLinkArgs(std::vector<std::string>& args) const;

    std::string llvmType(const sema::Type* ty) const;
    std::string sanitizeEnumName(const std::string& name) const;
    const sema::Type* getValueType(ir::ValueId id) const;
    std::string formatOperand(ir::ValueId id, const sema::Type* ty = nullptr) const;
    std::string zeroValue(const sema::Type* ty) const;

    const ir::IRModule& module_;
    DiagnosticEngine&   diag_;
    std::string         clangPath_;
    std::unordered_map<ir::ValueId, const sema::Type*> valueTypes_;
    std::unordered_map<ir::ValueId, int64_t> intConstants_;
    std::unordered_map<ir::ValueId, double>  floatConstants_;
    std::unordered_map<ir::ValueId, bool>    boolConstants_;
    std::unordered_set<ir::ValueId>          isPointerValue_;
    std::unordered_set<ir::ValueId>          aligned64Pointers_;
    std::unordered_set<ir::ValueId>          skipAllocaZero_;
    std::unordered_set<ir::ValueId>          singleBlockAllocas_;
    std::unordered_map<ir::ValueId, std::string> allocaLLVMTypes_;
    std::unordered_map<std::string, std::string> blockEndLabels_;
    std::string                              currentBlockEndLabel_;
    uint32_t boundsCheckId_ = 0;
    uint32_t gepStoreId_ = 0;
    uint32_t memOpId_ = 0;
    uint32_t callOpId_ = 0;
    bool enableMemoryStats_{false};
    bool fastMath_{false};
    bool debugInfo_{false};
    std::string debugSourceFile_;
    int32_t debugFileId_ = -1;
    int32_t debugCUId_ = -1;
    int32_t debugSubTypeId_ = -1;
    int32_t debugCurrentSPId_ = -1;
    int32_t nextDebugMetaId_ = 100000;
    std::vector<std::string> debugMetadataNodes_;
    std::map<std::tuple<uint32_t, uint32_t, int32_t>, int32_t> debugLocCache_;
    CrtLinkage crtLinkage_{CrtLinkage::Dynamic};
    target::TargetTriple targetTriple_ = target::TargetTriple::getHost();
    std::string targetCPU_;
    std::vector<std::string> linkLibs_;
    std::vector<std::string> linkDirs_;
    std::vector<std::string> linkerFlags_;
    std::unordered_map<std::string, const ir::IRFunction*> functionMap_;
    std::unordered_set<std::string> emittedExternDecls_;
    std::unordered_set<std::string> definedFunctions_;
    const ir::IRFunction* currentFn_ = nullptr;
    std::unordered_set<int32_t> loopUnrollsUsed_;
    std::map<LoopMetaKey, int32_t> loopMetadataMap_;
    mutable int cachedClangMajorVersion_ = -1;
};

} // namespace tamarin::backend
