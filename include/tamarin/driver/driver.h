// driver.h - Compiler orchestration pipeline (check, build, run).
#pragma once

#include "tamarin/source/source_manager.h"
#include "tamarin/diagnostics/diagnostic_engine.h"

#include <filesystem>
#include <string>

namespace tamarin::driver {

/// Configuration passed from CLI flags to the compiler driver pipeline.
struct DriverOptions {
    enum class Command { Check, Build, Run, Help, Version };
    enum class OutputKind { Exe, Obj, StaticLib, SharedLib };
    enum class CrtLinkage { Dynamic, Static };

    Command command = Command::Build;
    OutputKind outputKind = OutputKind::Exe;
    CrtLinkage crtLinkage = CrtLinkage::Dynamic;
    std::string inputFile;
    std::string outputFile;
    std::string clangPath;
    std::string targetCPU;
    std::string targetTriple; // e.g. "x86_64-pc-windows-msvc", "x86_64-unknown-linux-gnu", "aarch64-apple-darwin"
    std::string headerPath;   // for --emit-header <path.h>
    int  optLevel = 0;
    bool debugInfo = false;
    bool fastMath = false;
    bool strictFfi = false;
    bool emitIR   = false;
    bool emitTIR  = false;
    bool emitLLVM = false;
    bool emitOptimizedLLVM = false;
    bool emitAsm  = false;
    bool dumpAST  = false;
    bool memoryStats = false;
    bool emitMemoryReport = false;
    bool verbose  = false;
    std::vector<std::string> includeDirs;
    std::vector<std::string> linkLibs;
    std::vector<std::string> linkDirs;
    std::vector<std::string> linkerFlags;
};

/// Orchestrates module loading, semantic checking, IR/LLVM lowering, and linking.
class Driver {
public:
    explicit Driver(DriverOptions options);

    /// Dispatch `options_.command` and return a process exit code (0 = success).
    int run();

    /// Parse and semantically analyze the module graph without emitting code.
    int check();

    /// Compile the module graph to the requested artifact (exe, obj, static/shared lib).
    int build();

    /// Build an executable artifact and invoke it directly.
    int execute();

private:
    DriverOptions     options_;
    SourceManager     sm_;
    DiagnosticEngine  diag_;
};

} // namespace tamarin::driver

