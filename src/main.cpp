// main.cpp - Tamarin compiler CLI entry point.

#include "tamarin/driver/driver.h"
#include "tamarin/config.h"
#include "tamarin/fmt/formatter.h"
#include "tamarin/target/target_triple.h"
#include "troop/cli.h"
#include "bindgen/cli.h"
#include "lsp/cli.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string_view>
#include <vector>

static void printVersion() {
    std::cout << "Tamarin compiler version " << TAMARIN_VERSION_STRING
              << " (TAMARIN v" << TAMARIN_VERSION_STRING << ")\n"
              << "Target: " << tamarin::target::TargetTriple::getHost().str() << "\n";
}

static void printHelp() {
    std::cout << "Usage: tamarin <command> [options] <source.tmn>\n\n"
              << "Commands:\n"
              << "  check   <file>   Validate source syntax and types without code generation\n"
              << "  build   <file>   Compile source file to a native executable\n"
              << "  run     <file>   Compile and immediately run the executable\n"
              << "  fmt     [opts] <paths...> Format Tamarin source files (--check, -w/--write, --indent <n>)\n"
              << "  troop   <args>   Invoke the Troop package manager\n"
              << "  bindgen <args>   Generate Tamarin FFI bindings from C headers\n"
              << "  lsp     <args>   Invoke the Tamarin Language Server (tamarin-lsp)\n\n"
              << "Options:\n"
              << "  -o <path>             Specify output executable path\n"
              << "  -I <path>             Add directory to module search path\n"
              << "  -l <lib>, --link <lib>  Link against native static/dynamic library\n"
              << "  -L <dir>, --lib-dir <dir> Add directory to native library search path\n"
              << "  -Wl,<arg>, -Xlinker <arg> Pass argument directly to the linker\n"
              << "  -O0, -O1, -O2, -O3    Optimization levels (-O0: debug, -O2: release)\n"
              << "  -g                    Emit source-level debug info (DWARF / CodeView PDB)\n"
              << "  --fast-math           Enable aggressive floating-point reassociation and SIMD vectorization\n"
              << "  --strict-ffi          Require 'unsafe' for all non-allowlisted extern \"C\" calls and fn pointers\n"
              << "  --dump-ast            Dump parsed Abstract Syntax Tree (AST)\n"
              << "  --emit-tir, --emit-ir Dump Tamarin Intermediate Representation (TIR)\n"
              << "  --emit-llvm           Dump raw unoptimized LLVM IR\n"
              << "  --emit-optimized-llvm Dump optimized LLVM IR\n"
              << "  --emit-asm            Dump native x86-64 assembly\n"
              << "  --memory-stats        Enable runtime memory telemetry for regions\n"
              << "  --emit-memory-report  Emit static memory planning report for declarations\n"
              << "  --target-cpu <cpu>    Target CPU architecture (e.g. native, x86-64, x86-64-v3)\n"
              << "  --target <triple>     Target platform triple (e.g. x86_64-pc-windows-msvc, x86_64-unknown-linux-gnu, aarch64-apple-darwin)\n"
              << "  --emit=<format>       Output format: exe, obj, lib, shared\n"
              << "  --lib                 Emit static library archive\n"
              << "  --shared              Emit dynamic/shared library\n"
              << "  --emit-header[=<path>] Emit C99/C++ header (.h) for exported symbols\n"
              << "  --emit-auto-header    Emit C99/C++ header with auto-derived filename\n"
              << "  --static, --crt=static   Statically link C runtime (/MT on MSVC, -static on POSIX)\n"
              << "  --dynamic, --crt=dynamic Dynamically link C runtime (default: /MD on MSVC, dynamic on POSIX)\n"
              << "  --clang <path>        Specify path to the clang executable\n"
              << "  --verbose             Enable verbose compiler output\n"
              << "  --version             Display version information\n"
              << "  --help                Display this help message\n";
}

static bool hasHeaderExtension(std::string_view path) noexcept {
    return path.ends_with(".h") || path.ends_with(".hpp") || path.ends_with(".hh");
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        printHelp();
        return 1;
    }

    // Forward integrated tool subcommands directly with argv shifted past the subcommand name.
    if (std::string_view(argv[1]) == "troop") {
        return troop::cliMain(argc - 1, argv + 1);
    }

    if (std::string_view(argv[1]) == "bindgen") {
        return tamarin::bindgen::cliMain(argc - 1, argv + 1);
    }

    if (std::string_view(argv[1]) == "lsp") {
        return tamarin::lsp::cliMain(argc - 1, argv + 1);
    }

    if (std::string_view(argv[1]) == "fmt") {
        bool checkOnly = false;
        bool writeInPlace = false;
        tamarin::fmt::FormatOptions fmtOpts;
        std::vector<std::filesystem::path> inputs;

        for (int i = 2; i < argc; ++i) {
            std::string_view arg = argv[i];
            if (arg == "--check") {
                checkOnly = true;
            } else if (arg == "-w" || arg == "--write") {
                writeInPlace = true;
            } else if (arg == "--indent" && i + 1 < argc) {
                fmtOpts.indentWidth = std::atoi(argv[++i]);
                if (fmtOpts.indentWidth < 1 || fmtOpts.indentWidth > 16) {
                    std::cerr << "tamarin fmt: error: --indent must be between 1 and 16\n";
                    return 1;
                }
            } else if (arg == "--help" || arg == "-h") {
                std::cout << "Usage: tamarin fmt [--check | -w|--write] [--indent <n>] <file-or-dir...>\n";
                return 0;
            } else if (arg.starts_with("-")) {
                std::cerr << "tamarin fmt: unknown option: " << arg << "\n";
                return 1;
            } else {
                inputs.emplace_back(arg);
            }
        }

        if (inputs.empty()) {
            std::cerr << "tamarin fmt: error: no input files specified\n";
            return 1;
        }

        std::vector<std::filesystem::path> files;
        for (const auto& p : inputs) {
            std::error_code ec;
            if (std::filesystem::is_directory(p, ec)) {
                for (const auto& entry : std::filesystem::recursive_directory_iterator(p, ec)) {
                    if (entry.is_regular_file(ec) && entry.path().extension() == ".tmn") {
                        files.push_back(entry.path());
                    }
                }
            } else if (std::filesystem::is_regular_file(p, ec)) {
                files.push_back(p);
            } else {
                std::cerr << "tamarin fmt: error: path not found: " << p.string() << "\n";
                return 1;
            }
        }

        bool needsFormat = false;
        for (const auto& file : files) {
            std::ifstream in(file, std::ios::binary);
            if (!in) {
                std::cerr << "tamarin fmt: error: cannot read " << file.string() << "\n";
                return 1;
            }
            std::ostringstream ss;
            ss << in.rdbuf();
            std::string original = ss.str();
            std::string formatted = tamarin::fmt::formatSource(original, fmtOpts);

            // Compare ignoring CRLF vs LF so Windows checkouts don't report false diffs.
            auto stripCr = [](std::string_view s) {
                std::string r;
                r.reserve(s.size());
                for (char ch : s) if (ch != '\r') r.push_back(ch);
                return r;
            };
            bool changed = (stripCr(original) != formatted);

            if (checkOnly) {
                if (changed) {
                    std::cerr << "unformatted: " << file.string() << "\n";
                    needsFormat = true;
                }
            } else if (writeInPlace) {
                if (changed) {
                    std::ofstream out(file, std::ios::binary | std::ios::trunc);
                    if (!out) {
                        std::cerr << "tamarin fmt: error: cannot write " << file.string() << "\n";
                        return 1;
                    }
                    out.write(formatted.data(), static_cast<std::streamsize>(formatted.size()));
                }
            } else {
                std::cout.write(formatted.data(), static_cast<std::streamsize>(formatted.size()));
            }
        }
        return (checkOnly && needsFormat) ? 1 : 0;
    }

    tamarin::driver::DriverOptions opts;
    bool hasExplicitCommand = false;

    auto requireNextArg = [&](int& idx, std::string_view flag) -> const char* {
        if (idx + 1 >= argc) {
            std::cerr << "tamarin: error: missing argument after '" << flag << "'\n";
            return nullptr;
        }
        return argv[++idx];
    };

    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];

        if (arg == "--version" || arg == "-v") {
            printVersion();
            return 0;
        } else if (arg == "--help" || arg == "-h") {
            printHelp();
            return 0;
        } else if (arg == "--dump-ast") {
            opts.dumpAST = true;
        } else if (arg == "--emit-ir" || arg == "--emit-tir") {
            opts.emitTIR = true;
            opts.emitIR = true;
        } else if (arg == "--emit-llvm") {
            opts.emitLLVM = true;
        } else if (arg == "--emit-optimized-llvm") {
            opts.emitOptimizedLLVM = true;
        } else if (arg == "--emit-asm") {
            opts.emitAsm = true;
        } else if (arg == "--fast-math" || arg == "-ffast-math") {
            opts.fastMath = true;
        } else if (arg == "--strict-ffi") {
            opts.strictFfi = true;
        } else if (arg == "--memory-stats") {
            opts.memoryStats = true;
        } else if (arg == "--emit-memory-report") {
            opts.emitMemoryReport = true;
        } else if (arg == "--target-cpu") {
            const char* val = requireNextArg(i, arg);
            if (!val) return 1;
            opts.targetCPU = val;
        } else if (arg.starts_with("--target-cpu=") && arg.size() > 13) {
            opts.targetCPU = std::string(arg.substr(13));
        } else if (arg == "--target") {
            const char* val = requireNextArg(i, arg);
            if (!val) return 1;
            opts.targetTriple = val;
        } else if (arg.starts_with("--target=") && arg.size() > 9) {
            opts.targetTriple = std::string(arg.substr(9));
        } else if (arg == "--emit=exe") {
            opts.outputKind = tamarin::driver::DriverOptions::OutputKind::Exe;
        } else if (arg == "--emit=obj" || arg == "--emit-obj") {
            opts.outputKind = tamarin::driver::DriverOptions::OutputKind::Obj;
        } else if (arg == "--emit=lib" || arg == "--emit-lib") {
            opts.outputKind = tamarin::driver::DriverOptions::OutputKind::StaticLib;
        } else if (arg == "--emit=shared" || arg == "--emit-shared") {
            opts.outputKind = tamarin::driver::DriverOptions::OutputKind::SharedLib;
        } else if (arg == "--lib") {
            opts.outputKind = tamarin::driver::DriverOptions::OutputKind::StaticLib;
        } else if (arg == "--shared") {
            opts.outputKind = tamarin::driver::DriverOptions::OutputKind::SharedLib;
        } else if (arg == "--emit-auto-header") {
            opts.headerPath = "__AUTO__";
        } else if (arg == "--emit-header") {
            // Consume the next argument as a header path only if it looks like a header filename.
            if (i + 1 < argc && argv[i + 1][0] != '-' && hasHeaderExtension(argv[i + 1])) {
                opts.headerPath = argv[++i];
            } else {
                opts.headerPath = "__AUTO__";
            }
        } else if (arg.starts_with("--emit-header=") && arg.size() > 14) {
            opts.headerPath = std::string(arg.substr(14));
        } else if (arg == "--static" || arg == "--crt=static") {
            opts.crtLinkage = tamarin::driver::DriverOptions::CrtLinkage::Static;
        } else if (arg == "--dynamic" || arg == "--crt=dynamic") {
            opts.crtLinkage = tamarin::driver::DriverOptions::CrtLinkage::Dynamic;
        } else if (arg == "--verbose") {
            opts.verbose = true;
        } else if (arg == "-O0") {
            opts.optLevel = 0;
        } else if (arg == "-O1") {
            opts.optLevel = 1;
        } else if (arg == "-O2") {
            opts.optLevel = 2;
        } else if (arg == "-O3") {
            opts.optLevel = 3;
        } else if (arg == "-g") {
            opts.debugInfo = true;
        } else if (arg == "-o") {
            const char* val = requireNextArg(i, arg);
            if (!val) return 1;
            opts.outputFile = val;
        } else if (arg == "-I") {
            const char* val = requireNextArg(i, arg);
            if (!val) return 1;
            opts.includeDirs.push_back(val);
        } else if (arg.starts_with("-I") && arg.size() > 2) {
            opts.includeDirs.push_back(std::string(arg.substr(2)));
        } else if (arg == "-l") {
            const char* val = requireNextArg(i, arg);
            if (!val) return 1;
            opts.linkLibs.push_back(val);
        } else if (arg.starts_with("-l") && arg.size() > 2) {
            opts.linkLibs.push_back(std::string(arg.substr(2)));
        } else if (arg == "--link") {
            const char* val = requireNextArg(i, arg);
            if (!val) return 1;
            opts.linkLibs.push_back(val);
        } else if (arg.starts_with("--link=") && arg.size() > 7) {
            opts.linkLibs.push_back(std::string(arg.substr(7)));
        } else if (arg == "-L") {
            const char* val = requireNextArg(i, arg);
            if (!val) return 1;
            opts.linkDirs.push_back(val);
        } else if (arg.starts_with("-L") && arg.size() > 2) {
            opts.linkDirs.push_back(std::string(arg.substr(2)));
        } else if (arg == "--lib-dir") {
            const char* val = requireNextArg(i, arg);
            if (!val) return 1;
            opts.linkDirs.push_back(val);
        } else if (arg.starts_with("--lib-dir=") && arg.size() > 10) {
            opts.linkDirs.push_back(std::string(arg.substr(10)));
        } else if (arg == "-Xlinker") {
            const char* val = requireNextArg(i, arg);
            if (!val) return 1;
            opts.linkerFlags.push_back("-Xlinker");
            opts.linkerFlags.push_back(val);
        } else if (arg.starts_with("-Wl,")) {
            opts.linkerFlags.push_back(std::string(arg));
        } else if (arg == "-framework") {
            const char* val = requireNextArg(i, arg);
            if (!val) return 1;
            opts.linkLibs.push_back("-framework " + std::string(val));
        } else if (arg == "--clang") {
            const char* val = requireNextArg(i, arg);
            if (!val) return 1;
            opts.clangPath = val;
        // Command keywords are recognized only before the positional input file.
        } else if (!hasExplicitCommand && opts.inputFile.empty() && arg == "check") {
            opts.command = tamarin::driver::DriverOptions::Command::Check;
            hasExplicitCommand = true;
        } else if (!hasExplicitCommand && opts.inputFile.empty() && arg == "build") {
            opts.command = tamarin::driver::DriverOptions::Command::Build;
            hasExplicitCommand = true;
        } else if (!hasExplicitCommand && opts.inputFile.empty() && arg == "run") {
            opts.command = tamarin::driver::DriverOptions::Command::Run;
            hasExplicitCommand = true;
        } else if (arg.starts_with("-")) {
            std::cerr << "tamarin: unknown option: " << arg << "\n";
            return 1;
        } else if (!opts.inputFile.empty()) {
            std::cerr << "tamarin: error: multiple input files specified ('"
                      << opts.inputFile << "' and '" << arg << "')\n";
            return 1;
        } else {
            opts.inputFile = arg;
        }
    }

    if (opts.inputFile.empty()) {
        std::cerr << "tamarin: error: no input file specified\n";
        return 1;
    }

    tamarin::driver::Driver driver(std::move(opts));
    return driver.run();
}
