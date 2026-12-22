// llvm_verifier.h - LLVM IR structural and clang-based verification.
#pragma once

#include "tamarin/diagnostics/diagnostic_engine.h"

#include <filesystem>
#include <string>

namespace tamarin::backend {

/// Outcome of verifying an LLVM IR module or text buffer.
struct VerificationResult {
    bool ok = true;
    std::string errorMessage;
};

/// Validates generated LLVM IR via structural pre-checks and clang.
class LLVMVerifier {
public:
    /// Return the process-wide verifier instance.
    static LLVMVerifier& instance();

    /// Configure explicit clang executable path.
    void setClangPath(std::string path);
    /// Return the configured clang executable path.
    const std::string& getClangPath() const;

    /// Configure target triple for verification.
    void setTargetTriple(std::string triple);
    /// Return the configured target triple, or empty to use host.
    const std::string& getTargetTriple() const;

    /// Verify an LLVM IR module file.
    VerificationResult verifyFile(const std::filesystem::path& path);

    /// Verify an LLVM IR module string in memory.
    VerificationResult verifyIR(const std::string& irCode);

    /// Verify and report to a DiagnosticEngine. Returns true if verification succeeded.
    bool verifyAndReport(const std::filesystem::path& path, DiagnosticEngine& diag);

private:
    LLVMVerifier();
    std::string clangPath_;
    std::string targetTriple_;
};

} // namespace tamarin::backend
