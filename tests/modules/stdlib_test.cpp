// ============================================================================
// stdlib_test.cpp - Tests for Tamarin Standard Library, I/O, Strings & Files
// ============================================================================

#include "test_harness.h"
#include "tamarin/lexer/lexer.h"
#include "tamarin/parser/parser.h"
#include "tamarin/sema/sema.h"
#include "tamarin/driver/module_graph.h"
#include "tamarin/driver/driver.h"
#include "tamarin/ir/ir_builder.h"
#include "tamarin/backend/llvm_codegen.h"
#include "tamarin/backend/llvm_verifier.h"

#include <filesystem>
#include <fstream>
#include <sstream>

using namespace tamarin;

static void writeStdlibTestFile(const std::filesystem::path& path, const std::string& content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path);
    out << content;
}

static void safeRemoveAll(const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
}

static std::string getStdlibDir() {
    if (const char* env = std::getenv("TAMARIN_STDLIB_DIR")) {
        return env;
    }
    std::vector<std::filesystem::path> candidates = {
        std::filesystem::current_path() / "lib",
        std::filesystem::current_path().parent_path() / "lib",
        std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "lib"
    };
    for (const auto& c : candidates) {
        std::error_code ec;
        if (std::filesystem::exists(c, ec) && std::filesystem::is_directory(c, ec)) {
            return std::filesystem::canonical(c, ec).string();
        }
    }
    return (std::filesystem::current_path() / "lib").string();
}

// ── 1. String Literals & Len ────────────────────────────────────────────────

TAMARIN_TEST(Stdlib, StringLiteralsAndLen) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_str_lit";
    safeRemoveAll(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "int main() {\n"
        "    char greeting[] = \"Hello, TAMARIN!\";\n"
        "    int length = (int)len(greeting);\n"
        "    int firstChar = (int)greeting[0];\n"
        "    return length + firstChar;\n" // 15 + 72 ('H') = 87
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) {
        std::cerr << "buildGraph error: " << errs.str() << "\n";
    }
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "str_test.ll";
    auto exePath = tempDir / "str_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 87);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, BuiltinPrintlnAndPrint) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_print_exec";
    safeRemoveAll(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "int main() {\n"
        "    print(\"Test print: \");\n"
        "    println(42);\n"
        "    println(3.14);\n"
        "    println(true);\n"
        "    println();\n"
        "    println(\"Hello, TAMARIN console output!\");\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) {
        std::cerr << "buildGraph error: " << errs.str() << "\n";
    }
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "print_test.ll";
    auto exePath = tempDir / "print_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    if (ret != 0) {
        std::cerr << "FileBufferBoundsSafety failed with ret=" << ret << "\n";
    }
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, ProceduralFileHandling) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_file_proc";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto filePath = tempDir / "sample.txt";
    std::string filePathStr = filePath.string();
    for (char& c : filePathStr) {
        if (c == '\\') c = '/';
    }

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "int main() {\n"
        "    char path[] = \"" + filePathStr + "\";\n"
        "    int written = writeFile(path, \"Hello Tamarin Files!\");\n"
        "    if (written <= 0) { return 1; }\n"
        "    if (!fileExists(path)) { return 2; }\n"
        "    char buffer[64];\n"
        "    int readBytes = readFile(path, buffer, 64);\n"
        "    if (readBytes != written) { return 3; }\n"
        "    // buffer[0] should be 'H' (72)\n"
        "    if ((int)buffer[0] != 72) { return 4; }\n"
        "    removeFile(path);\n"
        "    if (fileExists(path)) { return 5; }\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) {
        std::cerr << "buildGraph error: " << errs.str() << "\n";
    }
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "file_proc.ll";
    auto exePath = tempDir / "file_proc.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    if (ret != 0) {
        std::cerr << "FileBufferBoundsSafety failed with ret=" << ret << "\n";
    }
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, ImportStdIo) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_import_io";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto filePath = tempDir / "io_out.txt";
    std::string filePathStr = filePath.string();
    for (char& c : filePathStr) {
        if (c == '\\') c = '/';
    }

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.io;\n"
        "import std.file as file;\n"
        "int main() {\n"
        "    io::println(\"Hello through std.io!\");\n"
        "    char p[] = \"" + filePathStr + "\";\n"
        "    file::File f;\n"
        "    if (f.open(p, \"w\")) {\n"
        "        f.writeLine(\"Line written with file::File\");\n"
        "        f.close();\n"
        "    }\n"
        "    if (!io::fileExists(p)) { return 1; }\n"
        "    io::removeFile(p);\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) {
        std::cerr << "buildGraph error: " << errs.str() << "\n";
    }
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "import_io.ll";
    auto exePath = tempDir / "import_io.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    if (ret != 0) {
        std::cerr << "FileBufferBoundsSafety failed with ret=" << ret << "\n";
    }
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, ImportStdMath) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_import_math";
    safeRemoveAll(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.math as math;\n"
        "int main() {\n"
        "    int a = math::abs(-15);\n"
        "    int b = math::min(10, 25);\n"
        "    int c = math::max(10, 25);\n"
        "    int p = math::ipow(2, 4);\n"
        "    // a=15, b=10, c=25, p=16 -> sum = 66\n"
        "    return a + b + c + p;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) {
        std::cerr << "buildGraph error: " << errs.str() << "\n";
    }
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "import_math.ll";
    auto exePath = tempDir / "import_math.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 66);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, GetInput) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_get_input";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto inPath = tempDir / "input.txt";
    writeStdlibTestFile(inPath, "TamarinInput\n");

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "int main() {\n"
        "    char input[] = getInput();\n"
        "    int length = (int)len(input);\n"
        "    println(\"Read input line: \");\n"
        "    println(input);\n"
        "    return length;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "input_test.ll";
    auto exePath = tempDir / "input_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\" < \"" + inPath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 12); // "TamarinInput" length is 12

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, DedicatedFileModule) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_file_mod";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto filePath = tempDir / "mod_file.txt";
    std::string filePathStr = filePath.string();
    for (char& c : filePathStr) {
        if (c == '\\') c = '/';
    }

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.file as file;\n"
        "int main() {\n"
        "    char p[] = \"" + filePathStr + "\";\n"
        "    int w = file::write(p, \"Hello std.file module!\");\n"
        "    if (w <= 0) { return 1; }\n"
        "    if (!file::exists(p)) { return 2; }\n"
        "    file::remove(p);\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "file_mod.ll";
    auto exePath = tempDir / "file_mod.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    if (ret != 0) {
        std::cerr << "FileBufferBoundsSafety failed with ret=" << ret << "\n";
    }
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, StringLiteralImmutabilityAndEscapes) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_str_escapes";
    safeRemoveAll(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "int main() {\n"
        "    char empty[] = \"\";\n"
        "    if (len(empty) != 0) { return 1; }\n"
        "    char escapes[] = \"Line1\\nLine2\\tQuote:\\\"Slash:\\\\\";\n"
        "    int l = (int)len(escapes);\n"
        "    if (l <= 0) { return 2; }\n"
        "    char embNull[] = \"abc\\0def\";\n"
        "    if (len(embNull) != 7) { return 3; }\n"
        "    if ((int)embNull[0] != 97) { return 4; }\n" // 'a'
        "    if ((int)embNull[3] != 0) { return 5; }\n"  // '\0'
        "    if ((int)embNull[4] != 100) { return 6; }\n" // 'd'
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    EXPECT_TRUE(graph.buildGraph(mainPath.string()));

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "str_esc.ll";
    auto exePath = tempDir / "str_esc.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    if (ret != 0) {
        std::cerr << "FileBufferBoundsSafety failed with ret=" << ret << "\n";
    }
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, ConsoleOutputFormatStringSafety) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_fmt_safety";
    safeRemoveAll(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "int main() {\n"
        "    println(\"%s %n %x %d %p\");\n"
        "    print(\"Literal: %s%d%n\");\n"
        "    println();\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    EXPECT_TRUE(graph.buildGraph(mainPath.string()));

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "fmt_safety.ll";
    auto exePath = tempDir / "fmt_safety.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    if (ret != 0) {
        std::cerr << "FileBufferBoundsSafety failed with ret=" << ret << "\n";
    }
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, CallerOwnedGetInputMultipleCalls) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_multi_input";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto inPath = tempDir / "input.txt";
    writeStdlibTestFile(inPath, "FirstLine\r\nSecondLine\n");

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "int main() {\n"
        "    char b1[64];\n"
        "    char b2[64];\n"
        "    int n1 = getInput(b1, 64);\n"
        "    int n2 = getInput(b2, 64);\n"
        "    if (n1 != 9) { return 1; }\n"
        "    if (n2 != 10) { return 2; }\n"
        "    // Verify both buffers are still valid and uncorrupted\n"
        "    if ((int)b1[0] != 70) { return 3; }\n" // 'F'
        "    if ((int)b2[0] != 83) { return 4; }\n" // 'S'
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    EXPECT_TRUE(graph.buildGraph(mainPath.string()));

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "multi_input.ll";
    auto exePath = tempDir / "multi_input.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\" < \"" + inPath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, FileRAIIDoubleCloseAndResourceSafety) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_file_raii_safety";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto filePath = tempDir / "raii_safe.txt";
    std::string filePathStr = filePath.string();
    for (char& c : filePathStr) {
        if (c == '\\') c = '/';
    }

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.file as file;\n"
        "int testScope(const char p[]) {\n"
        "    file::File f;\n"
        "    if (!f.open(p, \"w\")) { return 1; }\n"
        "    f.writeLine(\"Resource safe line\");\n"
        "    // Early return triggers destructor cleanup\n"
        "    return 0;\n"
        "}\n"
        "int main() {\n"
        "    char p[] = \"" + filePathStr + "\";\n"
        "    int r = testScope(p);\n"
        "    if (r != 0) { return 1; }\n"
        "    file::File f2;\n"
        "    // Repeated close on un-opened file must be safe\n"
        "    f2.close();\n"
        "    f2.close();\n"
        "    if (f2.open(p, \"r\")) {\n"
        "        char buf[64];\n"
        "        int n = f2.read(buf, 64);\n"
        "        if (n <= 0) { return 2; }\n"
        "        // Explicit close followed by scope destruction is safe\n"
        "        f2.close();\n"
        "        f2.close();\n"
        "    }\n"
        "    file::remove(p);\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    EXPECT_TRUE(graph.buildGraph(mainPath.string()));

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "raii_safe.ll";
    auto exePath = tempDir / "raii_safe.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    if (ret != 0) {
        std::cerr << "FileBufferBoundsSafety failed with ret=" << ret << "\n";
    }
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, FileBufferBoundsSafety) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_file_bounds";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto filePath = tempDir / "bounds.txt";
    std::string filePathStr = filePath.string();
    for (char& c : filePathStr) {
        if (c == '\\') c = '/';
    }

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "int main() {\n"
        "    char p[] = \"" + filePathStr + "\";\n"
        "    writeFile(p, \"1234567890\");\n"
        "    char buf[16];\n"
        "    // Read with capacity 0: should read 0 bytes safely\n"
        "    int n0 = readFile(p, buf, 0);\n"
        "    if (n0 != 0) { return 1; }\n"
        "    // Read with capacity 4: should read at most 4 bytes safely\n"
        "    int n4 = readFile(p, buf, 4);\n"
        "    if (n4 != 4) { return 2; }\n"
        "    // Reading non-existent file must return -1 safely\n"
        "    int missing = readFile(\"non_existent_file.xyz\", buf, 16);\n"
        "    if (missing != -1) { return 3; }\n"
        "    removeFile(p);\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    EXPECT_TRUE(graph.buildGraph(mainPath.string()));

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "file_bounds.ll";
    auto exePath = tempDir / "file_bounds.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    if (ret != 0) {
        std::cerr << "FileBufferBoundsSafety failed with ret=" << ret << "\n";
    }
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, StdMathEdgeCases) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_math_edge";
    std::error_code ec;
    safeRemoveAll(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.math as math;\n"
        "int main() {\n"
        "    // 1. abs(INT_MIN) saturation to INT_MAX\n"
        "    int absMin = math::abs(-2147483647 - 1);\n"
        "    if (absMin != 2147483647) { return 1; }\n"
        "    // 2. ipow zero exponent\n"
        "    if (math::ipow(7, 0) != 1) { return 2; }\n"
        "    // 3. ipow negative exponent\n"
        "    if (math::ipow(7, -2) != 0) { return 3; }\n"
        "    // 4. clamp with inverted bounds (low > high)\n"
        "    int cl = math::clamp(100, 50, 20);\n"
        "    if (cl != 50) { return 4; }\n"
        "    // 5. min and max\n"
        "    if (math::min(-50, -10) != -50) { return 5; }\n"
        "    if (math::max(-50, -10) != -10) { return 6; }\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    EXPECT_TRUE(graph.buildGraph(mainPath.string()));

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "math_edge.ll";
    auto exePath = tempDir / "math_edge.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    if (ret != 0) {
        std::cerr << "FileBufferBoundsSafety failed with ret=" << ret << "\n";
    }
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}



TAMARIN_TEST(Stdlib, ImportStdMem) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_import_mem";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.mem as mem;\n"
        "import std.io as io;\n"
        "int main() {\n"
        "    unsafe {\n"
        "        int s[] = mem::alloc<int>(4);\n"
        "        s[0] = 111;\n"
        "        s[1] = 222;\n"
        "        s[2] = 333;\n"
        "        s[3] = 444;\n"
        "        int d[] = mem::alloc<int>(4);\n"
        "        mem::copy<int>(d, 0, s, 0, 4);\n"
        "        if (d[0] != 111 || d[1] != 222 || d[2] != 333 || d[3] != 444) { return 1; }\n"
        "        mem::free<int>(s);\n"
        "        mem::free<int>(d);\n"
        "    }\n"
        "    io::println(\"std.mem success!\");\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) std::cerr << "buildGraph error: " << errs.str() << "\n";
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "mem_test.ll";
    auto exePath = tempDir / "mem_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, ImportStdCollectionsVec) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_import_vec";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.collections.vec as col;\n"
        "import std.io as io;\n"
        "int main() {\n"
        "    col::Vec<int> v;\n"
        "    v.init();\n"
        "    v.push(10);\n"
        "    v.push(20);\n"
        "    v.push(30);\n"
        "    v.push(40);\n"
        "    v.push(50);\n"
        "    if (v.size() != 5) { return 1; }\n"
        "    if (v[0] != 10) { return 2; }\n"
        "    if (v[4] != 50) { return 3; }\n"
        "    v[2] = 999;\n"
        "    if (v[2] != 999) { return 4; }\n"
        "    int p = v.pop();\n"
        "    if (p != 50) { return 5; }\n"
        "    if (v.size() != 4) { return 6; }\n"
        "    v.release();\n"
        "    io::println(\"std.collections.vec success!\");\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) std::cerr << "buildGraph error: " << errs.str() << "\n";
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "vec_test.ll";
    auto exePath = tempDir / "vec_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, ImportStdString) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_import_string";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.string as str;\n"
        "import std.io as io;\n"
        "int main() {\n"
        "    str::String s;\n"
        "    s.init_from(\"Tamarin\");\n"
        "    s.append(\" Language\");\n"
        "    if (s.length() != 16) { return 1; }\n"
        "    if (!s.starts_with(\"Tamarin\")) { return 2; }\n"
        "    if (!s.ends_with(\"Language\")) { return 3; }\n"
        "    str::String num;\n"
        "    num.init_from(\"12345\");\n"
        "    if (num.to_int() != 12345) { return 4; }\n"
        "    s.release();\n"
        "    num.release();\n"
        "    io::println(\"std.string success!\");\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) std::cerr << "buildGraph error: " << errs.str() << "\n";
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "str_test.ll";
    auto exePath = tempDir / "str_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, ImportStdAlgorithms) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_import_algo";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.algorithms as algo;\n"
        "import std.io as io;\n"
        "int main() {\n"
        "    int data[8];\n"
        "    data[0] = 50;\n"
        "    data[1] = 20;\n"
        "    data[2] = 80;\n"
        "    data[3] = 10;\n"
        "    data[4] = 90;\n"
        "    data[5] = 30;\n"
        "    data[6] = 70;\n"
        "    data[7] = 40;\n"
        "    algo::sort<int>(data);\n"
        "    if (data[0] != 10) { return 1; }\n"
        "    if (data[1] != 20) { return 2; }\n"
        "    if (data[2] != 30) { return 3; }\n"
        "    if (data[3] != 40) { return 4; }\n"
        "    if (data[4] != 50) { return 5; }\n"
        "    if (data[5] != 70) { return 6; }\n"
        "    if (data[6] != 80) { return 7; }\n"
        "    if (data[7] != 90) { return 8; }\n"
        "    int idx = algo::binary_search<int>(data, 70);\n"
        "    if (idx != 5) { return 9; }\n"
        "    int missing = algo::binary_search<int>(data, 999);\n"
        "    if (missing != -1) { return 10; }\n"
        "    io::println(\"std.algorithms success!\");\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) std::cerr << "buildGraph error: " << errs.str() << "\n";
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "algo_test.ll";
    auto exePath = tempDir / "algo_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, ImportStdSync) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_import_sync";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.sync as sync;\n"
        "import std.io as io;\n"
        "int main() {\n"
        "    sync::Atomic<int> atom;\n"
        "    atom.init(100);\n"
        "    int v1 = atom.load();\n"
        "    if (v1 != 100) { return 1; }\n"
        "    atom.store(200);\n"
        "    if (atom.load() != 200) { return 2; }\n"
        "    int old_add = atom.fetch_add(50);\n"
        "    if (old_add != 200) { return 3; }\n"
        "    if (atom.load() != 250) { return 4; }\n"
        "    int old_sub = atom.fetch_sub(30);\n"
        "    if (old_sub != 250) { return 5; }\n"
        "    if (atom.load() != 220) { return 6; }\n"
        "    bool swapped = atom.compare_exchange(220, 999);\n"
        "    if (!swapped) { return 7; }\n"
        "    if (atom.load() != 999) { return 8; }\n"
        "    bool failed_swap = atom.compare_exchange(123, 456);\n"
        "    if (failed_swap) { return 9; }\n"
        "    if (atom.load() != 999) { return 10; }\n"
        "    sync::SpinLock sl;\n"
        "    sl.init();\n"
        "    sl.lock();\n"
        "    if (sl.state != 1) { return 11; }\n"
        "    sl.unlock();\n"
        "    if (sl.state != 0) { return 12; }\n"
        "    sync::Channel<int> ch;\n"
        "    ch.init(8);\n"
        "    ch.send(42);\n"
        "    ch.send(108);\n"
        "    int r1 = ch.recv();\n"
        "    int r2 = ch.recv();\n"
        "    if (r1 != 42 || r2 != 108) { return 13; }\n"
        "    ch.release();\n"
        "    io::println(\"std.sync success!\");\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) std::cerr << "buildGraph error: " << errs.str() << "\n";
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "sync_test.ll";
    auto exePath = tempDir / "sync_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, LockFreeMPMCChannelConcurrency) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_mpmc_chan";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.sync as sync;\n"
        "import std.io as io;\n"
        "int main() {\n"
        "    sync::Channel<int> ch;\n"
        "    ch.init(16);\n"
        "    if (!ch.is_empty()) return 1;\n"
        "    if (ch.len() != 0) return 2;\n"
        "    int outVal = 0;\n"
        "    if (ch.try_recv(outVal)) return 3;\n"
        "    for (int i = 0; i < 16; i++) {\n"
        "        if (!ch.try_send(i * 10)) return 4;\n"
        "    }\n"
        "    if (!ch.is_full()) return 5;\n"
        "    if (ch.len() != 16) return 6;\n"
        "    if (ch.try_send(999)) return 7;\n"
        "    for (int i = 0; i < 16; i++) {\n"
        "        int v = 0;\n"
        "        if (!ch.try_recv(v)) return 8;\n"
        "        if (v != i * 10) return 9;\n"
        "    }\n"
        "    if (!ch.is_empty()) return 10;\n"
        "    if (ch.len() != 0) return 11;\n"
        "    sync::Channel<int> stream;\n"
        "    stream.init(32);\n"
        "    int totalReceived = 0;\n"
        "    long sumReceived = 0;\n"
        "    task_scope {\n"
        "        spawn {\n"
        "            for (int i = 0; i < 100; i++) stream.send(1);\n"
        "        }\n"
        "        spawn {\n"
        "            for (int i = 0; i < 100; i++) stream.send(2);\n"
        "        }\n"
        "        spawn {\n"
        "            for (int i = 0; i < 100; i++) stream.send(3);\n"
        "        }\n"
        "        spawn {\n"
        "            for (int i = 0; i < 100; i++) stream.send(4);\n"
        "        }\n"
        "        while (totalReceived < 400) {\n"
        "            int item = 0;\n"
        "            if (stream.try_recv(item)) {\n"
        "                sumReceived += (long)item;\n"
        "                totalReceived++;\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    stream.release();\n"
        "    ch.release();\n"
        "    if (totalReceived != 400) return 12;\n"
        "    if (sumReceived != 1000) return 13;\n"
        "    io::println(\"MPMC channel verified!\");\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) std::cerr << "buildGraph error: " << errs.str() << "\n";
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "mpmc_test.ll";
    auto exePath = tempDir / "mpmc_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 2));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}

TAMARIN_TEST(Stdlib, SelectMultiplexChannels) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_select_mux";
    std::filesystem::create_directories(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.sync as sync;\n"
        "import std.io as io;\n"
        "int main() {\n"
        "    sync::Channel<int> ch1;\n"
        "    sync::Channel<int> ch2;\n"
        "    ch1.init(16);\n"
        "    ch2.init(16);\n"
        "    int count1 = 0;\n"
        "    int count2 = 0;\n"
        "    task_scope {\n"
        "        spawn {\n"
        "            for (int i = 0; i < 50; i++) ch1.send(1);\n"
        "        }\n"
        "        spawn {\n"
        "            for (int i = 0; i < 50; i++) ch2.send(2);\n"
        "        }\n"
        "        while (count1 + count2 < 100) {\n"
        "            int v = 0;\n"
        "            select {\n"
        "                case ch1.try_recv(v):\n"
        "                    count1++;\n"
        "                case ch2.try_recv(v):\n"
        "                    count2++;\n"
        "                default:\n"
        "                    ;\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    ch1.release();\n"
        "    ch2.release();\n"
        "    if (count1 != 50) return 1;\n"
        "    if (count2 != 50) return 2;\n"
        "    io::println(\"Select multiplex verified!\");\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) std::cerr << "buildGraph error: " << errs.str() << "\n";
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "select_test.ll";
    auto exePath = tempDir / "select_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 2));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, ImportStdBits) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_import_bits";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.bits as bits;\n"
        "import std.io as io;\n"
        "int main() {\n"
        "    if (bits::popcnt(0) != 0) return 1;\n"
        "    if (bits::popcnt(7) != 3) return 2;\n"
        "    if (bits::popcnt(1431655765 /* 0x55555555 */) != 16) return 3;\n"
        "    if (bits::clz(1) != 31) return 4;\n"
        "    if (bits::ctz(8) != 3) return 5;\n"
        "    if (bits::ctz(1) != 0) return 6;\n"
        "    if (bits::bitrev(1) != -2147483647 - 1 /* 0x80000000 */) return 7;\n"
        "    if (bits::bswap(305419896 /* 0x12345678 */) != 2018915346 /* 0x78563412 */) return 8;\n"
        "    if (!bits::is_power_of_two(16)) return 9;\n"
        "    if (bits::is_power_of_two(15)) return 10;\n"
        "    if (bits::next_power_of_two(13) != 16) return 11;\n"
        "    if (bits::rotl(1, 4) != 16) return 12;\n"
        "    if (bits::rotr(16, 4) != 1) return 13;\n"
        "    io::println(\"std.bits success!\");\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) std::cerr << "buildGraph error: " << errs.str() << "\n";
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "bits_test.ll";
    auto exePath = tempDir / "bits_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, ImportStdCollectionsHashMap) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_import_hashmap";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.collections.hash_map as hm;\n"
        "import std.io as io;\n"
        "int main() {\n"
        "    hm::HashMap<int, int> map;\n"
        "    map.init();\n"
        "    if (map.size() != 0) return 1;\n"
        "    if (!map.is_empty()) return 2;\n"
        "    for (int i = 0; i < 30; ++i) {\n"
        "        map.insert(i * 10, i * 100);\n"
        "    }\n"
        "    if (map.size() != 30) return 3;\n"
        "    if (map.cap() < 32) return 4;\n"
        "    for (int i = 0; i < 30; ++i) {\n"
        "        if (!map.contains(i * 10)) return 5;\n"
        "        if (map.get(i * 10) != i * 100) return 6;\n"
        "    }\n"
        "    if (map.contains(999)) return 7;\n"
        "    if (!map.remove(50)) return 8;\n"
        "    if (map.contains(50)) return 9;\n"
        "    if (map.size() != 29) return 10;\n"
        "    if (map.get_or(999, -1) != -1) return 11;\n"
        "    map.clear();\n"
        "    if (map.size() != 0) return 12;\n"
        "    if (!map.is_empty()) return 13;\n"
        "    map.release();\n"
        "    io::println(\"std.collections.hash_map success!\");\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) std::cerr << "buildGraph error: " << errs.str() << "\n";
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "hm_test.ll";
    auto exePath = tempDir / "hm_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}


TAMARIN_TEST(Stdlib, ImportStdJsonZeroAlloc) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_import_json";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);

    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath,
        "import std.json as json;\n"
        "import std.io as io;\n"
        "int main() {\n"
        "    char docStr[] = \"{\\\"name\\\": \\\"tamarin\\\", \\\"version\\\": 17, \\\"active\\\": true, \\\"tags\\\": [\\\"systems\\\", \\\"fast\\\"], \\\"nested\\\": {\\\"ratio\\\": 3.14}}\";\n"
        "    json::JsonDocument doc;\n"
        "    doc.init();\n"
        "    if (!doc.parse(docStr)) return 1;\n"
        "    int root = doc.root();\n"
        "    if (!doc.is_object(root)) return 2;\n"
        "    if (doc.object_size(root) != 5) return 3;\n"
        "    int nameId = doc.find_field(root, \"name\");\n"
        "    if (nameId < 0) return 4;\n"
        "    if (!doc.is_string(nameId)) return 5;\n"
        "    if (!doc.str_equals(nameId, \"tamarin\")) return 6;\n"
        "    if (doc.get_int(root, \"version\") != 17) return 7;\n"
        "    if (!doc.get_bool(root, \"active\")) return 8;\n"
        "    int tagsId = doc.find_field(root, \"tags\");\n"
        "    if (tagsId < 0) return 9;\n"
        "    if (!doc.is_array(tagsId)) return 10;\n"
        "    if (doc.array_size(tagsId) != 2) return 11;\n"
        "    int tag0 = doc.array_get(tagsId, 0);\n"
        "    if (!doc.str_equals(tag0, \"systems\")) return 12;\n"
        "    int tag1 = doc.array_get(tagsId, 1);\n"
        "    if (!doc.str_equals(tag1, \"fast\")) return 13;\n"
        "    int nestId = doc.find_field(root, \"nested\");\n"
        "    if (nestId < 0) return 14;\n"
        "    if (!doc.is_object(nestId)) return 15;\n"
        "    doc.release();\n"
        "    io::println(\"std.json success!\");\n"
        "    return 0;\n"
        "}\n");

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    bool bgOk = graph.buildGraph(mainPath.string());
    if (!bgOk) std::cerr << "buildGraph error: " << errs.str() << "\n";
    EXPECT_TRUE(bgOk);

    sema::Sema sema(diag);
    bool semaOk = sema.analyzeModules(graph.getTopologicalOrder());
    if (!semaOk) std::cerr << "sema error: " << errs.str() << "\n";
    EXPECT_TRUE(semaOk);

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    EXPECT_TRUE(mod != nullptr);

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / "json_test.ll";
    auto exePath = tempDir / "json_test.exe";

    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 0));

    std::string cmd = "\"" + exePath.string() + "\"";
    int ret = runCommand(cmd);
    EXPECT_EQ(ret, 0);

    safeRemoveAll(tempDir);
    return true;
}

// Helper to compile and run a Tamarin snippet via ModuleGraph + LLVMCodeGen
static bool compileAndRunStdlibSnippet(const std::filesystem::path& tempDir,
                                       const std::string& name,
                                       const std::string& source,
                                       int& outExitCode) {
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);
    auto mainPath = tempDir / "main.tmn";
    writeStdlibTestFile(mainPath, source);

    SourceManager sm;
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);

    driver::ModuleGraph graph(sm, diag, { tempDir.string(), getStdlibDir() });
    if (!graph.buildGraph(mainPath.string())) {
        std::cerr << name << " buildGraph error: " << errs.str() << "\n";
        return false;
    }

    sema::Sema sema(diag);
    if (!sema.analyzeModules(graph.getTopologicalOrder())) {
        std::cerr << name << " sema error: " << errs.str() << "\n";
        return false;
    }

    ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildProgram(graph.getTopologicalOrder(), "main");
    if (!mod) return false;

    backend::LLVMCodeGen codegen(*mod, diag);
    auto llPath  = tempDir / (name + ".ll");
    auto exePath = tempDir / (name + ".exe");
    if (!codegen.emitLLVMIRToFile(llPath)) return false;
    if (!codegen.compileToExecutable(llPath, exePath, 0)) return false;

    outExitCode = runCommand("\"" + exePath.string() + "\"");
    safeRemoveAll(tempDir);
    return true;
}

TAMARIN_TEST(Stdlib, PostReleaseReuseUAFAndViewAliasing) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_std01_02";
    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "std01_02",
        "import std.string as str;\n"
        "import std.collections.vec as col;\n"
        "import std.json as json;\n"
        "int main() {\n"
        "    str::String s;\n"
        "    s.init_from(\"hi\");\n"
        "    if (len(s.view()) != 2) return 1;\n"
        "    if (!s.equals(s.view())) return 2;\n"
        "    s.append(s.view());\n"
        "    if (!s.equals(\"hihi\")) return 3;\n"
        "    s.append(s.view());\n"
        "    s.append(s.view());\n"
        "    if (!s.equals(\"hihihihihihihihi\")) return 4;\n"
        "    s.release();\n"
        "    if (s.length() != 0 || s.cap() != 0 || len(s.view()) != 0) return 5;\n"
        "    s.append(\"world\");\n"
        "    if (!s.equals(\"world\")) return 6;\n"
        "    s.release();\n"
        "    col::Vec<int> v;\n"
        "    v.init();\n"
        "    v.push(42);\n"
        "    if (len(v.as_slice()) != 1) return 7;\n"
        "    v.release();\n"
        "    v.push(99);\n"
        "    if (v.size() != 1 || v[0] != 99) return 8;\n"
        "    v.release();\n"
        "    json::JsonDocument doc;\n"
        "    doc.init();\n"
        "    if (!doc.parse(\"{\\\"a\\\":1}\")) return 9;\n"
        "    doc.release();\n"
        "    if (!doc.parse(\"{\\\"b\\\":2}\")) return 10;\n"
        "    if (doc.get_int(doc.root(), \"b\") != 2) return 11;\n"
        "    doc.release();\n"
        "    return 0;\n"
        "}\n", ret);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, VecBoundsAndTryPop) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_std04";
    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "std04_ok",
        "import std.collections.vec as col;\n"
        "int main() {\n"
        "    col::Vec<int> v;\n"
        "    v.init();\n"
        "    int out = 0;\n"
        "    if (v.try_pop(out)) return 1;\n"
        "    v.push(10);\n"
        "    v.push(20);\n"
        "    if (v.peek() != 20) return 2;\n"
        "    if (!v.try_pop(out) || out != 20) return 3;\n"
        "    if (!v.try_pop(out) || out != 10) return 4;\n"
        "    if (v.try_pop(out)) return 5;\n"
        "    v.push(7);\n"
        "    unsafe {\n"
        "        v.set_unchecked(0, 8);\n"
        "        if (v.get_unchecked(0) != 8) return 6;\n"
        "    }\n"
        "    v.release();\n"
        "    return 0;\n"
        "}\n", ret);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);

    int trapPop = 0;
    EXPECT_TRUE(compileAndRunStdlibSnippet(tempDir, "std04_trap_pop",
        "import std.collections.vec as col;\n"
        "int main() { col::Vec<int> v; v.init(); return v.pop(); }\n", trapPop));
    EXPECT_TRUE(trapPop != 0);

    int trapGet = 0;
    EXPECT_TRUE(compileAndRunStdlibSnippet(tempDir, "std04_trap_get",
        "import std.collections.vec as col;\n"
        "int main() { col::Vec<int> v; v.init(); v.push(1); return v.get(1); }\n", trapGet));
    EXPECT_TRUE(trapGet != 0);
    return true;
}

TAMARIN_TEST(Stdlib, HashMapTryGetAndTombstoneChurn) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_std05_06";
    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "std05_06",
        "import std.collections.hash_map as hm;\n"
        "int main() {\n"
        "    hm::HashMap<int, int> m;\n"
        "    m.init();\n"
        "    m.insert(1, 100);\n"
        "    int val = 0;\n"
        "    if (!m.try_get(1, val) || val != 100) return 1;\n"
        "    if (m.try_get(999, val)) return 2;\n"
        "    for (int k = 10; k < 200; ++k) {\n"
        "        m.insert(k, k * 2);\n"
        "        m.remove(k);\n"
        "    }\n"
        "    if (m.size() != 1 || m.cap() != 16) return 3;\n"
        "    m.release();\n"
        "    m.insert(5, 55);\n"
        "    if (!m.try_get(5, val) || val != 55) return 4;\n"
        "    m.release();\n"
        "    return 0;\n"
        "}\n", ret);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);

    int trapGet = 0;
    EXPECT_TRUE(compileAndRunStdlibSnippet(tempDir, "std05_trap_get",
        "import std.collections.hash_map as hm;\n"
        "int main() { hm::HashMap<int, int> m; m.init(); m.insert(1, 99); return m.get(2); }\n", trapGet));
    EXPECT_TRUE(trapGet != 0);
    return true;
}

TAMARIN_TEST(Stdlib, JsonValidationEscapesAndPrecision) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_std07";
    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "std07",
        "import std.json as json;\n"
        "int main() {\n"
        "    json::JsonDocument doc;\n"
        "    doc.init();\n"
        "    if (doc.parse(\"[1,\")) return 1;\n"
        "    if (doc.parse(\"{\\\"a\\\":1,\")) return 2;\n"
        "    if (doc.parse(\"-\")) return 3;\n"
        "    if (doc.parse(\"1.\")) return 4;\n"
        "    if (doc.parse(\"1e\")) return 5;\n"
        "    if (doc.parse(\"123 garbage\")) return 6;\n"
        "    if (doc.parse(\"1e1000000000\")) return 7;\n"
        "    if (doc.parse(\"01\")) return 8;\n"
        "    if (doc.parse(\"\\\"unterminated\\\\\")) return 9;\n"
        "    char deep[600];\n"
        "    for (int i = 0; i < 300; ++i) { deep[i] = 91; deep[300 + i] = 93; }\n"
        "    if (doc.parse(deep)) return 10;\n"
        "    if (!doc.parse(\"{\\\"k\\\\\\\"1\\\": \\\"a\\\\\\\"b\\\\n\\\\t\\\\\\\\\\\", \\\"big\\\": 9000000000000, \\\"d\\\": 3.141592653589793, \\\"tiny\\\": 1e-1000, \\\"rocket\\\": \\\"\\\\uD83D\\\\uDE80\\\"}\")) return 11;\n"
        "    int r = doc.root();\n"
        "    int kf = doc.find_field(r, \"k\\\"1\");\n"
        "    if (kf < 0 || !doc.str_equals(kf, \"a\\\"b\\n\\t\\\\\")) return 12;\n"
        "    if (doc.get_i64(r, \"big\") != 9000000000000L) return 13;\n"
        "    double piJ = doc.get_double(r, \"d\");\n"
        "    if (piJ < 3.1415926535897 || piJ > 3.1415926535899) return 14;\n"
        "    if (doc.get_double(r, \"tiny\") != 0.0) return 15;\n"
        "    int rid = doc.find_field(r, \"rocket\");\n"
        "    if (rid < 0 || doc.str_length(rid) != 4) return 16;\n"
        "    doc.release();\n"
        "    return 0;\n"
        "}\n", ret);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, BitSyncMathOverflowAndExtensions) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_std08_10_12";
    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "std08_10_12",
        "import std.bits as bits;\n"
        "import std.sync as sync;\n"
        "import std.math as math;\n"
        "import std.io as io;\n"
        "int main() {\n"
        "    if (bits::next_power_of_two(1073741825) != 1073741824) return 1;\n"
        "    if (bits::rotl(-2147483647 - 1, 1) != 1) return 2;\n"
        "    if (bits::rotr(1, 1) != (-2147483647 - 1)) return 3;\n"
        "    if (sync::next_pow2(1073741825) != 1073741824) return 4;\n"
        "    if (math::ipow(65536, 1) != 65536) return 5;\n"
        "    if (math::pi() < 3.1415926 || math::pi() > 3.1415927) return 6;\n"
        "    if (math::e() < 2.7182818 || math::e() > 2.7182819) return 7;\n"
        "    if (math::floor(2.9) != 2.0 || math::ceil(2.1) != 3.0 || math::round(2.6) != 3.0) return 8;\n"
        "    if (math::sin(0.0) != 0.0 || math::cos(0.0) != 1.0) return 9;\n"
        "    if (math::pow(2.0, 10.0) != 1024.0) return 10;\n"
        "    if (math::exp(0.0) != 1.0 || math::log(1.0) != 0.0) return 11;\n"
        "    if (math::sinf(0.0f) != 0.0f || math::cosf(0.0f) != 1.0f) return 12;\n"
        "    sync::SpinLock sl;\n"
        "    sl.init();\n"
        "    if (!sl.try_lock()) return 13;\n"
        "    if (sl.try_lock()) return 14;\n"
        "    sl.unlock();\n"
        "    sync::Channel<int> ch;\n"
        "    ch.init(4);\n"
        "    ch.send(11);\n"
        "    ch.close();\n"
        "    if (ch.try_send(22)) return 15;\n"
        "    int cv = 0;\n"
        "    if (!ch.try_recv(cv) || cv != 11) return 16;\n"
        "    if (ch.try_recv(cv)) return 17;\n"
        "    io::println_hex(255u64);\n"
        "    io::println_f64(3.14159, 2);\n"
        "    return 0;\n"
        "}\n", ret);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, FileNulPaddedSeekBinaryStringAndAlgo) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_std09_11_13";
    safeRemoveAll(tempDir);
    std::filesystem::create_directories(tempDir);
    auto binPath = tempDir / "nul_padded.bin";
    std::string binPathStr = binPath.string();
    for (char& c : binPathStr) {
        if (c == '\\') c = '/';
    }

    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "std09_11_13",
        "import std.file as file;\n"
        "import std.string as str;\n"
        "import std.algorithms as algo;\n"
        "int main() {\n"
        "    char fpath[512];\n"
        "    int wn = str::write_cstr(fpath, \"" + binPathStr + "\");\n"
        "    for (int i = wn; i < 512; ++i) { fpath[i] = 0; }\n"
        "    file::File f;\n"
        "    if (f.writeLine(\"closed\") != -1) return 1;\n"
        "    if (!f.open(fpath, \"wb\")) return 2;\n"
        "    u8 outBytes[4];\n"
        "    outBytes[0] = 65u8; outBytes[1] = 0u8; outBytes[2] = 66u8; outBytes[3] = 10u8;\n"
        "    if (f.write_bytes(outBytes) != 4) return 3;\n"
        "    if (f.tell() != 4L) return 4;\n"
        "    f.close();\n"
        "    if (!f.open(fpath, \"rb\")) return 5;\n"
        "    if (!f.seek(2L, file::SEEK_SET)) return 6;\n"
        "    u8 inBytes[4];\n"
        "    if (f.read_bytes(inBytes, 4) != 2 || inBytes[0] != 66u8 || inBytes[1] != 10u8) return 7;\n"
        "    if (f.read_bytes(inBytes, 4) != 0 || !f.eof()) return 8;\n"
        "    f.close();\n"
        "    file::remove(str::from_cstr(fpath));\n"
        "    str::String s;\n"
        "    s.init_from(\"  -2147483648  \");\n"
        "    s.trim();\n"
        "    if (!s.equals(\"-2147483648\")) return 9;\n"
        "    if (s.to_int() != (-2147483647 - 1)) return 10;\n"
        "    s.init_from(\"abc_def_ghi\");\n"
        "    if (s.find(\"def\") != 4 || !s.contains(\"ghi\") || s.contains(\"xyz\")) return 11;\n"
        "    if (len(s.substr(4, 3)) != 3) return 12;\n"
        "    s.init_from(\"2.5e1\");\n"
        "    double dv = 0.0;\n"
        "    if (!s.try_to_float(dv) || dv < 24.9 || dv > 25.1) return 13;\n"
        "    s.release();\n"
        "    str::FixedString fs;\n"
        "    fs.init_from(\"hi\");\n"
        "    fs.append(\"_buf\");\n"
        "    if (fs.length() != 6) return 14;\n"
        "    int arr[4]; arr[0] = 4; arr[1] = 2; arr[2] = 3; arr[3] = 1;\n"
        "    algo::quicksort<int>(arr, -10, 999);\n"
        "    if (arr[0] != 1 || arr[1] != 2 || arr[2] != 3 || arr[3] != 4) return 15;\n"
        "    float nanArr[3];\n"
        "    nanArr[0] = 2.0f; nanArr[1] = 0.0f / 0.0f; nanArr[2] = 1.0f;\n"
        "    algo::sort<float>(nanArr);\n"
        "    return 0;\n"
        "}\n", ret);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);

    int trapStrGet = 0;
    EXPECT_TRUE(compileAndRunStdlibSnippet(tempDir, "std11_trap_str_get",
        "import std.string as str;\n"
        "int main() { str::String s; s.init_from(\"hi\"); return (int)s.get(2); }\n", trapStrGet));
    EXPECT_TRUE(trapStrGet != 0);
    return true;
}

TAMARIN_TEST(Stdlib, Wave1_PathTimeEnvAndContextualKeywords) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_wave1_stdlib";
    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "wave1_stdlib",
        "import std.path as path;\n"
        "import std.time as time;\n"
        "import std.env as env;\n"
        "int main() {\n"
        "    // Contextual keywords demoted to normal identifiers\n"
        "    int tag = 7;\n"
        "    int span = 3;\n"
        "    int min = 1;\n"
        "    int max = 10;\n"
        "    if (tag + span != max || min != 1) return 1;\n"
        "    // reduction(min:)/reduction(max:) still work contextually\n"
        "    int vals[4]; vals[0] = 9; vals[1] = 2; vals[2] = 15; vals[3] = 4;\n"
        "    int lo = 100;\n"
        "    int hi = -100;\n"
        "    parallel (reduction(min: lo), reduction(max: hi)) for (int i = 0; i < 4; i++) {\n"
        "        if (vals[i] < lo) lo = vals[i];\n"
        "        if (vals[i] > hi) hi = vals[i];\n"
        "    }\n"
        "    if (lo != 2 || hi != 15) return 2;\n"
        "    // std.path\n"
        "    if (!path::is_absolute(\"C:/foo/bar.tmn\")) return 3;\n"
        "    if (path::is_absolute(\"foo/bar.tmn\")) return 4;\n"
        "    if (path::file_name(\"dir/sub/app.tmn\") != \"app.tmn\") return 5;\n"
        "    if (path::parent(\"dir/sub/app.tmn\") != \"dir/sub\") return 6;\n"
        "    if (!path::has_extension(\"dir/sub/app.tmn\", \"tmn\")) return 7;\n"
        "    if (path::stem(\"dir/sub/app.tmn\") != \"app\") return 8;\n"
        "    // std.time\n"
        "    i64 t0 = time::now_ns();\n"
        "    time::sleep_ms(5u32);\n"
        "    i64 t1 = time::now_ns();\n"
        "    if (t0 <= 0i64 || t1 < t0) return 9;\n"
        "    if (time::elapsed_ms(t0, t1) < 0.0) return 10;\n"
        "    // std.env\n"
        "    if (!env::has_var(\"PATH\") && !env::has_var(\"HOME\")) return 11;\n"
        "    return 0;\n"
        "}\n", ret);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, Wave2_FsMetadataAndOps) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_wave2_fs";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    std::string subDir = (tempDir / "sub").generic_string();
    std::string fileA = (tempDir / "sub" / "a.txt").generic_string();
    std::string fileB = (tempDir / "sub" / "b.txt").generic_string();

    std::string code =
        "import std.fs as fs;\n"
        "import std.file as file;\n"
        "int main() {\n"
        "    if (fs::exists(\"" + subDir + "\")) return 1;\n"
        "    if (!fs::create_dir(\"" + subDir + "\")) return 2;\n"
        "    if (file::write(\"" + fileA + "\", \"hello tamarin\") < 0) return 3;\n"
        "    if (!fs::exists(\"" + fileA + "\")) return 4;\n"
        "    if (fs::file_size(\"" + fileA + "\") != 13L) return 5;\n"
        "    if (!fs::rename_file(\"" + fileA + "\", \"" + fileB + "\")) return 6;\n"
        "    if (fs::exists(\"" + fileA + "\")) return 7;\n"
        "    if (!fs::exists(\"" + fileB + "\")) return 8;\n"
        "    if (fs::file_size(\"" + fileB + "\") != 13L) return 9;\n"
        "    if (!fs::remove_file(\"" + fileB + "\")) return 10;\n"
        "    if (fs::exists(\"" + fileB + "\")) return 11;\n"
        "    if (fs::file_size(\"" + fileB + "\") != -1L) return 12;\n"
        "    return 0;\n"
        "}\n";

    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "wave2_fs", code, ret);
    std::filesystem::remove_all(tempDir, ec);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, Wave2_ProcessFmtAndCreateDirAll) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_wave2_proc_fmt";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    std::string nested = (tempDir / "a" / "b" / "c").generic_string();
    std::string code =
        "import std.fs as fs;\n"
        "import std.process as proc;\n"
        "import std.fmt as fmt;\n"
        "import std.string as str;\n"
        "int main() {\n"
        "    // std.fs::create_dir_all + path_exists (works on directories too)\n"
        "    if (fs::path_exists(\"" + nested + "\")) return 1;\n"
        "    if (!fs::create_dir_all(\"" + nested + "\")) return 2;\n"
        "    if (!fs::path_exists(\"" + nested + "\")) return 3;\n"
        "    if (!fs::create_dir_all(\"" + nested + "\")) return 4; // idempotent\n"
        "    // std.fmt\n"
        "    str::String sb;\n"
        "    sb.init();\n"
        "    fmt::format_str_int(sb, \"hello {} #{}\", \"tamarin\", 42L);\n"
        "    if (sb.view() != \"hello tamarin #42\") return 5;\n"
        "    sb.release();\n"
        "    str::String sb2;\n"
        "    sb2.init();\n"
        "    fmt::pad_left_int(sb2, 7L, 4, 48); // '0'\n"
        "    if (sb2.view() != \"0007\") return 6;\n"
        "    sb2.release();\n"
        "    // std.process\n"
        "    int rc = proc::run(\"echo tamarin_ok > nul\");\n"
        "    str::String out;\n"
        "    out.init();\n"
        "    int crc = proc::capture(\"echo cap123\", out);\n"
        "    if (crc != 0 || out.len < 6) return 7;\n"
        "    if (out.substr(0, 6) != \"cap123\") return 8;\n"
        "    out.release();\n"
        "    return 0;\n"
        "}\n";

    int ret = -1;
#ifndef _WIN32
    // Replace Windows-only "> nul" with POSIX "> /dev/null"
    auto pos = code.find("> nul");
    if (pos != std::string::npos) code.replace(pos, 5, "> /dev/null");
#endif
    // Ignore unused rc warning in Tamarin code by checking rc == 0
    auto rcPos = code.find("int rc = proc::run(");
    if (rcPos != std::string::npos) {
        auto endLine = code.find('\n', rcPos);
        if (endLine != std::string::npos) {
            code.insert(endLine + 1, "    if (rc != 0) return 9;\n");
        }
    }

    bool ok = compileAndRunStdlibSnippet(tempDir, "wave2_proc_fmt", code, ret);
    std::filesystem::remove_all(tempDir, ec);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, Wave2_HashSetAndDeque) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_wave2_collections";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    std::string code =
        "import std.collections.hash_set as hs;\n"
        "import std.collections.deque as dq;\n"
        "int main() {\n"
        "    hs::HashSet<int> s;\n"
        "    s.init();\n"
        "    for (int i = 0; i < 100; ++i) {\n"
        "        if (!s.insert(i)) return 1;\n"
        "    }\n"
        "    if (s.insert(42)) return 2;\n"
        "    if (s.size() != 100) return 3;\n"
        "    if (!s.contains(0) || !s.contains(99) || s.contains(100)) return 4;\n"
        "    if (!s.remove(42) || s.contains(42) || s.remove(42)) return 5;\n"
        "    if (s.size() != 99) return 6;\n"
        "    s.clear();\n"
        "    if (!s.is_empty()) return 7;\n"
        "    s.release();\n"
        "\n"
        "    dq::Deque<int> q;\n"
        "    q.init();\n"
        "    q.push_back(20);\n"
        "    q.push_front(10);\n"
        "    q.push_back(30);\n"
        "    if (q.size() != 3) return 8;\n"
        "    if (q.front() != 10 || q.back() != 30) return 9;\n"
        "    if (q.get(0) != 10 || q.get(1) != 20 || q.get(2) != 30) return 10;\n"
        "    // Force wrap-around and grow\n"
        "    for (int i = 0; i < 32; ++i) {\n"
        "        q.push_front(-i);\n"
        "    }\n"
        "    if (q.front() != -31 || q.back() != 30 || q.size() != 35) return 11;\n"
        "    int x = 0;\n"
        "    if (!q.try_pop_front(x) || x != -31) return 12;\n"
        "    if (!q.try_pop_back(x) || x != 30) return 13;\n"
        "    q.clear();\n"
        "    if (!q.is_empty() || q.try_pop_front(x)) return 14;\n"
        "    q.release();\n"
        "    return 0;\n"
        "}\n";

    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "wave2_collections", code, ret);
    std::filesystem::remove_all(tempDir, ec);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, Wave3_NetTcpLoopbackAndUdp) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_wave3_net";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    std::string code =
        "import std.net as net;\n"
        "int main() {\n"
        "    if (net::init() != 0) return 1;\n"
        "    // TCP loopback on ephemeral port 0\n"
        "    long listener = net::tcp_listen(\"127.0.0.1\", 0, 8);\n"
        "    if (listener < 0L) return 2;\n"
        "    int port = net::local_port(listener);\n"
        "    if (port <= 0) { net::close_socket(listener); return 3; }\n"
        "    long client = net::tcp_connect(\"127.0.0.1\", port);\n"
        "    if (client < 0L) { net::close_socket(listener); return 4; }\n"
        "    long server = net::tcp_accept(listener);\n"
        "    if (server < 0L) { net::close_socket(client); net::close_socket(listener); return 5; }\n"
        "    if (net::tcp_send_str(client, \"ping\") != 4) return 6;\n"
        "    u8 buf[64];\n"
        "    int n = net::tcp_recv_bytes(server, buf, 64);\n"
        "    if (n != 4 || buf[0] != 112u8 || buf[3] != 103u8) return 7;\n"
        "    if (net::tcp_send_str(server, \"pong\") != 4) return 8;\n"
        "    int n2 = net::tcp_recv_bytes(client, buf, 64);\n"
        "    if (n2 != 4 || buf[0] != 112u8 || buf[1] != 111u8) return 9;\n"
        "    net::close_socket(server);\n"
        "    net::close_socket(client);\n"
        "    net::close_socket(listener);\n"
        "\n"
        "    // UDP loopback on ephemeral port 0\n"
        "    long u1 = net::udp_bind(\"127.0.0.1\", 0);\n"
        "    long u2 = net::udp_bind(\"127.0.0.1\", 0);\n"
        "    if (u1 < 0L || u2 < 0L) return 10;\n"
        "    int p2 = net::local_port(u2);\n"
        "    if (net::udp_send_str_to(u1, \"127.0.0.1\", p2, \"udp!\") != 4) return 11;\n"
        "    int nu = net::udp_recv_bytes(u2, buf, 64);\n"
        "    if (nu != 4 || buf[0] != 117u8 || buf[3] != 33u8) return 12;\n"
        "    net::close_socket(u1);\n"
        "    net::close_socket(u2);\n"
        "    return 0;\n"
        "}\n";

    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "wave3_net", code, ret);
    std::filesystem::remove_all(tempDir, ec);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, Phase1_FsEnvBufioAndNetPoll) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_phase1_prereqs";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    std::string subDir = (tempDir / "dir").generic_string();
    std::string filePath = (tempDir / "dir" / "data.txt").generic_string();
    std::string code =
        "import std.fs as fs;\n"
        "import std.env as env;\n"
        "import std.bufio as bufio;\n"
        "import std.net as net;\n"
        "int main() {\n"
        "    // std.env: argc, arg(0), cwd\n"
        "    if (env::argc() < 1) return 1;\n"
        "    u8 argBuf[512];\n"
        "    if (env::arg(0, argBuf) <= 0) return 2;\n"
        "    u8 cwdBuf[512];\n"
        "    if (env::cwd(cwdBuf) <= 0) return 3;\n"
        "\n"
        "    // std.fs + std.bufio\n"
        "    if (!fs::create_dir_all(\"" + subDir + "\")) return 4;\n"
        "    if (!fs::is_dir(\"" + subDir + "\") || fs::is_file(\"" + subDir + "\")) return 5;\n"
        "    bufio::BufWriter bw;\n"
        "    bw.init();\n"
        "    if (!bw.open(\"" + filePath + "\")) return 6;\n"
        "    if (!bw.write_line(\"alpha\")) return 7;\n"
        "    if (!bw.write_line(\"beta\")) return 8;\n"
        "    bw.close();\n"
        "    if (!fs::is_file(\"" + filePath + "\") || fs::is_dir(\"" + filePath + "\")) return 9;\n"
        "    if (fs::metadata_size(\"" + filePath + "\") != 11L) return 10;\n"
        "    if (fs::mtime_sec(\"" + filePath + "\") <= 0L) return 11;\n"
        "    if (!fs::sync_file(\"" + filePath + "\")) return 12;\n"
        "\n"
        "    // std.fs::read_dir\n"
        "    u8 dirBuf[512];\n"
        "    int dn = fs::read_dir(\"" + subDir + "\", dirBuf);\n"
        "    if (dn < 8) return 13;\n"
        "\n"
        "    // std.fs::mmap_ro\n"
        "    long mlen = 0L;\n"
        "    *void mp = fs::mmap_ro(\"" + filePath + "\", mlen);\n"
        "    if (mp == null || mlen != 11L) return 14;\n"
        "    fs::munmap(mp, mlen);\n"
        "\n"
        "    // std.bufio::BufReader\n"
        "    bufio::BufReader br;\n"
        "    br.init();\n"
        "    if (!br.open(\"" + filePath + "\")) return 15;\n"
        "    u8 lineBuf[64];\n"
        "    int l1 = br.read_line(lineBuf);\n"
        "    if (l1 != 5 || lineBuf[0] != 97u8 || lineBuf[4] != 97u8) return 16;\n"
        "    int l2 = br.read_line(lineBuf);\n"
        "    if (l2 != 4 || lineBuf[0] != 98u8 || lineBuf[3] != 97u8) return 17;\n"
        "    if (br.read_line(lineBuf) != -1) return 18;\n"
        "    br.close();\n"
        "\n"
        "    // std.net: nonblocking + poll_read/poll_write\n"
        "    if (net::init() != 0) return 19;\n"
        "    long listener = net::tcp_listen(\"127.0.0.1\", 0, 8);\n"
        "    if (listener < 0L) return 20;\n"
        "    int port = net::local_port(listener);\n"
        "    long client = net::tcp_connect(\"127.0.0.1\", port);\n"
        "    long server = net::tcp_accept(listener);\n"
        "    if (client < 0L || server < 0L) return 21;\n"
        "    if (net::set_nonblocking(server, true) != 0) return 22;\n"
        "    if (net::poll_read(server, 0) != 0) return 23;\n"
        "    if (net::poll_write(client, 50) != 1) return 24;\n"
        "    if (net::tcp_send_str(client, \"ok\") != 2) return 25;\n"
        "    if (net::poll_read(server, 200) != 1) return 26;\n"
        "    u8 nb[16];\n"
        "    if (net::tcp_recv_bytes(server, nb, 16) != 2 || nb[0] != 111u8) return 27;\n"
        "    net::close_socket(server);\n"
        "    net::close_socket(client);\n"
        "    net::close_socket(listener);\n"
        "    return 0;\n"
        "}\n";

    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "phase1_prereqs", code, ret);
    std::filesystem::remove_all(tempDir, ec);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, CollectionsWave2AndSafeSwitch) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_stdlib_coll_wave2_test";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    std::string code =
        "import std.collections.binary_heap;\n"
        "import std.collections.bit_set;\n"
        "import std.collections.btree_map;\n"
        "\n"
        "int test_switch_in_loop() {\n"
        "    int total = 0;\n"
        "    for (int i = 0; i < 6; ++i) {\n"
        "        switch (i) {\n"
        "            case 0: total = total + 1; break;\n"
        "            case 2: continue;\n"
        "            case 4: total = total + 40;\n"
        "            default: total = total + 10;\n"
        "        }\n"
        "    }\n"
        "    return total;\n"
        "}\n"
        "\n"
        "int main() {\n"
        "    BinaryHeap<int> minH;\n"
        "    minH.init();\n"
        "    minH.push(42); minH.push(7); minH.push(19); minH.push(3); minH.push(99); minH.push(7);\n"
        "    if (minH.size() != 6) return 1;\n"
        "    if (minH.pop() != 3) return 2;\n"
        "    if (minH.pop() != 7) return 3;\n"
        "    if (minH.pop() != 7) return 4;\n"
        "    if (minH.peek() != 19) return 5;\n"
        "\n"
        "    MaxHeap<int> maxH;\n"
        "    maxH.init();\n"
        "    maxH.push(1); maxH.push(50); maxH.push(12); maxH.push(30);\n"
        "    if (maxH.pop() != 50) return 6;\n"
        "    if (maxH.pop() != 30) return 7;\n"
        "\n"
        "    bit_set::BitSet a;\n"
        "    a.init(16);\n"
        "    a.set(1); a.set(5); a.set(130);\n"
        "    if (!a.test(1) || !a.test(130) || a.test(2)) return 8;\n"
        "    if (a.count() != 3) return 9;\n"
        "    if (a.first_set() != 1) return 10;\n"
        "    a.unset(1);\n"
        "    if (a.first_set() != 5) return 11;\n"
        "    a.toggle(5);\n"
        "    if (a.test(5) || a.first_set() != 130) return 12;\n"
        "\n"
        "    bit_set::BitSet b;\n"
        "    b.init(16);\n"
        "    b.set(10); b.set(130);\n"
        "    a.or_with(b);\n"
        "    if (a.count() != 2 || !a.test(10) || !a.test(130)) return 13;\n"
        "    a.and_with(b);\n"
        "    if (a.count() != 2) return 14;\n"
        "    a.xor_with(b);\n"
        "    if (!a.is_empty()) return 15;\n"
        "\n"
        "    BTreeMap<int, int> m;\n"
        "    m.init();\n"
        "    for (int i = 0; i < 200; ++i) {\n"
        "        int k = (i * 73) % 200;\n"
        "        m.insert(k, k * 10 + 1);\n"
        "    }\n"
        "    if (m.size() != 200) return 16;\n"
        "    m.insert(42, 9999);\n"
        "    if (m.size() != 200) return 17;\n"
        "    int val = 0;\n"
        "    if (!m.get(42, val) || val != 9999) return 18;\n"
        "    if (!m.get(0, val) || val != 1) return 19;\n"
        "    if (!m.get(199, val) || val != 1991) return 20;\n"
        "    if (m.contains(200)) return 21;\n"
        "    int mn = -1; int mx = -1;\n"
        "    if (!m.min_key(mn) || mn != 0) return 22;\n"
        "    if (!m.max_key(mx) || mx != 199) return 23;\n"
        "    int lbk = -1; int lbv = -1;\n"
        "    if (!m.lower_bound(150, lbk, lbv) || lbk != 150 || lbv != 1501) return 24;\n"
        "    int sorted[200];\n"
        "    int got = m.keys_sorted(sorted);\n"
        "    if (got != 200) return 25;\n"
        "    for (int i = 0; i < 200; ++i) {\n"
        "        if (sorted[i] != i) return 26;\n"
        "    }\n"
        "\n"
        "    if (test_switch_in_loop() != 71) return 27;\n"
        "    return 0;\n"
        "}\n";

    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "collections_wave2", code, ret);
    std::filesystem::remove_all(tempDir, ec);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, UnsafeAuditEdgeCases) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_unsafe_audit";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    const std::string code =
        "import std.sync as sync;\n"
        "import std.collections.bit_set as bit_set;\n"
        "import std.collections.deque as deque;\n"
        "import std.collections.binary_heap as heap;\n"
        "import std.collections.btree_map as btree;\n"
        "import std.collections.vec as vec;\n"
        "import std.json as json;\n"
        "import std.string as str;\n"
        "\n"
        "int main() {\n"
        "    // Channel: closed empty channel returns false from try_recv(), double release safe.\n"
        "    sync::Channel<int> ch;\n"
        "    ch.init(4);\n"
        "    ch.close();\n"
        "    int chOut = 123;\n"
        "    if (ch.try_recv(chOut)) return 1;\n"
        "    ch.release();\n"
        "    ch.release();\n"
        "\n"
        "    // BitSet: zero/negative sizes, negative indices, double release.\n"
        "    bit_set::BitSet bs0;\n"
        "    bs0.init(0);\n"
        "    if (bs0.first_set() != -1 || bs0.count() != 0) return 2;\n"
        "    bs0.set(-1); bs0.unset(-5); bs0.toggle(-10);\n"
        "    if (bs0.test(-1) || bs0.count() != 0) return 3;\n"
        "    bs0.release();\n"
        "    bs0.release();\n"
        "\n"
        "    bit_set::BitSet bsNeg;\n"
        "    bsNeg.init(-16);\n"
        "    if (!bsNeg.is_empty()) return 4;\n"
        "    bsNeg.set(64);\n"
        "    if (!bsNeg.test(64) || bsNeg.first_set() != 64) return 5;\n"
        "    bsNeg.release();\n"
        "\n"
        "    // Deque: empty ops, clear+reuse, double release.\n"
        "    deque::Deque<int> dq;\n"
        "    dq.init();\n"
        "    int out = 0;\n"
        "    if (dq.try_pop_front(out) || dq.try_pop_back(out)) return 6;\n"
        "    dq.push_back(1); dq.push_front(2); dq.clear();\n"
        "    if (!dq.is_empty()) return 7;\n"
        "    dq.push_back(99);\n"
        "    if (!dq.try_pop_front(out) || out != 99) return 8;\n"
        "    dq.release();\n"
        "    dq.release();\n"
        "\n"
        "    // BinaryHeap / MaxHeap: empty ops, double release.\n"
        "    heap::BinaryHeap<int> mh;\n"
        "    mh.init();\n"
        "    if (mh.try_peek(out) || mh.try_pop(out)) return 9;\n"
        "    mh.release(); mh.release();\n"
        "\n"
        "    heap::MaxHeap<int> xh;\n"
        "    xh.init();\n"
        "    xh.push(3); xh.push(9); xh.push(1);\n"
        "    if (xh.pop() != 9 || xh.pop() != 3 || xh.pop() != 1) return 10;\n"
        "    xh.release(); xh.release();\n"
        "\n"
        "    // BTreeMap: empty lookups, double release.\n"
        "    btree::BTreeMap<int, int> bt;\n"
        "    bt.init();\n"
        "    int k = 0; int v = 0;\n"
        "    if (bt.get(1, v) || bt.min_key(k) || bt.max_key(k) || bt.lower_bound(0, k, v)) return 11;\n"
        "    bt.release(); bt.release();\n"
        "\n"
        "    // Vec: init_filled edge sizes, resize grow/shrink/regrow, double release.\n"
        "    vec::Vec<int> vv;\n"
        "    vv.init_filled(-3, 99);\n"
        "    if (vv.size() != 0) return 12;\n"
        "    vv.resize(5, 7);\n"
        "    if (vv.size() != 5 || vv.get(0) != 7 || vv.get(4) != 7) return 13;\n"
        "    vv.resize(2, 1);\n"
        "    if (vv.size() != 2) return 14;\n"
        "    vv.resize(6, 4);\n"
        "    if (vv.size() != 6 || vv.get(1) != 7 || vv.get(2) != 4 || vv.get(5) != 4) return 15;\n"
        "    vv.release(); vv.release();\n"
        "\n"
        "    // String: empty init/append, double release.\n"
        "    str::String s;\n"
        "    s.init_from(\"\");\n"
        "    s.append(\"\");\n"
        "    if (s.length() != 0) return 16;\n"
        "    s.release(); s.release();\n"
        "\n"
        "    // JsonDocument: empty, truncated unicode escape, excessive nesting depth (> 256), double release.\n"
        "    json::JsonDocument jd;\n"
        "    jd.init();\n"
        "    if (jd.parse(\"\")) return 17;\n"
        "    if (jd.parse(\"\\\"\\\\u12\\\"\")) return 18;\n"
        "    str::String deep;\n"
        "    deep.init();\n"
        "    for (int i = 0; i < 300; ++i) { deep.push_char(91); }\n"
        "    for (int i = 0; i < 300; ++i) { deep.push_char(93); }\n"
        "    if (jd.parse(deep.view())) return 19;\n"
        "    jd.release(); jd.release();\n"
        "    deep.release();\n"
        "    return 0;\n"
        "}\n";

    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "unsafe_audit_edges", code, ret);
    std::filesystem::remove_all(tempDir, ec);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, V120VecOfVecMoveAndDrop) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_v120_vecvec";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    const std::string code =
        "import std.collections.vec as vec;\n"
        "int early_ret() {\n"
        "    vec::Vec<vec::Vec<int>> g;\n"
        "    g.init();\n"
        "    for (int i = 0; i < 6; ++i) {\n"
        "        vec::Vec<int> r;\n"
        "        r.init();\n"
        "        r.push(i + 1);\n"
        "        g.push(move(r));\n"
        "    }\n"
        "    return g.size();\n"
        "}\n"
        "int main() {\n"
        "    vec::Vec<vec::Vec<int>> grid;\n"
        "    grid.init();\n"
        "    for (int i = 0; i < 20; ++i) {\n"
        "        vec::Vec<int> row;\n"
        "        row.init();\n"
        "        row.push(i);\n"
        "        row.push(i * 10);\n"
        "        grid.push(move(row));\n"
        "    }\n"
        "    grid.get_ref(0).push(999);\n"
        "    if (grid.get_ref(0).get(2) != 999) return 1;\n"
        "    vec::Vec<int> repl;\n"
        "    repl.init();\n"
        "    repl.push(77);\n"
        "    grid.set(1, move(repl));\n"
        "    if (grid.get_ref(1).get(0) != 77) return 2;\n"
        "    vec::Vec<int> last = grid.pop();\n"
        "    if (last.get(1) != 190) return 3;\n"
        "    grid.clear();\n"
        "    if (grid.size() != 0) return 4;\n"
        "    if (early_ret() != 6) return 5;\n"
        "    vec::Vec<vec::Vec<vec::Vec<int>>> cube;\n"
        "    cube.init();\n"
        "    vec::Vec<vec::Vec<int>> plane;\n"
        "    plane.init();\n"
        "    vec::Vec<int> cell;\n"
        "    cell.init();\n"
        "    cell.push(42);\n"
        "    plane.push(move(cell));\n"
        "    cube.push(move(plane));\n"
        "    if (cube.get_ref(0).get_ref(0).get(0) != 42) return 6;\n"
        "    return 0;\n"
        "}\n";

    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "v120_vecvec", code, ret);
    std::filesystem::remove_all(tempDir, ec);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, V120EmptyVecZeroAllocSafety) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_test_v120_empty_vec";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    const std::string code =
        "import std.collections.vec as vec;\n"
        "int main() {\n"
        "    // Empty Vec<int>: init, as_slice, clear, release, push after 0-len release.\n"
        "    vec::Vec<int> v;\n"
        "    v.init();\n"
        "    {\n"
        "        int s0[] = v.as_slice();\n"
        "        if (len(s0) != 0) return 1;\n"
        "    }\n"
        "    v.clear();\n"
        "    v.release();\n"
        "    v.release();\n"
        "    v.push(11);\n"
        "    v.push(22);\n"
        "    if (v.size() != 2 || v.get(0) != 11 || v.get(1) != 22) return 2;\n"
        "    v.release();\n"
        "    // Empty Vec<Vec<int>>: init, as_slice, clear, release, push after 0-len release.\n"
        "    vec::Vec<vec::Vec<int>> g;\n"
        "    g.init();\n"
        "    {\n"
        "        vec::Vec<int> gs[] = g.as_slice();\n"
        "        if (len(gs) != 0) return 3;\n"
        "    }\n"
        "    g.clear();\n"
        "    g.release();\n"
        "    vec::Vec<int> row;\n"
        "    row.init();\n"
        "    row.push(7);\n"
        "    g.push(move(row));\n"
        "    if (g.size() != 1 || g.get_ref(0).get(0) != 7) return 4;\n"
        "    g.clear();\n"
        "    g.release();\n"
        "    return 0;\n"
        "}\n";

    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "v120_empty_vec", code, ret);
    std::filesystem::remove_all(tempDir, ec);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, V130JsonDocumentParseOwned) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_v130_json_owned";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    const std::string code =
        "import std.json as json;\n"
        "import std.string as str;\n"
        "json::JsonDocument build_owned() {\n"
        "    str::String s;\n"
        "    s.init_from(\"{\\\"msg\\\":\\\"hello_owned_world\\\",\\\"num\\\":42}\");\n"
        "    json::JsonDocument doc;\n"
        "    doc.init();\n"
        "    bool ok = doc.parse_owned(move(s));\n"
        "    if (!ok) { doc.release(); }\n"
        "    return move(doc);\n"
        "}\n"
        "int main() {\n"
        "    json::JsonDocument d = build_owned();\n"
        "    str::String spray;\n"
        "    spray.init_from(\"XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX\");\n"
        "    int r = d.root();\n"
        "    if (r < 0) return 1;\n"
        "    int nMsg = d.find_field(r, \"msg\");\n"
        "    if (nMsg < 0 || !d.str_equals(nMsg, \"hello_owned_world\")) return 2;\n"
        "    int nNum = d.find_field(r, \"num\");\n"
        "    if (nNum < 0 || d.as_int(nNum) != 42) return 3;\n"
        "    str::String s2;\n"
        "    s2.init_from(\"{\\\"k\\\":99}\");\n"
        "    if (!d.parse_owned(move(s2))) return 4;\n"
        "    int nk = d.find_field(d.root(), \"k\");\n"
        "    if (nk < 0 || d.as_int(nk) != 99) return 5;\n"
        "    d.release();\n"
        "    spray.release();\n"
        "    return 0;\n"
        "}\n";

    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "v130_json_owned", code, ret);
    std::filesystem::remove_all(tempDir, ec);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}

TAMARIN_TEST(Stdlib, V130ChannelOwnedVecAndNoSentinel) {
    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_v130_channel_vec";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    const std::string code =
        "import std.sync as sync;\n"
        "import std.collections.vec as vec;\n"
        "int main() {\n"
        "    sync::Channel<vec::Vec<int>> ch;\n"
        "    ch.init(4);\n"
        "    vec::Vec<int> a;\n"
        "    a.init();\n"
        "    a.push(11);\n"
        "    a.push(22);\n"
        "    if (!ch.try_send(move(a))) return 1;\n"
        "    vec::Vec<int> b;\n"
        "    b.init();\n"
        "    b.push(33);\n"
        "    // Leave `b` in channel to verify release() drops unconsumed owning payloads.\n"
        "    if (!ch.try_send(move(b))) return 2;\n"
        "    vec::Vec<int> out;\n"
        "    out.init();\n"
        "    if (!ch.try_recv(out)) return 3;\n"
        "    if (out.size() != 2 || out.get(0) != 11 || out.get(1) != 22) return 4;\n"
        "    out.release();\n"
        "    ch.close();\n"
        "    ch.release();\n"
        "    ch.release();\n"
        "    return 0;\n"
        "}\n";

    int ret = -1;
    bool ok = compileAndRunStdlibSnippet(tempDir, "v130_channel_vec", code, ret);
    std::filesystem::remove_all(tempDir, ec);
    EXPECT_TRUE(ok);
    EXPECT_EQ(ret, 0);
    return true;
}
