// llvm_verifier.cpp - Structural pre-checks and clang-based LLVM IR verification.

#include "tamarin/backend/llvm_verifier.h"
#include "tamarin/config.h"
#include "tamarin/target/process_util.h"
#include "tamarin/target/target_triple.h"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace tamarin::backend {

namespace {

std::string trimCopy(std::string_view sv) {
    size_t start = 0;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start]))) ++start;
    size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1]))) --end;
    return std::string(sv.substr(start, end - start));
}

std::string stripLineComment(std::string_view line) {
    bool inStr = false;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '"' && (i == 0 || line[i - 1] != '\\')) {
            inStr = !inStr;
        } else if (!inStr && line[i] == ';') {
            return std::string(line.substr(0, i));
        }
    }
    return std::string(line);
}

std::vector<std::string> splitTopLevelCommas(std::string_view s) {
    std::vector<std::string> parts;
    int brace = 0, bracket = 0, angle = 0, paren = 0;
    bool inStr = false;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '"' && (i == 0 || s[i - 1] != '\\')) {
            inStr = !inStr;
            continue;
        }
        if (inStr) continue;
        if (c == '{') ++brace;
        else if (c == '}' && brace > 0) --brace;
        else if (c == '[') ++bracket;
        else if (c == ']' && bracket > 0) --bracket;
        else if (c == '<') ++angle;
        else if (c == '>' && angle > 0) --angle;
        else if (c == '(') ++paren;
        else if (c == ')' && paren > 0) --paren;
        else if (c == ',' && brace == 0 && bracket == 0 && angle == 0 && paren == 0) {
            parts.push_back(trimCopy(s.substr(start, i - start)));
            start = i + 1;
        }
    }
    std::string tail = trimCopy(s.substr(start));
    if (!tail.empty()) parts.push_back(std::move(tail));
    return parts;
}

// Parse an LLVM type starting at pos in s, advancing pos past the type.
std::string parseLLVMTypeToken(std::string_view s, size_t& pos) {
    while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) ++pos;
    if (pos >= s.size()) return "";

    if (s[pos] == '{' || s[pos] == '[' || s[pos] == '<') {
        char open = s[pos];
        char close = (open == '{') ? '}' : (open == '[' ? ']' : '>');
        int depth = 0;
        size_t start = pos;
        while (pos < s.size()) {
            if (s[pos] == open) ++depth;
            else if (s[pos] == close) {
                --depth;
                if (depth == 0) {
                    ++pos;
                    break;
                }
            }
            ++pos;
        }
        return trimCopy(s.substr(start, pos - start));
    }

    size_t start = pos;
    while (pos < s.size() && !std::isspace(static_cast<unsigned char>(s[pos])) &&
           s[pos] != '(' && s[pos] != ',' && s[pos] != ')') {
        ++pos;
    }
    return std::string(s.substr(start, pos - start));
}

bool isLLVMTypeKeyword(std::string_view tok) {
    if (tok == "void" || tok == "ptr" || tok == "float" || tok == "double" ||
        tok == "half" || tok == "bfloat" || tok == "fp128" || tok == "x86_fp80" ||
        tok == "label" || tok == "metadata" || tok == "token") {
        return true;
    }
    if (tok.size() >= 2 && tok[0] == 'i' && std::isdigit(static_cast<unsigned char>(tok[1]))) {
        for (size_t i = 1; i < tok.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(tok[i]))) return false;
        }
        return true;
    }
    if (!tok.empty() && (tok[0] == '%' || tok[0] == '{' || tok[0] == '[' || tok[0] == '<')) {
        return true;
    }
    return false;
}

struct ParsedParam {
    std::string type;
    bool hasSret = false;
    bool hasByval = false;
};

struct ParsedFnSig {
    std::string retType;
    std::vector<ParsedParam> params;
    bool isVarArg = false;
};

std::string normalizeWhitespace(std::string_view s) {
    std::string out;
    bool prevSpace = false;
    for (char c : s) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!out.empty() && !prevSpace) out.push_back(' ');
            prevSpace = true;
        } else {
            out.push_back(c);
            prevSpace = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// Parse either a parameter declaration ("ptr sret(%struct.S) align 8 %0") or call argument ("ptr sret(%struct.S) align 8 %cabi_sret_0")
ParsedParam parseParamOrArg(std::string_view item, bool isHeaderParam) {
    (void)isHeaderParam;
    ParsedParam res;
    size_t pos = 0;
    std::string foundType;
    while (pos < item.size()) {
        while (pos < item.size() && std::isspace(static_cast<unsigned char>(item[pos]))) ++pos;
        if (pos >= item.size()) break;

        if (!foundType.empty()) {
            char c = item[pos];
            if (c == '%' || c == '@' || c == '"' || c == '-' || c == '{' || c == '[' || c == '<' ||
                std::isdigit(static_cast<unsigned char>(c))) {
                break;
            }
        } else if (item[pos] == '@' || item[pos] == '"') {
            break;
        }

        // Check for attribute with parenthesized payload like sret(%struct.T), byval(%struct.T), alignstack(8), etc.
        std::string tok = parseLLVMTypeToken(item, pos);
        if (tok.empty()) break;

        if (pos < item.size() && item[pos] == '(') {
            int depth = 0;
            while (pos < item.size()) {
                if (item[pos] == '(') ++depth;
                else if (item[pos] == ')') {
                    --depth;
                    if (depth == 0) { ++pos; break; }
                }
                ++pos;
            }
            if (tok == "sret") res.hasSret = true;
            else if (tok == "byval") res.hasByval = true;
            continue;
        }

        if (foundType.empty() && isLLVMTypeKeyword(tok)) {
            foundType = normalizeWhitespace(tok);
            continue;
        }

        if (!foundType.empty() &&
            (tok == "null" || tok == "true" || tok == "false" ||
             tok == "undef" || tok == "poison" || tok == "zeroinitializer")) {
            break;
        }

        if (tok == "sret") res.hasSret = true;
        else if (tok == "byval") res.hasByval = true;
        else if (tok == "align" || tok == "dereferenceable" || tok == "dereferenceable_or_null") {
            // Skip numeric operand
            (void)parseLLVMTypeToken(item, pos);
        }
    }
    res.type = foundType;
    return res;
}

// Parse return type (scanning tokens before '@' in define/declare or direct call)
std::string parseReturnTypeBeforeAt(std::string_view prefix) {
    size_t pos = 0;
    std::string lastType;
    while (pos < prefix.size()) {
        while (pos < prefix.size() && std::isspace(static_cast<unsigned char>(prefix[pos]))) ++pos;
        if (pos >= prefix.size()) break;
        std::string tok = parseLLVMTypeToken(prefix, pos);
        if (tok.empty()) break;
        if (pos < prefix.size() && prefix[pos] == '(') {
            int depth = 0;
            while (pos < prefix.size()) {
                if (prefix[pos] == '(') ++depth;
                else if (prefix[pos] == ')') {
                    --depth;
                    if (depth == 0) { ++pos; break; }
                }
                ++pos;
            }
            continue;
        }
        if (isLLVMTypeKeyword(tok)) {
            lastType = normalizeWhitespace(tok);
            // In LLVM IR the return type is the last type token before @callee.
        }
    }
    return lastType;
}

size_t findMatchingParen(std::string_view s, size_t openPos) {
    int depth = 0;
    bool inStr = false;
    for (size_t i = openPos; i < s.size(); ++i) {
        char c = s[i];
        if (c == '"' && (i == 0 || s[i - 1] != '\\')) {
            inStr = !inStr;
            continue;
        }
        if (inStr) continue;
        if (c == '(') ++depth;
        else if (c == ')') {
            --depth;
            if (depth == 0) return i;
        }
    }
    return std::string_view::npos;
}

// Pre-check structural invariants before invoking clang: triple/datalayout agreement
// (COFF/Mach-O/ELF mangling, no x86 f80 on AArch64) and direct call signature/ABI parity.
VerificationResult validateIRText(const std::string& irText, const std::string& expectedTriple) {
    std::string irTriple;
    std::string irDataLayout;
    std::unordered_map<std::string, ParsedFnSig> fnSigs;

    std::istringstream iss(irText);
    std::string rawLine;
    std::vector<std::string> lines;
    while (std::getline(iss, rawLine)) {
        std::string clean = trimCopy(stripLineComment(rawLine));
        if (!clean.empty()) lines.push_back(std::move(clean));
    }

    // Pass 1: Extract target triple, datalayout, and all function signatures (define/declare)
    for (const auto& line : lines) {
        if (line.starts_with("target triple = ")) {
            size_t q1 = line.find('"');
            size_t q2 = (q1 != std::string::npos) ? line.find('"', q1 + 1) : std::string::npos;
            if (q1 != std::string::npos && q2 != std::string::npos) {
                irTriple = line.substr(q1 + 1, q2 - q1 - 1);
            }
            continue;
        }
        if (line.starts_with("target datalayout = ")) {
            size_t q1 = line.find('"');
            size_t q2 = (q1 != std::string::npos) ? line.find('"', q1 + 1) : std::string::npos;
            if (q1 != std::string::npos && q2 != std::string::npos) {
                irDataLayout = line.substr(q1 + 1, q2 - q1 - 1);
            }
            continue;
        }

        if (line.starts_with("define ") || line.starts_with("declare ")) {
            size_t atPos = line.find('@');
            if (atPos == std::string::npos) continue;
            size_t openParen = line.find('(', atPos);
            if (openParen == std::string::npos) continue;
            size_t closeParen = findMatchingParen(line, openParen);
            if (closeParen == std::string::npos) continue;

            std::string fnName = trimCopy(line.substr(atPos + 1, openParen - atPos - 1));
            std::string prefix = line.substr(0, atPos);
            ParsedFnSig sig;
            sig.retType = parseReturnTypeBeforeAt(prefix);

            std::string paramList = line.substr(openParen + 1, closeParen - openParen - 1);
            auto rawParams = splitTopLevelCommas(paramList);
            for (const auto& rp : rawParams) {
                if (rp == "...") {
                    sig.isVarArg = true;
                    continue;
                }
                ParsedParam p = parseParamOrArg(rp, true);
                if (!p.type.empty()) sig.params.push_back(std::move(p));
            }
            fnSigs[fnName] = std::move(sig);
        }
    }

    // Target triple / datalayout consistency checks
    if (!irTriple.empty()) {
        auto parsedIrTriple = target::TargetTriple::parse(irTriple);
        if (!expectedTriple.empty()) {
            auto parsedExpTriple = target::TargetTriple::parse(expectedTriple);
            if (parsedIrTriple.arch() != parsedExpTriple.arch() || parsedIrTriple.os() != parsedExpTriple.os()) {
                return VerificationResult{
                    false,
                    "target triple mismatch: IR module targets '" + irTriple + "' but verifier expects '" + expectedTriple + "'"
                };
            }
        }
        if (!irDataLayout.empty()) {
            if (parsedIrTriple.isWindows() && irDataLayout.find("e-m:w") == std::string::npos) {
                return VerificationResult{false, "target datalayout '" + irDataLayout + "' is inconsistent with Windows triple '" + irTriple + "'"};
            }
            if (parsedIrTriple.isDarwin() && irDataLayout.find("e-m:o") == std::string::npos) {
                return VerificationResult{false, "target datalayout '" + irDataLayout + "' is inconsistent with Darwin triple '" + irTriple + "'"};
            }
            if (parsedIrTriple.isLinux() && irDataLayout.find("e-m:e") == std::string::npos) {
                return VerificationResult{false, "target datalayout '" + irDataLayout + "' is inconsistent with ELF/Linux triple '" + irTriple + "'"};
            }
            if (parsedIrTriple.isAArch64() && irDataLayout.find("f80:128") != std::string::npos) {
                return VerificationResult{false, "target datalayout '" + irDataLayout + "' contains x86 f80:128 on AArch64 triple '" + irTriple + "'"};
            }
        }
    }

    // Pass 2: Validate direct call sites against declared/defined signatures
    for (const auto& line : lines) {
        if (line.starts_with("define ") || line.starts_with("declare ")) continue;
        size_t callPos = line.find("call ");
        if (callPos == std::string::npos) continue;
        if (callPos > 0 && !std::isspace(static_cast<unsigned char>(line[callPos - 1])) && line[callPos - 1] != '=') {
            continue;
        }

        // Scan outside string literals for '@' followed by callee name and '('
        bool inStr = false;
        size_t atPos = std::string::npos;
        for (size_t i = callPos + 5; i < line.size(); ++i) {
            if (line[i] == '"' && (i == 0 || line[i - 1] != '\\')) {
                inStr = !inStr;
                continue;
            }
            if (!inStr && line[i] == '@') {
                atPos = i;
                break;
            }
            // Indirect call uses %callee(...)
            if (!inStr && line[i] == '%' && line.find('(', i) != std::string::npos) {
                size_t nextParen = line.find('(', i);
                std::string between = trimCopy(line.substr(i + 1, nextParen - i - 1));
                bool isIdent = !between.empty();
                for (char ch : between) {
                    if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_' && ch != '.') {
                        isIdent = false;
                        break;
                    }
                }
                if (isIdent) break;
            }
        }
        if (atPos == std::string::npos) continue;

        size_t openParen = line.find('(', atPos);
        if (openParen == std::string::npos) continue;
        size_t closeParen = findMatchingParen(line, openParen);
        if (closeParen == std::string::npos) continue;

        std::string callee = trimCopy(line.substr(atPos + 1, openParen - atPos - 1));
        if (callee.starts_with("llvm.")) continue;
        // Guard against global pointer argument inside an indirect call (e.g. call void %fn(ptr @g))
        bool isDirectCalleeName = !callee.empty();
        for (char ch : callee) {
            if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_' && ch != '.' && ch != '$') {
                isDirectCalleeName = false;
                break;
            }
        }
        if (!isDirectCalleeName) continue;

        auto sigIt = fnSigs.find(callee);
        if (sigIt == fnSigs.end()) continue;
        const auto& sig = sigIt->second;

        // Check return type (skip explicit vararg function-type signature before @callee if present)
        std::string callPrefix = trimCopy(line.substr(callPos + 5, atPos - (callPos + 5)));
        std::string callRetType = parseReturnTypeBeforeAt(callPrefix);
        // Handle explicit vararg call syntax: `call i32 (ptr, i64, ptr, ...) @snprintf(...)`
        bool hasExplicitFnType = (!callPrefix.empty() && callPrefix.back() == ')');
        if (hasExplicitFnType) {
            size_t fnOpen = callPrefix.find('(');
            if (fnOpen != std::string::npos) {
                callRetType = parseReturnTypeBeforeAt(callPrefix.substr(0, fnOpen));
            }
        }

        if (!sig.retType.empty() && !callRetType.empty() && callRetType != sig.retType) {
            return VerificationResult{
                false,
                "direct call return type mismatch for @" + callee + ": call expects '" + callRetType + "' but function returns '" + sig.retType + "'"
            };
        }

        std::string argList = line.substr(openParen + 1, closeParen - openParen - 1);
        auto rawArgs = splitTopLevelCommas(argList);
        if (!sig.isVarArg && rawArgs.size() != sig.params.size()) {
            return VerificationResult{
                false,
                "direct call argument count mismatch for @" + callee + ": expected " + std::to_string(sig.params.size()) + ", got " + std::to_string(rawArgs.size())
            };
        }
        if (sig.isVarArg && rawArgs.size() < sig.params.size()) {
            return VerificationResult{
                false,
                "direct call too few arguments for variadic @" + callee + ": expected at least " + std::to_string(sig.params.size()) + ", got " + std::to_string(rawArgs.size())
            };
        }

        for (size_t i = 0; i < sig.params.size(); ++i) {
            ParsedParam arg = parseParamOrArg(rawArgs[i], false);
            if (!arg.type.empty() && !sig.params[i].type.empty() && arg.type != sig.params[i].type) {
                return VerificationResult{
                    false,
                    "direct call argument " + std::to_string(i) + " type mismatch for @" + callee + ": expected '" + sig.params[i].type + "', got '" + arg.type + "'"
                };
            }
            if (sig.params[i].hasSret != arg.hasSret || sig.params[i].hasByval != arg.hasByval) {
                return VerificationResult{
                    false,
                    "direct call ABI attribute mismatch (sret/byval) on argument " + std::to_string(i) + " for @" + callee
                };
            }
        }
    }

    return VerificationResult{true, ""};
}

} // namespace

LLVMVerifier::LLVMVerifier() {
    const char* env = std::getenv("TAMARIN_CLANG");
    if (env && *env) {
        clangPath_ = env;
    } else {
#ifdef TAMARIN_DEFAULT_CLANG_PATH
        clangPath_ = TAMARIN_DEFAULT_CLANG_PATH;
#else
        clangPath_ = "clang";
#endif
#ifdef _WIN32
        if (clangPath_ == "clang") {
            const char* progFiles = std::getenv("ProgramFiles");
            if (progFiles) {
                auto p = std::filesystem::path(progFiles) / "LLVM" / "bin" / "clang.exe";
                std::error_code ec;
                if (std::filesystem::exists(p, ec)) {
                    clangPath_ = p.string();
                }
            }
        }
#endif
    }
}

LLVMVerifier& LLVMVerifier::instance() {
    static LLVMVerifier inst;
    return inst;
}

void LLVMVerifier::setClangPath(std::string path) {
    if (!path.empty()) {
        clangPath_ = std::move(path);
    }
}

const std::string& LLVMVerifier::getClangPath() const {
    return clangPath_;
}

void LLVMVerifier::setTargetTriple(std::string triple) {
    targetTriple_ = std::move(triple);
}

const std::string& LLVMVerifier::getTargetTriple() const {
    return targetTriple_;
}

VerificationResult LLVMVerifier::verifyFile(const std::filesystem::path& path) {
    std::ifstream in(path);
    if (!in) {
        return VerificationResult{false, "failed to open IR file for verification: " + path.string()};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string irText = ss.str();

    // Catch target/datalayout and call-site ABI mismatches before spawning clang.
    VerificationResult preCheck = validateIRText(irText, targetTriple_);
    if (!preCheck.ok) {
        return preCheck;
    }

    VerificationResult res;
    std::string triple = targetTriple_;
    if (triple.empty()) {
        triple = target::TargetTriple::getHost().str();
    }
    std::string devNull = target::TargetTriple::getHost().isWindows() ? "NUL" : "/dev/null";
    // Use -emit-llvm -c so clang runs full IR parsing and LLVM VerifierPass without machine codegen
    std::vector<std::string> args = {
        clangPath_,
        "-x", "ir",
        "-emit-llvm",
        "-c",
        "--target=" + triple,
        "-Wno-override-module",
        path.string(),
        "-o", devNull
    };

    int exitCode = 0;
    std::string output = target::runProcessWithCapture(args, exitCode);

    if (exitCode != 0) {
        res.ok = false;
        res.errorMessage = output.empty() ? ("verification exited with code " + std::to_string(exitCode)) : output;
    } else {
        res.ok = true;
    }
    return res;
}

VerificationResult LLVMVerifier::verifyIR(const std::string& irCode) {
    static std::atomic<uint64_t> counter{0};
    int pid = 0;
#ifdef _WIN32
    pid = _getpid();
#else
    pid = getpid();
#endif
    std::string filename = "tamarin_verify_" + std::to_string(pid) + "_" +
                           std::to_string(++counter) + ".ll";
    auto tempPath = std::filesystem::temp_directory_path() / filename;
    {
        std::ofstream out(tempPath);
        if (!out) {
            return VerificationResult{false, "failed to create temporary file for verification"};
        }
        out << irCode;
    }

    auto res = verifyFile(tempPath);

    std::error_code ec;
    std::filesystem::remove(tempPath, ec);
    return res;
}

bool LLVMVerifier::verifyAndReport(const std::filesystem::path& path, DiagnosticEngine& diag) {
    auto res = verifyFile(path);
    if (!res.ok) {
        diag.report(Severity::Error, "LLVM module verification failed:\n" + res.errorMessage);
        return false;
    }
    return true;
}

} // namespace tamarin::backend
