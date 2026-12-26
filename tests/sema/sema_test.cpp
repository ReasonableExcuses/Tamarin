// ============================================================================
// sema_test.cpp - Unit tests for Tamarin semantic analysis
// ============================================================================

#include "test_harness.h"
#include "tamarin/lexer/lexer.h"
#include "tamarin/parser/parser.h"
#include "tamarin/sema/sema.h"
#include "tamarin/source/source_manager.h"
#include "tamarin/diagnostics/diagnostic_engine.h"

#include <sstream>

using namespace tamarin;

TAMARIN_TEST(Sema, ValidProgramPasses) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int x = 42;\n"
        "    return x;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());

    return true;
}

TAMARIN_TEST(Sema, UndeclaredVariableFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    return y;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());

    return true;
}

TAMARIN_TEST(Sema, ReturnTypeMismatchFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "void foo() {\n"
        "    return 42;\n"
        "}\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());

    return true;
}

TAMARIN_TEST(Sema, MissingMainFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int foo() {\n"
        "    return 42;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());

    return true;
}

TAMARIN_TEST(Sema, FullSumProgramPasses) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int sum(int values[]) {\n"
        "    int total = 0;\n"
        "    for (int i = 0; i < len(values); i++) {\n"
        "        total += values[i];\n"
        "    }\n"
        "    return total;\n"
        "}\n"
        "int main() {\n"
        "    int numbers[3] = {10, 20, 30};\n"
        "    return sum(numbers);\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());

    return true;
}

TAMARIN_TEST(Sema, AssignToConstFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    const int x = 42;\n"
        "    x = 100;\n"
        "    return x;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RedefinitionInSameScopeFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int a = 1;\n"
        "    int a = 2;\n"
        "    return a;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, FunctionArgCountMismatchFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int add(int a, int b) { return a + b; }\n"
        "int main() {\n"
        "    return add(1);\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, FixedArrayOutOfBoundsFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int arr[3] = {1, 2, 3};\n"
        "    return arr[10];\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, NonIntegerIndexFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int arr[3] = {1, 2, 3};\n"
        "    return arr[true];\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, NonVoidFunctionMissingReturnFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int missing_return(int x) {\n"
        "    int y = x + 1;\n"
        "}\n"
        "int main() {\n"
        "    return missing_return(5);\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    std::string msg = errs.str();
    EXPECT_TRUE(msg.find("control reaches end of non-void function") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, NonVoidFunctionOneBranchMissingReturnFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int branch_missing(int x) {\n"
        "    if (x > 0) {\n"
        "        return 1;\n"
        "    }\n"
        "}\n"
        "int main() {\n"
        "    return branch_missing(5);\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    std::string msg = errs.str();
    EXPECT_TRUE(msg.find("control reaches end of non-void function") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, NonVoidFunctionBothBranchesReturnPasses) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int both_return(int x) {\n"
        "    if (x > 0) {\n"
        "        return 1;\n"
        "    } else {\n"
        "        return 0;\n"
        "    }\n"
        "}\n"
        "int main() {\n"
        "    return both_return(5);\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());
    return true;
}


TAMARIN_TEST(Sema, VoidFunctionWithoutReturnPasses) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "void do_work() {\n"
        "    int a = 10;\n"
        "    int b = 20;\n"
        "}\n"
        "int main() {\n"
        "    do_work();\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());
    return true;
}


TAMARIN_TEST(Sema, VoidFunctionWithBareReturnPasses) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "void do_nothing(int x) {\n"
        "    if (x > 0) {\n"
        "        return;\n"
        "    }\n"
        "}\n"
        "int main() {\n"
        "    do_nothing(5);\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());
    return true;
}


TAMARIN_TEST(Sema, NestedEarlyReturnsPasses) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int classify(int x, int y) {\n"
        "    if (x > 0) {\n"
        "        if (y > 0) {\n"
        "            return 1;\n"
        "        } else {\n"
        "            return 2;\n"
        "        }\n"
        "    } else {\n"
        "        return 3;\n"
        "    }\n"
        "}\n"
        "int main() {\n"
        "    return classify(1, 2);\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());
    return true;
}


// ── v0.2.1 Hotfix Regression Tests ──────────────────────────────────────────

TAMARIN_TEST(Sema, RejectVariableLengthArray) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int n = 5;\n"
        "    int vla[n];\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    std::string msg = errs.str();
    EXPECT_TRUE(msg.find("variable-length arrays are not supported") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectNegativeArraySize) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int bad[-5];\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    std::string msg = errs.str();
    EXPECT_TRUE(msg.find("array size cannot be negative") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectUnsizedArrayWithoutInitializer) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int arr[];\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    std::string msg = errs.str();
    EXPECT_TRUE(msg.find("unsized array declaration must have an initializer") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectExcessArrayInitializerElements) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int arr[2] = {1, 2, 3, 4};\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    std::string msg = errs.str();
    EXPECT_TRUE(msg.find("excess elements in array initializer") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectUninitializedScalarRead) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int x;\n"
        "    return x;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    std::string msg = errs.str();
    EXPECT_TRUE(msg.find("used before being initialized") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectConditionallyInitializedRead) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int x;\n"
        "    int cond = 1;\n"
        "    if (cond) {\n"
        "        x = 42;\n"
        "    }\n"
        "    return x;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    std::string msg = errs.str();
    EXPECT_TRUE(msg.find("used before being initialized") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, AcceptDefiniteInitializationBothBranches) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int x;\n"
        "    int cond = 1;\n"
        "    if (cond) {\n"
        "        x = 42;\n"
        "    } else {\n"
        "        x = 100;\n"
        "    }\n"
        "    return x;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());
    return true;
}


TAMARIN_TEST(Sema, RejectCompoundAssignUninitialized) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int x;\n"
        "    x += 5;\n"
        "    return x;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    std::string msg = errs.str();
    EXPECT_TRUE(msg.find("used before being initialized") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectBreakOutsideLoop) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    break;\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    std::string msg = errs.str();
    EXPECT_TRUE(msg.find("'break' statement not within a loop") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectContinueOutsideLoop) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    continue;\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    std::string msg = errs.str();
    EXPECT_TRUE(msg.find("'continue' statement not within a loop") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, SwitchSupportedAndValidated) {
    // 1. Valid safe non-fallthrough switch with break and default
    {
        SourceManager sm;
        auto fileId = sm.addSource("test.tmn",
            "int main() {\n"
            "    int x = 2;\n"
            "    int out = 0;\n"
            "    switch (x) {\n"
            "        case 1: out = 10; break;\n"
            "        case 2: out = 20;\n"
            "        default: out = 30;\n"
            "    }\n"
            "    return out;\n"
            "}\n");
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();
        sema::Sema sema(diag);
        bool ok = sema.analyze(prog);
        EXPECT_TRUE(ok);
        EXPECT_FALSE(diag.hasErrors());
    }
    // 2. Duplicate constant case value rejected
    {
        SourceManager sm;
        auto fileId = sm.addSource("dup.tmn",
            "int main() {\n"
            "    int x = 1;\n"
            "    switch (x) {\n"
            "        case 1: return 10;\n"
            "        case 1: return 20;\n"
            "        default: return 0;\n"
            "    }\n"
            "}\n");
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();
        sema::Sema sema(diag);
        bool ok = sema.analyze(prog);
        EXPECT_FALSE(ok);
        EXPECT_TRUE(diag.hasErrors());
        EXPECT_TRUE(errs.str().find("duplicate case value") != std::string::npos);
    }
    return true;
}

TAMARIN_TEST(Sema, RejectInt128Unsupported) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    i128 huge_val = 0;\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    std::string msg = errs.str();
    EXPECT_TRUE(msg.find("128-bit integers are not yet supported") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, StructFieldAccess) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Vec2 {\n"
        "    float x;\n"
        "    float y;\n"
        "};\n"
        "int main() {\n"
        "    Vec2 v = { .x = 1.0f, .y = 2.0f };\n"
        "    v.x = 10.0f;\n"
        "    v.y += 5.0f;\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());
    return true;
}


TAMARIN_TEST(Sema, StructAssignToConstFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Vec2 {\n"
        "    float x;\n"
        "    float y;\n"
        "};\n"
        "int main() {\n"
        "    const Vec2 v = { .x = 1.0f, .y = 2.0f };\n"
        "    v.x = 10.0f;\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot assign to field 'x' of const struct 'v'") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, StructRecursiveDefinitionFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Node {\n"
        "    int val;\n"
        "    Node next;\n"
        "};\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("recursive struct definition") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, StructUndeclaredFieldFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Vec2 {\n"
        "    float x;\n"
        "    float y;\n"
        "};\n"
        "int main() {\n"
        "    Vec2 v = { .x = 1.0f, .y = 2.0f };\n"
        "    v.z = 3.0f;\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("no member named 'z'") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, StructABILayoutAndPadding) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Aligned {\n"
        "    i8 a;\n"
        "    int b;\n"
        "    i8 c;\n"
        "};\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);

    auto structTy = sema.context().findStruct("Aligned");
    EXPECT_TRUE(structTy != nullptr);
    EXPECT_EQ(structTy->structFields.size(), 3);
    EXPECT_EQ(structTy->structFields[0].offset, 0); // a: i8 at 0
    EXPECT_EQ(structTy->structFields[1].offset, 4); // b: int aligned to 4 (padding 3 bytes)
    EXPECT_EQ(structTy->structFields[2].offset, 8); // c: i8 at 8
    EXPECT_EQ(structTy->structAlignment, 4);        // max align = 4
    EXPECT_EQ(structTy->structSize, 12);            // size padded to 12

    return true;
}

TAMARIN_TEST(Sema, ClassPrivateAccessFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Player {\n"
        "private:\n"
        "    int health;\n"
        "public:\n"
        "    int getHealth() const { return health; }\n"
        "};\n"
        "int main() {\n"
        "    Player p;\n"
        "    p.health = 50;\n"
        "    return p.getHealth();\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot access private member 'health'") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, ClassProtectedAccess) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Base {\n"
        "protected:\n"
        "    int secret;\n"
        "};\n"
        "class Derived : public Base {\n"
        "public:\n"
        "    void setSecret(int s) { secret = s; }\n"
        "    int getSecret() const { return secret; }\n"
        "};\n"
        "int main() {\n"
        "    Derived d;\n"
        "    d.setSecret(42);\n"
        "    d.secret = 10;\n" // Error: secret is protected
        "    return d.getSecret();\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot access protected member 'secret'") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, SingleInheritanceCycleFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class A : public B {};\n"
        "class B : public A {};\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("inheritance cycle detected") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, OverrideValidationFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Animal {\n"
        "public:\n"
        "    void speak() {}\n"
        "};\n"
        "class Dog : public Animal {\n"
        "public:\n"
        "    void speak() override {}\n" // Error: Animal::speak is not virtual
        "};\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("marked 'override' does not override any virtual") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, AbstractClassInstantiationFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Shape {\n"
        "public:\n"
        "    virtual float area() = 0;\n"
        "};\n"
        "int main() {\n"
        "    Shape s;\n" // Error: cannot instantiate abstract class
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot instantiate abstract class") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, ReferenceNonConstRValueFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int& r = 42;\n" // Error: cannot bind non-const reference to rvalue
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot bind non-const reference") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, ReferenceUninitializedFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int& r;\n" // Error: reference must be initialized
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("reference variable 'r' must be initialized") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, ReturnLocalReferenceFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int& getLocal() {\n"
        "    int x = 10;\n"
        "    return x;\n" // Error: returning reference to local variable
        "}\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot return reference to local variable") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, SoAAddrOfElementFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "@layout(scan)\n"
        "struct Particle {\n"
        "    float x;\n"
        "    float y;\n"
        "};\n"
        "int main() {\n"
        "    Particle particles[10];\n"
        "    Particle& p = particles[0];\n" // Error: cannot take address of SoA element
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot take address of element in Structure-of-Arrays") != std::string::npos);
    return true;
}

// ── v0.3.7 Safety Audit Tests ───────────────────────────────────────────────

TAMARIN_TEST(Sema, RejectStringLiteralModification) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    \"hello\"[0] = 'x';\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot modify string literal") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectConstArrayModification) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    const char s[] = \"immutable\";\n"
        "    s[0] = 'X';\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectFileObjectCopy) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Resource {\n"
        "public:\n"
        "    int handle;\n"
        "    Resource() { this.handle = 1; }\n"
        "    ~Resource() { this.handle = 0; }\n"
        "};\n"
        "int main() {\n"
        "    Resource r1;\n"
        "    Resource r2 = r1;\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot copy resource-owning class") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectFileObjectAssign) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Resource {\n"
        "public:\n"
        "    int handle;\n"
        "    Resource() { this.handle = 1; }\n"
        "    ~Resource() { this.handle = 0; }\n"
        "};\n"
        "int main() {\n"
        "    Resource r1;\n"
        "    Resource r2;\n"
        "    r2 = r1;\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot copy or assign resource-owning class") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectResourceClassPassByValue) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Resource {\n"
        "public:\n"
        "    int handle;\n"
        "    Resource() { this.handle = 1; }\n"
        "    ~Resource() { this.handle = 0; }\n"
        "};\n"
        "void takeResource(Resource r) {\n"
        "}\n"
        "int main() {\n"
        "    Resource r1;\n"
        "    takeResource(r1);\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot pass resource-owning class") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectResourceReturnByValue) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Resource {\n"
        "public:\n"
        "    int handle;\n"
        "    Resource() { this.handle = 1; }\n"
        "    ~Resource() { this.handle = 0; }\n"
        "};\n"
        "Resource makeResource() {\n"
        "    Resource r;\n"
        "    return r;\n"
        "}\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot return resource-owning") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectDerivedResourcePassAndReturnByValue) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Base {\n"
        "public:\n"
        "    ~Base() {}\n"
        "};\n"
        "class Derived : Base {\n"
        "public:\n"
        "    int x;\n"
        "};\n"
        "void takeDerived(Derived d) {}\n"
        "Derived makeDerived() { Derived d; return d; }\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot pass resource-owning") != std::string::npos ||
                errs.str().find("cannot return resource-owning") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectNestedResourcePassAndReturnByValue) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Res {\n"
        "public:\n"
        "    ~Res() {}\n"
        "};\n"
        "struct Container {\n"
        "    Res r;\n"
        "};\n"
        "void takeContainer(Container c) {}\n"
        "Container makeContainer() { Container c; return c; }\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RejectResourceArrayCopyInit) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Res {\n"
        "public:\n"
        "    ~Res() {}\n"
        "};\n"
        "int main() {\n"
        "    Res r1;\n"
        "    Res arr[2] = { r1, r1 };\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("into array element") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectPrintStructOrClass) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Foo { int a; };\n"
        "int main() {\n"
        "    Foo f;\n"
        "    println(f);\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("unsupported argument type for println") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectOpenFileInvalidArgs) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int h1 = openFile(\"test.txt\");\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("openFile() takes exactly 2 arguments") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectReadFileConstBuffer) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    const char buf[10] = \"123456789\";\n"
        "    readFile(\"test.txt\", buf, 10);\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("readFile() buffer cannot be const") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RejectFileReadInvalidHandle) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    char buf[10];\n"
        "    fileRead(\"not_a_handle\", buf, 10);\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("fileRead() handle must be an integer") != std::string::npos);
    return true;
}

// ── v0.4.1 Benchmark & Arithmetic Integrity Tests ───────────────────────────

TAMARIN_TEST(Sema, SignedUnsignedArithmeticPromotion) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int i = 10;\n"
        "    u32 u = 20u32;\n"
        "    u32 res1 = i + u;\n"        // int + u32 -> u32
        "    u32 res2 = u + i;\n"        // u32 + int -> u32 (symmetric)
        "    long l = 100;\n"
        "    long res3 = l + u;\n"       // long (i64) + u32 -> long (i64)
        "    u64 ul = 500u64;\n"
        "    u64 res4 = i + ul;\n"       // int (i32) + u64 -> u64
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    if (!ok) {
        std::cerr << "SignedUnsignedArithmeticPromotion sema error: " << errs.str() << "\n";
    }
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, LargeIntegerLiterals) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    long big = 9876543210123;\n"
        "    long hash = 1469598103934665603;\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());
    return true;
}


TAMARIN_TEST(Sema, DestructorTraversalCycleSafety) {
    sema::TypeContext tc;
    // Construct a type with cyclic field reference to verify cycle detection doesn't loop or throw
    std::vector<sema::StructFieldType> fields;
    sema::StructFieldType f;
    f.name = "selfRef";
    f.type = nullptr; // placeholder
    fields.push_back(f);
    auto structTy = const_cast<sema::Type*>(tc.getStruct("CyclicNode", fields));
    structTy->structFields[0].type = structTy; // cycle!
    // hasNonTrivialDestructor must return true conservatively without hanging
    EXPECT_TRUE(structTy->hasNonTrivialDestructor());
    return true;
}

TAMARIN_TEST(Sema, DestructorIterativeGraphDeepDepths) {
    sema::TypeContext tc;

    // 1. Deep trivial hierarchy at depths 70, 129, 256, 512
    // Must return false without false positives or stack overflow.
    const sema::Type* currTrivial = tc.getI32();
    for (int d = 1; d <= 512; ++d) {
        std::vector<sema::StructFieldType> fields;
        fields.push_back({"val", currTrivial});
        currTrivial = tc.getStruct("TrivialChain_" + std::to_string(d), fields);
        if (d == 70 || d == 129 || d == 256 || d == 512) {
            EXPECT_FALSE(currTrivial->hasNonTrivialDestructor());
        }
    }

    // 2. Deep non-trivial hierarchy at depths 70, 129, 256, 512
    // Leaf has a destructor -> all enclosing parents must return true.
    auto leafWithDtor = const_cast<sema::Type*>(tc.getStruct("ResourceLeaf", {{"val", tc.getI32()}}));
    leafWithDtor->destructor = std::make_unique<sema::DestructorType>();
    EXPECT_TRUE(leafWithDtor->hasNonTrivialDestructor());

    const sema::Type* currResource = leafWithDtor;
    for (int d = 1; d <= 512; ++d) {
        std::vector<sema::StructFieldType> fields;
        fields.push_back({"child", currResource});
        currResource = tc.getStruct("ResourceChain_" + std::to_string(d), fields);
        if (d == 70 || d == 129 || d == 256 || d == 512) {
            EXPECT_TRUE(currResource->hasNonTrivialDestructor());
        }
    }

    return true;
}

TAMARIN_TEST(Sema, ArithmeticPromotionAllCombinations) {
    sema::TypeContext tc;

    std::vector<const sema::Type*> types = {
        tc.getI8(), tc.getI16(), tc.getI32(), tc.getI64(), tc.getIsize(),
        tc.getU8(), tc.getU16(), tc.getU32(), tc.getU64(), tc.getUsize(),
        tc.getF32(), tc.getF64()
    };

    // Verify perfect symmetry for all pairs: getCommonArithmeticType(A, B) == getCommonArithmeticType(B, A)
    for (auto* t1 : types) {
        for (auto* t2 : types) {
            auto* r1 = tc.getCommonArithmeticType(t1, t2);
            auto* r2 = tc.getCommonArithmeticType(t2, t1);
            EXPECT_TRUE(r1 != nullptr);
            EXPECT_TRUE(r2 != nullptr);
            EXPECT_EQ(r1, r2);
        }
    }

    // Specific expected promotion rules:
    EXPECT_EQ(tc.getCommonArithmeticType(tc.getI8(), tc.getU8()), tc.getU8());
    EXPECT_EQ(tc.getCommonArithmeticType(tc.getI16(), tc.getU8()), tc.getI16());
    EXPECT_EQ(tc.getCommonArithmeticType(tc.getI32(), tc.getU32()), tc.getU32());
    EXPECT_EQ(tc.getCommonArithmeticType(tc.getI64(), tc.getU32()), tc.getI64());
    EXPECT_EQ(tc.getCommonArithmeticType(tc.getI64(), tc.getU64()), tc.getU64());
    EXPECT_EQ(tc.getCommonArithmeticType(tc.getIsize(), tc.getUsize()), tc.getUsize());
    EXPECT_EQ(tc.getCommonArithmeticType(tc.getF32(), tc.getI32()), tc.getF32());
    EXPECT_EQ(tc.getCommonArithmeticType(tc.getF32(), tc.getI64()), tc.getF64());
    EXPECT_EQ(tc.getCommonArithmeticType(tc.getF64(), tc.getI32()), tc.getF64());
    EXPECT_EQ(tc.getCommonArithmeticType(tc.getF64(), tc.getF32()), tc.getF64());

    return true;
}

TAMARIN_TEST(Sema, FloatToBitsIntrinsicTypeCheck) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    u64 b1 = __f64_to_bits(1.0);\n"
        "    u64 b2 = __double_to_bits(2.5);\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());

    // Bad argument count
    auto badFile = sm.addSource("bad.tmn",
        "int main() {\n"
        "    u64 b = __f64_to_bits(1.0, 2.0);\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream badErrs;
    DiagnosticEngine badDiag(sm, badErrs);
    lexer::Lexer badLex(sm, badFile, badDiag);
    parser::Parser badParser(badLex, badDiag);
    auto badProg = badParser.parseProgram();
    sema::Sema badSema(badDiag);
    EXPECT_FALSE(badSema.analyze(badProg));
    EXPECT_TRUE(badDiag.hasErrors());

    return true;
}

TAMARIN_TEST(Sema, NoinlineAttributeParsing) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "@noinline int compute(int a) {\n"
        "    return a * 2;\n"
        "}\n"
        "int main() {\n"
        "    return compute(21);\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionValidPasses) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Point {\n"
        "    int x;\n"
        "    int y;\n"
        "};\n"
        "int main() {\n"
        "    region scratch(65536) {\n"
        "        int values[100];\n"
        "        values[0] = 42;\n"
        "        Point pt = (Point){ 1, 2 };\n"
        "        Point pts[10];\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectNegativeOrZeroCapacity) {
    SourceManager sm;
    auto fileId = sm.addSource("test_neg.tmn",
        "int main() {\n"
        "    region r(-1024) {\n"
        "        int a[10];\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();
    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());

    auto fileIdZero = sm.addSource("test_zero.tmn",
        "int main() {\n"
        "    region r(0) {\n"
        "        int a[10];\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errsZero;
    DiagnosticEngine diagZero(sm, errsZero);
    lexer::Lexer lexZero(sm, fileIdZero, diagZero);
    parser::Parser pZero(lexZero, diagZero);
    auto progZero = pZero.parseProgram();
    sema::Sema semaZero(diagZero);
    EXPECT_FALSE(semaZero.analyze(progZero));
    EXPECT_TRUE(diagZero.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectNonConstantCapacity) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int cap = 1024;\n"
        "    region r(cap) {\n"
        "        int a[10];\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionAcceptNonTrivialDestructor) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Resource {\n"
        "    int handle;\n"
        "    ~Resource() {\n"
        "    }\n"
        "};\n"
        "int main() {\n"
        "    region scratch {\n"
        "        Resource r;\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectEscapeReturningView) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int[] escapeRegion() {\n"
        "    region scratch {\n"
        "        int a[10];\n"
        "        return a;\n"
        "    }\n"
        "}\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectAssignToOuterLifetime) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int& outerRef;\n"
        "    region scratch {\n"
        "        int a[10];\n"
        "        outerRef = a[0];\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectGlobalEscape) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int& g_ref;\n"
        "int main() {\n"
        "    region scratch {\n"
        "        int a[10];\n"
        "        g_ref = a[0];\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionAcceptNestedClassWithDestructor) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Resource {\n"
        "    int handle;\n"
        "    ~Resource() {\n"
        "    }\n"
        "};\n"
        "struct Container {\n"
        "    Resource res;\n"
        "};\n"
        "int main() {\n"
        "    region scratch {\n"
        "        Container c;\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectGlobalStorageThroughParamBorrow) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int saved[100];\n"
        "void retain(int values[]) {\n"
        "    saved = values;\n"
        "}\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectMethodReceiverEscapeToGlobal) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Node {\n"
        "    int id;\n"
        "    void escape();\n"
        "};\n"
        "Node& g_node;\n"
        "void Node::escape() {\n"
        "    g_node = this;\n"
        "}\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectMethodReturningRegionFieldEscapingCaller) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Buffer {\n"
        "    int data[];\n"
        "    int[] getData() {\n"
        "        return this.data;\n"
        "    }\n"
        "};\n"
        "int main() {\n"
        "    int outerSlice[];\n"
        "    region scratch {\n"
        "        int localArr[10];\n"
        "        Buffer b = (Buffer){ localArr };\n"
        "        outerSlice = b.getData();\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectCompoundInitEscapingRegion) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct SliceRef {\n"
        "    int slice[];\n"
        "};\n"
        "int main() {\n"
        "    SliceRef outerRef;\n"
        "    region scratch {\n"
        "        int a[10];\n"
        "        outerRef = (SliceRef){ a };\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectNestedAggregateViewEscapingRegion) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Inner {\n"
        "    int view[];\n"
        "};\n"
        "struct Outer {\n"
        "    Inner inner;\n"
        "};\n"
        "int main() {\n"
        "    int escaped[];\n"
        "    region scratch {\n"
        "        int buf[20];\n"
        "        Outer o = (Outer){ (Inner){ buf } };\n"
        "        escaped = o.inner.view;\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectFieldAssignToOuterObject) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Holder {\n"
        "    int view[];\n"
        "};\n"
        "int main() {\n"
        "    Holder h;\n"
        "    region scratch {\n"
        "        int buf[10];\n"
        "        h.view = buf;\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectAliasEscapingToOuterScope) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    int outerView[];\n"
        "    region scratch {\n"
        "        int a[10];\n"
        "        int aliasView[] = a;\n"
        "        outerView = aliasView;\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectExternalCallWithEscapingView) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "void externalRetain(int view[]);\n"
        "int main() {\n"
        "    region scratch {\n"
        "        int a[10];\n"
        "        externalRetain(a);\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionAcceptSafeHelperParamBorrowing) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int sum(int values[]) {\n"
        "    int total = 0;\n"
        "    for (int i = 0; i < len(values); i++) {\n"
        "        total += values[i];\n"
        "    }\n"
        "    return total;\n"
        "}\n"
        "int main() {\n"
        "    int res = 0;\n"
        "    region scratch {\n"
        "        int a[5];\n"
        "        res = sum(a);\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionAcceptMethodReturningReceiverViewWithinRegion) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Slice {\n"
        "    int data[];\n"
        "    int[] getView() {\n"
        "        return this.data;\n"
        "    }\n"
        "};\n"
        "int main() {\n"
        "    region scratch {\n"
        "        int buf[10];\n"
        "        Slice s = (Slice){ buf };\n"
        "        int localView[] = s.getView();\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectSoAArrayInRegion) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "@layout(scan)\n"
        "struct Particle {\n"
        "    int x;\n"
        "    int y;\n"
        "};\n"
        "int main() {\n"
        "    region scratch {\n"
        "        Particle particles[100];\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("@layout(scan)") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RegionRejectArraySizeMultiplicationOverflow) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    region scratch {\n"
        "        int huge[1000000000000000000];\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("overflow") != std::string::npos ||
                 errs.str().find("exceeds") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, RegionRejectInvalidCapacityExpressions) {
    // Non-constant
    {
        SourceManager sm;
        auto fileId = sm.addSource("test.tmn",
            "int main() {\n"
            "    int dyn = 100;\n"
            "    region r(dyn) {}\n"
            "    return 0;\n"
            "}\n");
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();
        sema::Sema sema(diag);
        EXPECT_FALSE(sema.analyze(prog));
        EXPECT_TRUE(diag.hasErrors());
    }
    // Negative capacity
    {
        SourceManager sm;
        auto fileId = sm.addSource("test.tmn",
            "int main() {\n"
            "    region r(-1024) {}\n"
            "    return 0;\n"
            "}\n");
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();
        sema::Sema sema(diag);
        EXPECT_FALSE(sema.analyze(prog));
        EXPECT_TRUE(diag.hasErrors());
    }
    // Zero capacity
    {
        SourceManager sm;
        auto fileId = sm.addSource("test.tmn",
            "int main() {\n"
            "    region r(0) {}\n"
            "    return 0;\n"
            "}\n");
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();
        sema::Sema sema(diag);
        EXPECT_FALSE(sema.analyze(prog));
        EXPECT_TRUE(diag.hasErrors());
    }
    return true;
}

TAMARIN_TEST(Sema, RegionAcceptConstantCapacityExpressions) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    region r(1024 * 1024) {\n"
        "        int buf[10];\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectParamBorrowForwardedToUnknownExternal) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "void externalRetain(int values[]);\n"
        "void forward(int values[]) {\n"
        "    externalRetain(values);\n"
        "}\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectMethodReceiverForwardedToUnknownExternal) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Node {\n"
        "public:\n"
        "    int val;\n"
        "    void forward() {\n"
        "        externalStore(*this);\n"
        "    }\n"
        "};\n"
        "void externalStore(Node& node);\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectTransitiveExternalForwarding) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "void externalRetain(int values[]);\n"
        "void forward(int values[]) {\n"
        "    externalRetain(values);\n"
        "}\n"
        "int main() {\n"
        "    region scratch {\n"
        "        int data[100];\n"
        "        forward(data);\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionAcceptSafeHelperParamBorrowingChain) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int step3(int v[]) {\n"
        "    return len(v);\n"
        "}\n"
        "int step2(int v[]) {\n"
        "    return step3(v);\n"
        "}\n"
        "int step1(int v[]) {\n"
        "    return step2(v);\n"
        "}\n"
        "int main() {\n"
        "    region scratch {\n"
        "        int buf[50];\n"
        "        int l = step1(buf);\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionAcceptMethodReceiverForwardedThroughHelper) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Item {\n"
        "public:\n"
        "    int id;\n"
        "    int getId() {\n"
        "        return id;\n"
        "    }\n"
        "    int compute() {\n"
        "        return getId();\n"
        "    }\n"
        "};\n"
        "int main() {\n"
        "    region scratch {\n"
        "        Item item;\n"
        "        int res = item.compute();\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionAcceptRecursiveHelperBorrowing) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int sumRange(int values[], int idx, int count) {\n"
        "    if (idx >= count) {\n"
        "        return 0;\n"
        "    }\n"
        "    return values[idx] + sumRange(values, idx + 1, count);\n"
        "}\n"
        "int main() {\n"
        "    region scratch {\n"
        "        int nums[5];\n"
        "        int s = sumRange(nums, 0, 5);\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionShadowingRestoresOuterLocalRegionProvenance) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int[] leak(int& p) {\n"
        "    region scratch {\n"
        "        int values[10];\n"
        "        {\n"
        "            int& values = p;\n"
        "        }\n"
        "        return values;\n"
        "    }\n"
        "}\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionShadowingRestoresOuterParamBorrowProvenance) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int saved[100];\n"
        "void test(int values[]) {\n"
        "    {\n"
        "        int values = 42;\n"
        "    }\n"
        "    saved = values;\n"
        "}\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionNestedScopeShadowingMultiLevel) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int[] multiLevel(int& a, int& b) {\n"
        "    region scratch {\n"
        "        int values[10];\n"
        "        {\n"
        "            int& values = a;\n"
        "            {\n"
        "                int& values = b;\n"
        "            }\n"
        "        }\n"
        "        return values;\n"
        "    }\n"
        "}\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionAggregateFieldBorrowReturnPropagation) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Holder {\n"
        "    int view[];\n"
        "};\n"
        "Holder wrap(int values[]) {\n"
        "    Holder h;\n"
        "    h.view = values;\n"
        "    return h;\n"
        "}\n"
        "Holder g_h;\n"
        "int main() {\n"
        "    region scratch {\n"
        "        int data[10];\n"
        "        g_h = wrap(data);\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionRejectReturningAggregateWithLocalRegionField) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Holder {\n"
        "    int view[];\n"
        "};\n"
        "Holder leak() {\n"
        "    region scratch {\n"
        "        int data[10];\n"
        "        Holder h;\n"
        "        h.view = data;\n"
        "        return h;\n"
        "    }\n"
        "}\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionMethodReturningAggregateWithReceiverView) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Holder {\n"
        "    int view[];\n"
        "};\n"
        "class Owner {\n"
        "public:\n"
        "    int data[50];\n"
        "    Holder getHolder() {\n"
        "        Holder h;\n"
        "        h.view = data;\n"
        "        return h;\n"
        "    }\n"
        "};\n"
        "Holder g_holder;\n"
        "int main() {\n"
        "    region scratch {\n"
        "        Owner o;\n"
        "        g_holder = o.getHolder();\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionFixedSizeArrayFieldViewDecayProvenance) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "class Buffer {\n"
        "public:\n"
        "    int values[100];\n"
        "    int[] view() {\n"
        "        return values;\n"
        "    }\n"
        "};\n"
        "int g_saved[100];\n"
        "int main() {\n"
        "    region scratch {\n"
        "        Buffer b;\n"
        "        g_saved = b.view();\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionNestedFieldPathAssignmentEscapeRejection) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Inner {\n"
        "    int view[];\n"
        "};\n"
        "struct Outer {\n"
        "    Inner inner;\n"
        "};\n"
        "Outer g_outer;\n"
        "int main() {\n"
        "    region scratch {\n"
        "        int data[20];\n"
        "        Outer local_outer;\n"
        "        local_outer.inner.view = data;\n"
        "        g_outer = local_outer;\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionCrossModuleGlobalHolderEscapeRejection) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Holder {\n"
        "    int view[];\n"
        "};\n"
        "Holder globalHolder;\n"
        "void save(int values[]) {\n"
        "    globalHolder.view = values;\n"
        "}\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_FALSE(sema.analyze(prog));
    EXPECT_TRUE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, RegionDeepCanContainBorrowCycleSafety) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Node {\n"
        "    int val;\n"
        "    Node& next;\n"
        "};\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    return true;
}

TAMARIN_TEST(Sema, RegionConstantExpressionArrayBoundsSema) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    region scratch {\n"
        "        int a[4 * 1024];\n"
        "        int b[1 << 14];\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, DiamondTypeGraphSharedBorrowDetection) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct SharedBorrow {\n"
        "    int& ref;\n"
        "};\n"
        "struct Left {\n"
        "    SharedBorrow s;\n"
        "};\n"
        "struct Right {\n"
        "    SharedBorrow s;\n"
        "};\n"
        "struct Diamond {\n"
        "    Left l;\n"
        "    Right r;\n"
        "};\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    auto diamondTy = sema.context().findRecord("Diamond");
    EXPECT_TRUE(diamondTy != nullptr);
    EXPECT_TRUE(diamondTy->canContainBorrow());
    return true;
}

TAMARIN_TEST(Sema, DiamondTypeGraphSharedTrivialBorrowFree) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct SharedTrivial {\n"
        "    int x;\n"
        "    float y;\n"
        "};\n"
        "struct Left {\n"
        "    SharedTrivial s;\n"
        "};\n"
        "struct Right {\n"
        "    SharedTrivial s;\n"
        "};\n"
        "struct Diamond {\n"
        "    Left l;\n"
        "    Right r;\n"
        "};\n"
        "int main() {\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    auto diamondTy = sema.context().findRecord("Diamond");
    EXPECT_TRUE(diamondTy != nullptr);
    EXPECT_FALSE(diamondTy->canContainBorrow());
    return true;
}

TAMARIN_TEST(Sema, DeepNestedTypeGraphBorrowDetection) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct L0 { int& ref; };\n"
        "struct L1 { L0 n; };\n"
        "struct L2 { L1 n; };\n"
        "struct L3 { L2 n; };\n"
        "struct L4 { L3 n; };\n"
        "struct L5 { L4 n; };\n"
        "struct L6 { L5 n; };\n"
        "struct L7 { L6 n; };\n"
        "struct L8 { L7 n; };\n"
        "struct L9 { L8 n; };\n"
        "struct L10 { L9 n; };\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    auto topTy = sema.context().findRecord("L10");
    EXPECT_TRUE(topTy != nullptr);
    EXPECT_TRUE(topTy->canContainBorrow());
    return true;
}

TAMARIN_TEST(Sema, DeepNestedTypeGraphTrivialBorrowFree) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct L0 { int x; };\n"
        "struct L1 { L0 n; };\n"
        "struct L2 { L1 n; };\n"
        "struct L3 { L2 n; };\n"
        "struct L4 { L3 n; };\n"
        "struct L5 { L4 n; };\n"
        "struct L6 { L5 n; };\n"
        "struct L7 { L6 n; };\n"
        "struct L8 { L7 n; };\n"
        "struct L9 { L8 n; };\n"
        "struct L10 { L9 n; };\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    auto topTy = sema.context().findRecord("L10");
    EXPECT_TRUE(topTy != nullptr);
    EXPECT_FALSE(topTy->canContainBorrow());
    return true;
}

TAMARIN_TEST(Sema, SlabValidOperationsAndMethods) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "int main() {\n"
        "    Slab<int> s(64);\n"
        "    Handle<int> h = s.insert(10);\n"
        "    bool v = s.is_valid(h);\n"
        "    bool hv = h.is_valid();\n"
        "    int slot = h.slot();\n"
        "    int gen = h.generation();\n"
        "    long count = s.count();\n"
        "    long cap = s.capacity();\n"
        "    int val = s[h];\n"
        "    s[h] = 20;\n"
        "    int outVal = 0;\n"
        "    bool ok = s.try_get(h, outVal);\n"
        "    bool rmOk = s.remove(h);\n"
        "    s.clear();\n"
        "    return 0;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    if (!ok) {
        std::cerr << "Sema errors: " << errs.str() << "\n";
    }
    EXPECT_TRUE(ok);
    return true;
}

TAMARIN_TEST(Sema, SlabTypeMismatchRejections) {
    // 1. Insert wrong type into slab
    {
        SourceManager sm;
        auto fileId = sm.addSource("test.tmn",
            "int main() {\n"
            "    Slab<int> s(64);\n"
            "    s.insert(3.14);\n"
            "    return 0;\n"
            "}\n");
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();

        sema::Sema sema(diag);
        EXPECT_FALSE(sema.analyze(prog));
        EXPECT_TRUE(errs.str().find("cannot insert element of type") != std::string::npos);
    }

    // 2. Mismatched handle lookup
    {
        SourceManager sm;
        auto fileId = sm.addSource("test.tmn",
            "struct Point { int x; int y; };\n"
            "int main() {\n"
            "    Slab<int> s1(64);\n"
            "    Slab<Point> s2(64);\n"
            "    Point pt = (Point){ 1, 2 };\n"
            "    Handle<Point> hp = s2.insert(pt);\n"
            "    int val = s1.get(hp);\n"
            "    return 0;\n"
            "}\n");
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();

        sema::Sema sema(diag);
        EXPECT_FALSE(sema.analyze(prog));
        EXPECT_TRUE(errs.str().find("handle type mismatch") != std::string::npos);
    }

    return true;
}

TAMARIN_TEST(Sema, EnumAndPatternMatchExhaustiveness) {
    // 1. Valid exhaustive match passes
    {
        SourceManager sm;
        auto fileId = sm.addSource("test.tmn",
            "enum Color {\n"
            "    Red,\n"
            "    Green,\n"
            "    Blue\n"
            "};\n"
            "int toCode(Color c) {\n"
            "    match (c) {\n"
            "        Color::Red => { return 1; }\n"
            "        Color::Green => { return 2; }\n"
            "        Color::Blue => { return 3; }\n"
            "    }\n"
            "    return 0;\n"
            "}\n"
            "int main() {\n"
            "    Color c = Color::Red;\n"
            "    return toCode(c);\n"
            "}\n");
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();

        sema::Sema sema(diag);
        bool ok = sema.analyze(prog);
        if (!ok) {
            std::cout << "SEMA ERROR: " << errs.str() << "\n";
        }
        EXPECT_TRUE(ok);
        EXPECT_FALSE(diag.hasErrors());
    }

    // 2. Non-exhaustive match without catch-all fails
    {
        SourceManager sm;
        auto fileId = sm.addSource("test.tmn",
            "enum Color {\n"
            "    Red,\n"
            "    Green,\n"
            "    Blue\n"
            "};\n"
            "int toCode(Color c) {\n"
            "    match (c) {\n"
            "        Color::Red => { return 1; }\n"
            "        Color::Green => { return 2; }\n"
            "    }\n"
            "    return 0;\n"
            "}\n"
            "int main() {\n"
            "    return 0;\n"
            "}\n");
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();

        sema::Sema sema(diag);
        EXPECT_FALSE(sema.analyze(prog));
        EXPECT_TRUE(diag.hasErrors());
        EXPECT_TRUE(errs.str().find("non-exhaustive patterns in match: missing variant 'Blue'") != std::string::npos);
    }

    // 3. Option with Some / None and ? operator
    {
        SourceManager sm;
        auto fileId = sm.addSource("test.tmn",
            "Option<int> maybeVal(bool flag) {\n"
            "    if (flag) {\n"
            "        return Option::Some(100);\n"
            "    }\n"
            "    return Option::None;\n"
            "}\n"
            "int main() {\n"
            "    Option<int> opt = maybeVal(true);\n"
            "    int res = match (opt) {\n"
            "        Option::Some(x) => x,\n"
            "        _ => 0,\n"
            "    };\n"
            "    return res;\n"
            "}\n");
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();

        sema::Sema sema(diag);
        bool ok = sema.analyze(prog);
        if (!ok) {
            std::cout << "SEMA ERROR: " << errs.str() << "\n";
        }
        EXPECT_TRUE(ok);
        EXPECT_FALSE(diag.hasErrors());
    }

    return true;
}

TAMARIN_TEST(Sema, GenericStructInstantiation) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "struct Pair<T, U> {\n"
        "    T first;\n"
        "    U second;\n"
        "};\n"
        "int main() {\n"
        "    Pair<int, double> p;\n"
        "    p.first = 42;\n"
        "    p.second = 3.14;\n"
        "    return p.first;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    if (!ok) {
        std::cout << "SEMA ERROR: " << errs.str() << "\n";
    }
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());

    return true;
}

TAMARIN_TEST(Sema, GenericFunctionExplicitAndInferred) {
    SourceManager sm;
    auto fileId = sm.addSource("test.tmn",
        "T identity<T>(T val) {\n"
        "    return val;\n"
        "}\n"
        "int main() {\n"
        "    int a = identity<int>(10);\n"
        "    int b = identity(20);\n"
        "    return a + b;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    if (!ok) {
        std::cout << "SEMA ERROR: " << errs.str() << "\n";
    }
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());

    return true;
}

TAMARIN_TEST(Sema, TraitBoundValidation) {
    // 1. Valid implementation satisfies bound
    {
        SourceManager sm;
        auto fileId = sm.addSource("test.tmn",
            "trait Printable {\n"
            "    void print();\n"
            "}\n"
            "struct Point {\n"
            "    int x;\n"
            "    int y;\n"
            "};\n"
            "impl Printable for Point {\n"
            "    void print() {\n"
            "        println(this.x);\n"
            "    }\n"
            "}\n"
            "void display<T>(T item) where T: Printable {\n"
            "    item.print();\n"
            "}\n"
            "int main() {\n"
            "    Point pt;\n"
            "    pt.x = 10;\n"
            "    pt.y = 20;\n"
            "    display(pt);\n"
            "    return 0;\n"
            "}\n");
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();

        sema::Sema sema(diag);
        bool ok = sema.analyze(prog);
        if (!ok) {
            std::cout << "SEMA ERROR: " << errs.str() << "\n";
        }
        EXPECT_TRUE(ok);
        EXPECT_FALSE(diag.hasErrors());
    }

    // 2. Missing implementation rejected by trait bound
    {
        SourceManager sm;
        auto fileId = sm.addSource("test.tmn",
            "trait Printable {\n"
            "    void print();\n"
            "}\n"
            "struct NotPrintable {\n"
            "    int x;\n"
            "};\n"
            "void display<T>(T item) where T: Printable {\n"
            "    item.print();\n"
            "}\n"
            "int main() {\n"
            "    NotPrintable np;\n"
            "    display(np);\n"
            "    return 0;\n"
            "}\n");
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();

        sema::Sema sema(diag);
        bool ok = sema.analyze(prog);
        EXPECT_FALSE(ok);
        EXPECT_TRUE(diag.hasErrors());
        EXPECT_TRUE(errs.str().find("does not satisfy trait bound 'Printable'") != std::string::npos);
    }

    return true;
}

TAMARIN_TEST(Sema, SelectStatementTypeChecking) {
    SourceManager sm;
    auto fileId = sm.addSource("select_sema.tmn",
        "int main() {\n"
        "    int res = 0;\n"
        "    bool ready = true;\n"
        "    select {\n"
        "        case ready:\n"
        "            res = 42;\n"
        "        default:\n"
        "            res = 0;\n"
        "    }\n"
        "    return res;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    if (!ok) std::cerr << "Sema error: " << errs.str() << "\n";
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, AsyncRejectAwaitNonTask) {
    SourceManager sm;
    auto fileId = sm.addSource("test_await_non_task.tm",
        "int main() {\n"
        "    int x = 42;\n"
        "    int y = await x;\n"
        "    return y;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("cannot await non-task type 'int'") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, AsyncRejectCAbiExport) {
    SourceManager sm;
    auto fileId = sm.addSource("test_async_export.tm",
        "@export\n"
        "async int foo() {\n"
        "    return 1;\n"
        "}\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("async function 'foo' cannot have C linkage or be exported directly across C ABI boundary") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, AsyncRejectTaskCAbiExport) {
    SourceManager sm;
    auto fileId = sm.addSource("test_task_export.tm",
        "@export\n"
        "int bar(Task<int> t) {\n"
        "    return 0;\n"
        "}\n"
        "int main() { return 0; }\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("task type 'Task<int>' cannot cross C ABI boundaries directly") != std::string::npos);
    return true;
}

TAMARIN_TEST(Sema, CfgPruningValidProgram) {
    SourceManager sm;
    auto fileId = sm.addSource("test_cfg_valid.tam",
        "@cfg(target_os = \"windows\")\n"
        "int getCode() { return 100; }\n"
        "\n"
        "@cfg(target_os = \"linux\")\n"
        "int getCode() { return 200; }\n"
        "\n"
        "int main() {\n"
        "    return getCode() - 100;\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    p.setTargetTriple(target::TargetTriple::parse("x86_64-pc-windows-msvc"));
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    sema.setTargetTriple(target::TargetTriple::parse("x86_64-pc-windows-msvc"));
    bool ok = sema.analyze(prog);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(diag.hasErrors());
    return true;
}

TAMARIN_TEST(Sema, CfgCallingInactiveFunctionFails) {
    SourceManager sm;
    auto fileId = sm.addSource("test_cfg_inactive.tam",
        "@cfg(target_os = \"linux\")\n"
        "int linuxOnly() { return 42; }\n"
        "\n"
        "int main() {\n"
        "    return linuxOnly();\n"
        "}\n");
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    p.setTargetTriple(target::TargetTriple::parse("x86_64-pc-windows-msvc"));
    auto prog = p.parseProgram();

    sema::Sema sema(diag);
    sema.setTargetTriple(target::TargetTriple::parse("x86_64-pc-windows-msvc"));
    bool ok = sema.analyze(prog);
    EXPECT_FALSE(ok);
    EXPECT_TRUE(diag.hasErrors());
    EXPECT_TRUE(errs.str().find("undeclared function 'linuxOnly'") != std::string::npos);
    return true;
}

namespace {

bool expectSemaOk(const std::string& src, const char* file = __FILE__, int line = __LINE__) {
    SourceManager sm;
    auto fileId = sm.addSource("audit_sema.tmn", src);
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();
    if (diag.hasErrors()) {
        std::cerr << "Parse error at " << file << ":" << line << ":\n" << errs.str() << "\n";
        return false;
    }
    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    if (!ok || diag.hasErrors()) {
        std::cerr << "Unexpected Sema error at " << file << ":" << line << ":\n" << errs.str() << "\n";
        return false;
    }
    return true;
}

bool expectSemaRejects(const std::string& src, const std::string& expectedSubstr,
                       const char* file = __FILE__, int line = __LINE__) {
    SourceManager sm;
    auto fileId = sm.addSource("audit_sema.tmn", src);
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();
    if (diag.hasErrors()) {
        std::cerr << "Parse error (must not pass via parse failure) at " << file << ":" << line << ":\n"
                  << errs.str() << "\n";
        return false;
    }
    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    if (ok || !diag.hasErrors()) {
        std::cerr << "Expected Sema error containing '" << expectedSubstr << "' at "
                  << file << ":" << line << ", but analysis succeeded\n";
        return false;
    }
    if (!expectedSubstr.empty() && errs.str().find(expectedSubstr) == std::string::npos) {
        std::cerr << "Expected Sema diagnostic '" << expectedSubstr << "' at " << file << ":" << line
                  << ", got:\n" << errs.str() << "\n";
        return false;
    }
    return true;
}

bool expectSemaPasses(const std::string& src,
                      const char* file = __FILE__, int line = __LINE__) {
    SourceManager sm;
    auto fileId = sm.addSource("audit_sema.tmn", src);
    std::ostringstream errs;
    DiagnosticEngine diag(sm, errs);
    lexer::Lexer lex(sm, fileId, diag);
    parser::Parser p(lex, diag);
    auto prog = p.parseProgram();
    if (diag.hasErrors()) {
        std::cerr << "Parse error at " << file << ":" << line << ":\n"
                  << errs.str() << "\n";
        return false;
    }
    sema::Sema sema(diag);
    bool ok = sema.analyze(prog);
    if (!ok || diag.hasErrors()) {
        std::cerr << "Expected Sema success at " << file << ":" << line << ", got:\n"
                  << errs.str() << "\n";
        return false;
    }
    return true;
}

} // namespace

// ============================================================================
// SEMA-001 .. SEMA-040 Audit Regression Tests
// ============================================================================

TAMARIN_TEST(Sema, Audit_PointerEscapeAndLifetime) {
    // SEMA-001: By-value parameter pointer escape rejected
    EXPECT_TRUE(expectSemaRejects(
        "struct Pair { int a; int b; }\n"
        "int* leakParam(Pair p) {\n"
        "    return &p.a;\n"
        "}\n"
        "int main() { return 0; }\n",
        "cannot return pointer or reference"));

    // SEMA-002: Stack array slice escape rejected
    EXPECT_TRUE(expectSemaRejects(
        "int[] leakSlice() {\n"
        "    int arr[4] = {1, 2, 3, 4};\n"
        "    int s[] = arr;\n"
        "    return s;\n"
        "}\n"
        "int main() { return 0; }\n",
        "cannot return"));

    // SEMA-003: Pointer arithmetic escape rejected
    EXPECT_TRUE(expectSemaRejects(
        "int* leakPtrArith() {\n"
        "    int arr[4] = {1, 2, 3, 4};\n"
        "    return &arr[0] + 1;\n"
        "}\n"
        "int main() { return 0; }\n",
        "cannot return pointer or reference"));

    // SEMA-004: Out-parameter double-pointer alias escape rejected
    EXPECT_TRUE(expectSemaRejects(
        "void leakOut(int** out) {\n"
        "    int secret = 77;\n"
        "    int** pp = out;\n"
        "    *pp = &secret;\n"
        "}\n"
        "int main() { return 0; }\n",
        "outer storage"));

    // SEMA-006: Closure capturing local stored in returned struct rejected
    EXPECT_TRUE(expectSemaRejects(
        "struct Holder { fn(int) -> int cb; }\n"
        "Holder makeHolder() {\n"
        "    int x = 10;\n"
        "    Holder h = (Holder){ (int y) => x + y };\n"
        "    return h;\n"
        "}\n"
        "int main() { return 0; }\n",
        "cannot return struct containing pointer or reference"));

    // SEMA-007: Option::Some(&local) escape & async local pointer escape rejected
    EXPECT_TRUE(expectSemaRejects(
        "Option<int*> leakOpt() {\n"
        "    int local = 5;\n"
        "    return Option::Some(&local);\n"
        "}\n"
        "int main() { return 0; }\n",
        "cannot return"));
    EXPECT_TRUE(expectSemaRejects(
        "async int* leakAsync() {\n"
        "    int local = 5;\n"
        "    return &local;\n"
        "}\n"
        "int main() { return 0; }\n",
        "cannot return"));

    return true;
}

TAMARIN_TEST(Sema, Audit_GenericsAndMangling) {
    // SEMA-005: Generic call double mutable borrow rejected
    EXPECT_TRUE(expectSemaRejects(
        "void swapVals<T>(T* a, T* b) { T tmp = *a; *a = *b; *b = tmp; }\n"
        "int main() {\n"
        "    int x = 1;\n"
        "    swapVals<int>(&x, &x);\n"
        "    return 0;\n"
        "}\n",
        "cannot borrow 'x' as mutable more than once"));

    // SEMA-005: Generic async function properly wraps return as Task<T>
    EXPECT_TRUE(expectSemaOk(
        "async T identityAsync<T>(T v) {\n"
        "    return v;\n"
        "}\n"
        "async int runAsync() {\n"
        "    Task<int> t = identityAsync<int>(42);\n"
        "    return await t;\n"
        "}\n"
        "int main() { return 0; }\n"));

    // SEMA-022: Pointer vs slice generic mangling distinctness
    EXPECT_TRUE(expectSemaOk(
        "struct Box<T> { T item; }\n"
        "int main() {\n"
        "    int x = 10;\n"
        "    int arr[2] = {1, 2};\n"
        "    int sl[] = arr;\n"
        "    Box<int*> bp = (Box<int*>){ &x };\n"
        "    Box<int[]> bs = (Box<int[]>){ sl };\n"
        "    return *bp.item + bs.item[0];\n"
        "}\n"));

    // SEMA-023: Unbounded generic recursion capped cleanly without stack overflow
    EXPECT_TRUE(expectSemaRejects(
        "struct Inf<T> { Inf<T*> next; }\n"
        "int main() {\n"
        "    Inf<int> a;\n"
        "    return 0;\n"
        "}\n",
        "instantiation depth"));

    return true;
}

TAMARIN_TEST(Sema, Audit_TypesCastsAndConstSafety) {
    // SEMA-008: Option<int> must not convert to Option<int*>
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    Option<int> a = Option::Some(1);\n"
        "    Option<int*> b = a;\n"
        "    return 0;\n"
        "}\n",
        "cannot initialize"));

    // SEMA-008: Result<int, int> must not convert to Result<int, float>
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    Result<int, int> r1 = Result::Ok(1);\n"
        "    Result<int, float> r2 = r1;\n"
        "    return 0;\n"
        "}\n",
        "cannot initialize"));

    // SEMA-009: Reject *void -> T* type punning and invalid non-scalar casts
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    long fake = 42;\n"
        "    int** p = (int**)((void*)&fake);\n"
        "    return 0;\n"
        "}\n",
        "pointer type punning"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    Handle<int> h = (Handle<int>)123;\n"
        "    return 0;\n"
        "}\n",
        "cannot cast"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int[] s = (int[])123;\n"
        "    return 0;\n"
        "}\n",
        "cannot cast"));

    // SEMA-009: Preserve valid non-const *T -> *void and scalar -> SIMD splat casts
    EXPECT_TRUE(expectSemaOk(
        "int main() {\n"
        "    int x = 1;\n"
        "    void* vp = (void*)&x;\n"
        "    float4 vec = (float4)1.5f;\n"
        "    return 0;\n"
        "}\n"));

    // SEMA-010: Reject const laundering & mutations through const bindings
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    const int c = 10;\n"
        "    int* p = (int*)&c;\n"
        "    *p = 20;\n"
        "    return c;\n"
        "}\n",
        "const"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    const int x = 5;\n"
        "    const int* cp = &x;\n"
        "    int* mp = &(*cp);\n"
        "    return *mp;\n"
        "}\n",
        "const"));
    EXPECT_TRUE(expectSemaRejects(
        "struct Counter {\n"
        "    int val;\n"
        "    void bump() { this.val += 1; }\n"
        "}\n"
        "int main() {\n"
        "    const Counter c = (Counter){ 1 };\n"
        "    c.bump();\n"
        "    return 0;\n"
        "}\n",
        "const"));
    EXPECT_TRUE(expectSemaRejects(
        "void mutRef(int& r) { r = 9; }\n"
        "int main() {\n"
        "    const int x = 1;\n"
        "    mutRef(x);\n"
        "    return 0;\n"
        "}\n",
        "const"));

    return true;
}

TAMARIN_TEST(Sema, Audit_MovesFFIAndConcurrency) {
    // SEMA-011: Moving outer resource conditionally inside while loop rejected
    EXPECT_TRUE(expectSemaRejects(
        "class Res {\n"
        "    int h;\n"
        "public:\n"
        "    Res() { this.h = 1; }\n"
        "    ~Res() { this.h = 0; }\n"
        "};\n"
        "void consume(Res r) {}\n"
        "int main() {\n"
        "    Res outer;\n"
        "    int i = 0;\n"
        "    while (i < 2) {\n"
        "        if (i == 1) { consume(move(outer)); }\n"
        "        i += 1;\n"
        "    }\n"
        "    return 0;\n"
        "}\n",
        "loop"));

    // SEMA-012: move(ref) rejected
    EXPECT_TRUE(expectSemaRejects(
        "class Res {\n"
        "    int h;\n"
        "public:\n"
        "    Res() { this.h = 1; }\n"
        "    ~Res() { this.h = 0; }\n"
        "};\n"
        "void badMove(Res& r) {\n"
        "    Res taken = move(r);\n"
        "}\n"
        "int main() { return 0; }\n",
        "reference"));

    // SEMA-012: Struct containing Slab<int> requires explicit move on copy
    EXPECT_TRUE(expectSemaRejects(
        "struct Pool {\n"
        "    Slab<int> items;\n"
        "}\n"
        "void sink(Pool p) {}\n"
        "void copyPool(Pool p) {\n"
        "    sink(p);\n"
        "}\n"
        "int main() { return 0; }\n",
        "cannot pass resource-owning type 'Pool'"));

    // SEMA-013: Reject __builtin_free on stack array and __builtin_memset on string literal
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int arr[4] = {1, 2, 3, 4};\n"
        "    unsafe { __builtin_free((void*)&arr[0]); }\n"
        "    return 0;\n"
        "}\n",
        "stack"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    __builtin_memset(\"abc\", 0, 0, 3);\n"
        "    return 0;\n"
        "}\n",
        "string literal"));

    // Reject unchecked and manual-allocation built-ins outside unsafe context
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int arr[4] = {1, 2, 3, 4};\n"
        "    return __builtin_get_unchecked<int>(arr, 0);\n"
        "}\n",
        "unsafe"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int arr[4] = {1, 2, 3, 4};\n"
        "    __builtin_set_unchecked<int>(arr, 0, 9);\n"
        "    return 0;\n"
        "}\n",
        "unsafe"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int buf[] = __builtin_alloc<int>(4);\n"
        "    return buf.len;\n"
        "}\n",
        "unsafe"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int buf[];\n"
        "    unsafe { buf = __builtin_alloc<int>(4); }\n"
        "    __builtin_free(buf);\n"
        "    return 0;\n"
        "}\n",
        "unsafe"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int buf[];\n"
        "    unsafe { buf = __builtin_alloc<int>(4); }\n"
        "    buf = __builtin_realloc<int>(buf, 8);\n"
        "    return 0;\n"
        "}\n",
        "unsafe"));
    // Reject calling unsafe function or method outside unsafe
    EXPECT_TRUE(expectSemaRejects(
        "unsafe int peek0(int a[]) { return __builtin_get_unchecked<int>(a, 0); }\n"
        "int main() {\n"
        "    int a[2] = {1, 2};\n"
        "    return peek0(a);\n"
        "}\n",
        "unsafe"));
    EXPECT_TRUE(expectSemaRejects(
        "struct Raw {\n"
        "    int data[2];\n"
        "    unsafe int read0() { return __builtin_get_unchecked<int>(this.data, 0); }\n"
        "};\n"
        "int main() {\n"
        "    Raw r;\n"
        "    r.data[0] = 5;\n"
        "    return r.read0();\n"
        "}\n",
        "unsafe"));
    // Reject smuggling unsafe capability into a lambda created inside unsafe
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int a[2] = {1, 2};\n"
        "    unsafe {\n"
        "        auto f = () => __builtin_get_unchecked<int>(a, 0);\n"
        "        return f();\n"
        "    }\n"
        "}\n",
        "unsafe"));
    // Reject referencing unsafe function pointer outside unsafe
    EXPECT_TRUE(expectSemaRejects(
        "unsafe int danger(int x) { return x; }\n"
        "int main() {\n"
        "    auto fp = danger;\n"
        "    return fp(1);\n"
        "}\n",
        "unsafe"));
    // Data-race checks remain enforced even inside unsafe
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int a[8] = {0, 0, 0, 0, 0, 0, 0, 0};\n"
        "    unsafe {\n"
        "        parallel for (int i = 0; i < 8; ++i) {\n"
        "            __builtin_set_unchecked<int>(a, i, i);\n"
        "        }\n"
        "    }\n"
        "    return 0;\n"
        "}\n",
        "data-race"));
    // Safe bounds-checked memory ops do NOT require unsafe
    EXPECT_TRUE(expectSemaOk(
        "int main() {\n"
        "    int a[4] = {1, 2, 3, 4};\n"
        "    int b[4];\n"
        "    __builtin_memset<int>(b, 0, 0, 4);\n"
        "    __builtin_memcpy<int>(b, 0, a, 0, 4);\n"
        "    __builtin_memmove<int>(b, 0, b, 0, 4);\n"
        "    return b[3];\n"
        "}\n"));
    // Explicit unsafe block and unsafe function/method calls accepted
    EXPECT_TRUE(expectSemaOk(
        "unsafe int peek0(int a[]) { return __builtin_get_unchecked<int>(a, 0); }\n"
        "int main() {\n"
        "    int a[2] = {7, 8};\n"
        "    unsafe { return peek0(a); }\n"
        "}\n"));
    // `unsafe extern "C"` block and single-declaration qualifiers are enforced
    EXPECT_TRUE(expectSemaRejects(
        "unsafe extern \"C\" {\n"
        "    int raw_c_op(int x);\n"
        "}\n"
        "int main() { return raw_c_op(1); }\n",
        "unsafe"));
    EXPECT_TRUE(expectSemaRejects(
        "unsafe extern \"C\" int raw_c_single(int x);\n"
        "int main() { return raw_c_single(1); }\n",
        "unsafe"));
    EXPECT_TRUE(expectSemaRejects(
        "extern \"C\" {\n"
        "    unsafe int raw_c_inner(int x);\n"
        "}\n"
        "int main() { return raw_c_inner(1); }\n",
        "unsafe"));
    EXPECT_TRUE(expectSemaRejects(
        "unsafe extern \"C\" { int raw_c_fp(int x); }\n"
        "int main() { auto fp = raw_c_fp; return fp(1); }\n",
        "unsafe"));
    EXPECT_TRUE(expectSemaOk(
        "unsafe extern \"C\" {\n"
        "    int raw_c_ok(int x);\n"
        "}\n"
        "int main() { unsafe { return raw_c_ok(1); } }\n"));
    // Backward-compatible plain `extern "C"` still callable without unsafe (scalars/raw ptrs)
    EXPECT_TRUE(expectSemaOk(
        "extern \"C\" {\n"
        "    int plain_c_fn(int x);\n"
        "}\n"
        "int main() { return plain_c_fn(1); }\n"));

    // SEMA-014: parallel for outer field write & spawn conflict rejected; disjoint results[0/1] allowed
    EXPECT_TRUE(expectSemaRejects(
        "struct Box { int v; }\n"
        "int main() {\n"
        "    Box b = (Box){ 0 };\n"
        "    parallel for (int i = 0; i < 4; i++) {\n"
        "        b.v = i;\n"
        "    }\n"
        "    return b.v;\n"
        "}\n",
        "data-race"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int shared = 0;\n"
        "    task_scope {\n"
        "        spawn { shared = 1; }\n"
        "        spawn { int r = shared; }\n"
        "    }\n"
        "    return shared;\n"
        "}\n",
        "data-race"));
    EXPECT_TRUE(expectSemaOk(
        "int main() {\n"
        "    int results[2] = {0, 0};\n"
        "    task_scope {\n"
        "        spawn { results[0] = 10; }\n"
        "        spawn { results[1] = 20; }\n"
        "    }\n"
        "    return results[0] + results[1];\n"
        "}\n"));

    // SEMA-015: Select partial init and large array (>256) partial init rejected
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int x;\n"
        "    bool ready = true;\n"
        "    select {\n"
        "        case ready:\n"
        "            x = 1;\n"
        "        default:\n"
        "            int y = 2;\n"
        "    }\n"
        "    return x;\n"
        "}\n",
        "before being initialized"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int big[300];\n"
        "    big[0] = 42;\n"
        "    return big[1];\n"
        "}\n",
        "before being initialized"));
    // Valid untouched local array retains zero-initialization invariant
    EXPECT_TRUE(expectSemaOk(
        "int main() {\n"
        "    int buf[4];\n"
        "    return buf[0];\n"
        "}\n"));

    return true;
}

TAMARIN_TEST(Sema, Audit_LayoutAutoDeclsAndControlFlow) {
    // SEMA-016: Mutual value cycle rejected; forward struct reference passes
    EXPECT_TRUE(expectSemaRejects(
        "struct A { B b; }\n"
        "struct B { A a; }\n"
        "int main() { return 0; }\n",
        "by-value containment cycle"));
    EXPECT_TRUE(expectSemaOk(
        "struct Outer { Inner f; }\n"
        "struct Inner { int x; }\n"
        "int main() {\n"
        "    Outer o = (Outer){ (Inner){ 7 } };\n"
        "    return o.f.x;\n"
        "}\n"));

    // SEMA-017: Derived declared before base still inherits fields cleanly
    EXPECT_TRUE(expectSemaOk(
        "class Derived : public Base {\n"
        "public:\n"
        "    int y;\n"
        "};\n"
        "class Base {\n"
        "public:\n"
        "    int x;\n"
        "};\n"
        "int main() {\n"
        "    Derived d;\n"
        "    d.x = 3;\n"
        "    d.y = 4;\n"
        "    return d.x + d.y;\n"
        "}\n"));

    // SEMA-018: auto retains pointer type properly
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int x = 1;\n"
        "    auto p = &x;\n"
        "    p = 42;\n"
        "    return 0;\n"
        "}\n",
        "cannot apply assignment operator to int* and int"));

    // SEMA-019: Explicit ConstDecl, GlobalVarDecl, duplicate decl, and composite void checks
    EXPECT_TRUE(expectSemaRejects(
        "const int BAD_CONST = \"hello\";\n"
        "int main() { return 0; }\n",
        "cannot initialize constant"));
    EXPECT_TRUE(expectSemaRejects(
        "int g_val = \"bad\";\n"
        "int main() { return 0; }\n",
        "cannot initialize"));
    EXPECT_TRUE(expectSemaRejects(
        "int dup() { return 1; }\n"
        "int dup() { return 2; }\n"
        "int main() { return 0; }\n",
        "redefinition"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    Option<void> ov;\n"
        "    return 0;\n"
        "}\n",
        "void"));

    // SEMA-021: Reject invalid ops on structs, SIMD, pointers, and lambda this capture
    EXPECT_TRUE(expectSemaRejects(
        "struct S { int x; }\n"
        "int main() {\n"
        "    S a = (S){ 1 };\n"
        "    S b = (S){ 2 };\n"
        "    return (a < b) ? 1 : 0;\n"
        "}\n",
        "ordering comparison"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    float4 a = (float4)1.0f;\n"
        "    float4 b = a & a;\n"
        "    return 0;\n"
        "}\n",
        "not supported"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int a = 1;\n"
        "    double b = 2.0;\n"
        "    long diff = &a - &b;\n"
        "    return (int)diff;\n"
        "}\n",
        "pointer"));
    EXPECT_TRUE(expectSemaRejects(
        "class Obj {\n"
        "    int v;\n"
        "public:\n"
        "    int run() {\n"
        "        auto fn_cap = () => this.v;\n"
        "        return fn_cap();\n"
        "    }\n"
        "};\n"
        "int main() { return 0; }\n",
        "this"));

    // SEMA-021: Enum == allowed cleanly
    EXPECT_TRUE(expectSemaOk(
        "enum Color { Red, Blue }\n"
        "int main() {\n"
        "    Color c = Color::Red;\n"
        "    return (c == Color::Red) ? 1 : 0;\n"
        "}\n"));

    // SEMA-025 & 026: auto w = move(v) transfers move; constant divZero and narrowing overflow rejected
    EXPECT_TRUE(expectSemaRejects(
        "class Res {\n"
        "public:\n"
        "    int h;\n"
        "    Res() { this.h = 1; }\n"
        "    ~Res() { this.h = 0; }\n"
        "};\n"
        "int main() {\n"
        "    Res v;\n"
        "    auto w = move(v);\n"
        "    return v.h;\n"
        "}\n",
        "moved"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    const int Z = 0;\n"
        "    const int x = 10 / Z;\n"
        "    return x;\n"
        "}\n",
        "division or modulo by zero"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    const long M = 9223372036854775807;\n"
        "    const long ovf = M + 1;\n"
        "    return (int)ovf;\n"
        "}\n",
        "overflow"));

    // SEMA-027 & 028: Trait signature mismatch & private base field access rejected
    EXPECT_TRUE(expectSemaRejects(
        "trait Foo { int bar(int x); }\n"
        "struct Baz { int v; }\n"
        "impl Foo for Baz {\n"
        "    float bar(int x) { return 1.0f; }\n"
        "}\n"
        "int main() { return 0; }\n",
        "return type"));
    EXPECT_TRUE(expectSemaRejects(
        "class Base { private: int secret; };\n"
        "class Sub : public Base {\n"
        "public:\n"
        "    int leak() { return this.secret; }\n"
        "};\n"
        "int main() { return 0; }\n",
        "private"));

    // SEMA-029 & 030 & 031: Guarded wildcard requires unguarded fallback, double await rejected
    EXPECT_TRUE(expectSemaRejects(
        "enum Kind { A, B }\n"
        "int main() {\n"
        "    Kind k = Kind::A;\n"
        "    bool flag = false;\n"
        "    int r = match (k) {\n"
        "        Kind::A => 1,\n"
        "        _ if (flag) => 2\n"
        "    };\n"
        "    return r;\n"
        "}\n",
        "non-exhaustive"));
    EXPECT_TRUE(expectSemaRejects(
        "async int work() { return 5; }\n"
        "async int main_async() {\n"
        "    Task<int> t = work();\n"
        "    int a = await t;\n"
        "    int b = await t;\n"
        "    return a + b;\n"
        "}\n"
        "int main() { return 0; }\n",
        "moved variable 't'"));

    // SEMA-032 & 037: Global AddrOf allowed, TaskScope exhaustive return allowed, compound { &x } borrow tracked
    EXPECT_TRUE(expectSemaOk(
        "int g_x = 123;\n"
        "int* getGlobal() { return &g_x; }\n"
        "int checkScope() {\n"
        "    task_scope {\n"
        "        return 42;\n"
        "    }\n"
        "}\n"
        "int main() { return *getGlobal() + checkScope(); }\n"));
    EXPECT_TRUE(expectSemaRejects(
        "struct RefBox { int* p; }\n"
        "int main() {\n"
        "    int x = 10;\n"
        "    RefBox b = (RefBox){ &x };\n"
        "    x = 20;\n"
        "    return *b.p;\n"
        "}\n",
        "borrows it"));

    return true;
}

TAMARIN_TEST(Sema, StrictFfiMode) {
    auto runStrictFfi = [](const char* src, bool expectOk, const char* expectedErr) -> bool {
        SourceManager sm;
        auto fileId = sm.addSource("strict_ffi.tam", src);
        std::ostringstream errs;
        DiagnosticEngine diag(sm, errs);
        lexer::Lexer lex(sm, fileId, diag);
        parser::Parser p(lex, diag);
        auto prog = p.parseProgram();
        if (diag.hasErrors()) return false;
        sema::Sema sema(diag);
        sema.setStrictFfi(true);
        bool ok = sema.analyze(prog);
        if (expectOk) return ok && !diag.hasErrors();
        if (ok || !diag.hasErrors()) return false;
        if (!expectedErr) return true;
        return errs.str().find(expectedErr) != std::string::npos;
    };
    EXPECT_TRUE(runStrictFfi(
        "extern \"C\" int ext_add(int a, int b);\n"
        "int main() { return ext_add(1, 2); }\n",
        false, "--strict-ffi"));
    EXPECT_TRUE(runStrictFfi(
        "extern \"C\" int ext_add(int a, int b);\n"
        "int main() { unsafe { return ext_add(1, 2); } }\n",
        true, nullptr));
    EXPECT_TRUE(runStrictFfi(
        "extern \"C\" int ext_add(int a, int b);\n"
        "int main() { fn(int, int) -> int f = ext_add; return f(1, 2); }\n",
        false, "--strict-ffi"));
    EXPECT_TRUE(runStrictFfi(
        "extern \"C\" u64 strlen(*const u8 s);\n"
        "int main() { return (int)strlen(\"ok\"); }\n",
        true, nullptr));
    return true;
}

TAMARIN_TEST(Sema, SwitchDefaultReturnExhaustiveness) {
    EXPECT_TRUE(expectSemaOk(
        "int classify(int k) {\n"
        "    switch (k) {\n"
        "        case 1: return 10;\n"
        "        case 2: return 20;\n"
        "        default: return -1;\n"
        "    }\n"
        "}\n"
        "int main() { return classify(1); }\n"));
    EXPECT_TRUE(expectSemaRejects(
        "int classify(int k) {\n"
        "    switch (k) {\n"
        "        case 1: return 10;\n"
        "        case 2: return 20;\n"
        "    }\n"
        "}\n"
        "int main() { return classify(1); }\n",
        "control reaches end"));
    EXPECT_TRUE(expectSemaRejects(
        "int classify(int k) {\n"
        "    switch (k) {\n"
        "        case 1: break;\n"
        "        default: return -1;\n"
        "    }\n"
        "}\n"
        "int main() { return classify(1); }\n",
        "control reaches end"));
    return true;
}

TAMARIN_TEST(Sema, V111SoundnessRegressions) {
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    return *((int*)null);\n"
        "}\n",
        "cannot"));
    EXPECT_TRUE(expectSemaRejects(
        "extern \"C\" void sneak(*int p);\n"
        "int main() {\n"
        "    int x = 42;\n"
        "    sneak(&x);\n"
        "    return x;\n"
        "}\n",
        "unknown external"));
    EXPECT_TRUE(expectSemaRejects(
        "async int bad_ref(int& x) { x = 99; return x; }\n"
        "int main() { return 0; }\n",
        "cannot take reference or slice parameter"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int data[16];\n"
        "    for (int i = 0; i < 16; i++) data[i] = i;\n"
        "    int a[] = data[0..8];\n"
        "    int b[] = data[1..9];\n"
        "    parallel for (int i = 0; i < 8; i++) {\n"
        "        a[i] = b[i] + 1;\n"
        "    }\n"
        "    return a[0];\n"
        "}\n",
        "data-race"));
    return true;
}

TAMARIN_TEST(Sema, V120ProvenanceV1V2) {
    // V1: returning a slice view of a local owning struct must be rejected.
    EXPECT_TRUE(expectSemaRejects(
        "struct OwnedBuf {\n"
        "    int data[8];\n"
        "    void release() {}\n"
        "    int[] as_slice() { return this.data[0..8]; }\n"
        "};\n"
        "int[] leak_slice() {\n"
        "    OwnedBuf v;\n"
        "    return v.as_slice();\n"
        "}\n"
        "int main() { return 0; }\n",
        "cannot return pointer or reference to local stack variable"));
    // V1 via local binding: `int[] s = v.as_slice(); return s;`
    EXPECT_TRUE(expectSemaRejects(
        "struct OwnedBuf {\n"
        "    int data[8];\n"
        "    void release() {}\n"
        "    int[] as_slice() { return this.data[0..8]; }\n"
        "};\n"
        "int[] leak_via_var() {\n"
        "    OwnedBuf v;\n"
        "    int[] s = v.as_slice();\n"
        "    return s;\n"
        "}\n"
        "int main() { return 0; }\n",
        "cannot return pointer or reference to local stack variable"));
    // Positive V1: returning a slice of a reference parameter is allowed.
    EXPECT_TRUE(expectSemaPasses(
        "struct OwnedBuf {\n"
        "    int data[8];\n"
        "    void release() {}\n"
        "    int[] as_slice() { return this.data[0..8]; }\n"
        "};\n"
        "int[] borrow_slice(OwnedBuf& v) {\n"
        "    return v.as_slice();\n"
        "}\n"
        "int main() { return 0; }\n"));
    // V2: passing an owner to a mutating `&` helper while a slice borrow is live must be rejected.
    EXPECT_TRUE(expectSemaRejects(
        "struct OwnedBuf {\n"
        "    int data[8];\n"
        "    int len;\n"
        "    void release() {}\n"
        "    int[] as_slice() { return this.data[0..this.len]; }\n"
        "};\n"
        "void grow(OwnedBuf& v) { v.len = 4; }\n"
        "int main() {\n"
        "    OwnedBuf v;\n"
        "    v.len = 2;\n"
        "    int[] s = v.as_slice();\n"
        "    grow(v);\n"
        "    return s[0];\n"
        "}\n",
        "borrowed as immutable"));
    // V2 on local `const int&` passed to mutating helper.
    EXPECT_TRUE(expectSemaRejects(
        "void bump(int& x) { x = x + 1; }\n"
        "int main() {\n"
        "    int x = 1;\n"
        "    const int& r = x;\n"
        "    bump(x);\n"
        "    return r;\n"
        "}\n",
        "borrowed as immutable"));
    return true;
}

TAMARIN_TEST(Sema, V120DisjointIndexBorrows) {
    // Disjoint constant integer indices on the same array are allowed.
    EXPECT_TRUE(expectSemaPasses(
        "int main() {\n"
        "    int arr[4] = {1, 2, 3, 4};\n"
        "    int* p = &arr[0];\n"
        "    int* q = &arr[1];\n"
        "    *p = 10;\n"
        "    *q = 20;\n"
        "    return *p + *q;\n"
        "}\n"));
    // Mutating a different constant index while another index is borrowed is allowed.
    EXPECT_TRUE(expectSemaPasses(
        "int main() {\n"
        "    int arr[4] = {1, 2, 3, 4};\n"
        "    int* p = &arr[0];\n"
        "    arr[1] = 99;\n"
        "    return *p + arr[1];\n"
        "}\n"));
    // Same constant index must still be rejected.
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int arr[4] = {1, 2, 3, 4};\n"
        "    int* p = &arr[0];\n"
        "    int* q = &arr[0];\n"
        "    return *p + *q;\n"
        "}\n",
        "already borrowed"));
    // Dynamic indices must still be rejected conservatively.
    EXPECT_TRUE(expectSemaRejects(
        "int bad(int i, int j) {\n"
        "    int arr[4] = {1, 2, 3, 4};\n"
        "    int* p = &arr[i];\n"
        "    int* q = &arr[j];\n"
        "    return *p + *q;\n"
        "}\n"
        "int main() { return bad(0, 1); }\n",
        "already borrowed"));
    // Mixed constant + dynamic index must still be rejected conservatively.
    EXPECT_TRUE(expectSemaRejects(
        "int bad(int i) {\n"
        "    int arr[4] = {1, 2, 3, 4};\n"
        "    int* p = &arr[0];\n"
        "    int* q = &arr[i];\n"
        "    return *p + *q;\n"
        "}\n"
        "int main() { return bad(1); }\n",
        "already borrowed"));
    return true;
}

TAMARIN_TEST(Sema, V120SwapDisjointness) {
    // Valid swap patterns: distinct locals, distinct struct fields, distinct const indices.
    EXPECT_TRUE(expectSemaPasses(
        "struct Pair { int a; int b; };\n"
        "void swap(int& a, int& b) { int tmp = a; a = b; b = tmp; }\n"
        "int main() {\n"
        "    int x = 1;\n"
        "    int y = 2;\n"
        "    swap(x, y);\n"
        "    Pair p = { 3, 4 };\n"
        "    swap(p.a, p.b);\n"
        "    int arr[4] = { 10, 20, 30, 40 };\n"
        "    swap(arr[0], arr[1]);\n"
        "    return x + y + p.a + arr[0];\n"
        "}\n"));
    // Reject swap(x, x)
    EXPECT_TRUE(expectSemaRejects(
        "void swap(int& a, int& b) { int tmp = a; a = b; b = tmp; }\n"
        "int main() { int x = 1; swap(x, x); return x; }\n",
        "more than once"));
    // Reject swap(s.a, s.a)
    EXPECT_TRUE(expectSemaRejects(
        "struct Pair { int a; int b; };\n"
        "void swap(int& a, int& b) { int tmp = a; a = b; b = tmp; }\n"
        "int main() { Pair s = { 1, 2 }; swap(s.a, s.a); return s.a; }\n",
        "more than once"));
    // Reject swap(arr[i], arr[j]) (dynamic indices)
    EXPECT_TRUE(expectSemaRejects(
        "void swap(int& a, int& b) { int tmp = a; a = b; b = tmp; }\n"
        "int bad(int i, int j) { int arr[4] = {1,2,3,4}; swap(arr[i], arr[j]); return arr[0]; }\n"
        "int main() { return bad(0, 1); }\n",
        "more than once"));
    // Reject swap(a[0], b[0]) where slices a and b share base storage `data`
    EXPECT_TRUE(expectSemaRejects(
        "void swap(int& a, int& b) { int tmp = a; a = b; b = tmp; }\n"
        "int main() {\n"
        "    int data[16];\n"
        "    for (int i = 0; i < 16; ++i) data[i] = i;\n"
        "    int a[] = data[0..8];\n"
        "    int b[] = data[1..9];\n"
        "    swap(a[0], b[0]);\n"
        "    return data[0];\n"
        "}\n",
        "more than once"));
    return true;
}

TAMARIN_TEST(Sema, V120StructFieldInit) {
    // Valid: `h.v.init()` initializes field `v` so subsequent pushes/reads work.
    EXPECT_TRUE(expectSemaPasses(
        "struct OwnedBuf {\n"
        "    int data[4];\n"
        "    int len;\n"
        "    void init() { this.len = 0; }\n"
        "    void push(int x) { this.data[this.len] = x; this.len = this.len + 1; }\n"
        "    int get(int i) { return this.data[i]; }\n"
        "    void release() { this.len = 0; }\n"
        "    ~OwnedBuf() { this.release(); }\n"
        "};\n"
        "struct Holder { OwnedBuf v; };\n"
        "int main() {\n"
        "    Holder h;\n"
        "    h.v.init();\n"
        "    h.v.push(42);\n"
        "    return h.v.get(0);\n"
        "}\n"));
    // Reject double-init() on a resource-owning field without release().
    EXPECT_TRUE(expectSemaRejects(
        "struct OwnedBuf {\n"
        "    int len;\n"
        "    void init() { this.len = 0; }\n"
        "    void release() { this.len = 0; }\n"
        "    ~OwnedBuf() { this.release(); }\n"
        "};\n"
        "struct Holder { OwnedBuf v; };\n"
        "int main() {\n"
        "    Holder h;\n"
        "    h.v.init();\n"
        "    h.v.init();\n"
        "    return 0;\n"
        "}\n",
        "already-initialized"));
    // Allow release() then re-init().
    EXPECT_TRUE(expectSemaPasses(
        "struct OwnedBuf {\n"
        "    int len;\n"
        "    void init() { this.len = 0; }\n"
        "    void release() { this.len = 0; }\n"
        "    ~OwnedBuf() { this.release(); }\n"
        "};\n"
        "struct Holder { OwnedBuf v; };\n"
        "int main() {\n"
        "    Holder h;\n"
        "    h.v.init();\n"
        "    h.v.release();\n"
        "    h.v.init();\n"
        "    return 0;\n"
        "}\n"));
    // Reject arbitrary `init_*` helpers on an uninitialized field.
    EXPECT_TRUE(expectSemaRejects(
        "struct OwnedBuf {\n"
        "    int len;\n"
        "    void init_custom() { this.len = 0; }\n"
        "    void release() { this.len = 0; }\n"
        "    ~OwnedBuf() { this.release(); }\n"
        "};\n"
        "struct Holder { OwnedBuf v; };\n"
        "int main() {\n"
        "    Holder h;\n"
        "    h.v.init_custom();\n"
        "    return 0;\n"
        "}\n",
        "used before being initialized"));
    // Reject reading `h.v` inside its own `init()` argument.
    EXPECT_TRUE(expectSemaRejects(
        "struct OwnedBuf {\n"
        "    int len;\n"
        "    void init(int n) { this.len = n; }\n"
        "    int size() { return this.len; }\n"
        "    void release() { this.len = 0; }\n"
        "    ~OwnedBuf() { this.release(); }\n"
        "};\n"
        "struct Holder { OwnedBuf v; };\n"
        "int main() {\n"
        "    Holder h;\n"
        "    h.v.init(h.v.size());\n"
        "    return 0;\n"
        "}\n",
        "used before being initialized"));
    return true;
}

TAMARIN_TEST(Sema, V120VecOfVecMoveOnly) {
    // Reject pushing owning element without move().
    EXPECT_TRUE(expectSemaRejects(
        "struct OwnedRow {\n"
        "    int x;\n"
        "    void release() {}\n"
        "    ~OwnedRow() { this.release(); }\n"
        "};\n"
        "struct Box<T> {\n"
        "    T data[4];\n"
        "    int len;\n"
        "    void push(T v) { this.data[this.len] = move(v); this.len = this.len + 1; }\n"
        "    T get(int i) { return this.data[i]; }\n"
        "};\n"
        "int main() {\n"
        "    Box<OwnedRow> b;\n"
        "    b.len = 0;\n"
        "    OwnedRow r = { 1 };\n"
        "    b.push(r);\n"
        "    return 0;\n"
        "}\n",
        "cannot pass resource-owning"));
    // Reject use-after-move into push().
    EXPECT_TRUE(expectSemaRejects(
        "struct OwnedRow {\n"
        "    int x;\n"
        "    void release() {}\n"
        "    ~OwnedRow() { this.release(); }\n"
        "};\n"
        "struct Box<T> {\n"
        "    T data[4];\n"
        "    int len;\n"
        "    void push(T v) { this.data[this.len] = move(v); this.len = this.len + 1; }\n"
        "    T get(int i) { return this.data[i]; }\n"
        "};\n"
        "int main() {\n"
        "    Box<OwnedRow> b;\n"
        "    b.len = 0;\n"
        "    OwnedRow r = { 1 };\n"
        "    b.push(move(r));\n"
        "    return r.x;\n"
        "}\n",
        "use of moved variable"));
    // Reject calling deferred copy-only method `get()` on move-only T.
    EXPECT_TRUE(expectSemaRejects(
        "struct OwnedRow {\n"
        "    int x;\n"
        "    void release() {}\n"
        "    ~OwnedRow() { this.release(); }\n"
        "};\n"
        "struct Box<T> {\n"
        "    T data[4];\n"
        "    int len;\n"
        "    void push(T v) { this.data[this.len] = move(v); this.len = this.len + 1; }\n"
        "    T get(int i) { return this.data[i]; }\n"
        "};\n"
        "int main() {\n"
        "    Box<OwnedRow> b;\n"
        "    b.len = 0;\n"
        "    OwnedRow r = { 1 };\n"
        "    b.push(move(r));\n"
        "    OwnedRow c = b.get(0);\n"
        "    return c.x;\n"
        "}\n",
        "cannot return non-owned"));
    return true;
}

TAMARIN_TEST(Sema, V120StoredParamBorrowProvenance) {
    // Reject mutating/releasing source buffer while doc still borrows it.
    EXPECT_TRUE(expectSemaRejects(
        "struct ViewDoc {\n"
        "    const char source[];\n"
        "    void parse(const char input[]) { this.source = input; }\n"
        "    void release() {}\n"
        "};\n"
        "struct Buf {\n"
        "    char data[8];\n"
        "    const char[] view() { return this.data[0..8]; }\n"
        "    void release() {}\n"
        "    ~Buf() { this.release(); }\n"
        "};\n"
        "int main() {\n"
        "    Buf s;\n"
        "    ViewDoc doc;\n"
        "    doc.parse(s.view());\n"
        "    s.release();\n"
        "    doc.release();\n"
        "    return 0;\n"
        "}\n",
        "while active borrow"));
    // Reject storing borrow of a shorter-lived inner-block buffer in outer doc.
    EXPECT_TRUE(expectSemaRejects(
        "struct ViewDoc {\n"
        "    const char source[];\n"
        "    void parse(const char input[]) { this.source = input; }\n"
        "    void release() {}\n"
        "};\n"
        "int main() {\n"
        "    ViewDoc doc;\n"
        "    if (true) {\n"
        "        char tmp[8] = {1,2,3,4,5,6,7,8};\n"
        "        doc.parse(tmp[0..8]);\n"
        "    }\n"
        "    doc.release();\n"
        "    return 0;\n"
        "}\n",
        "shorter-lived variable"));
    // Reject returning a view derived from doc after parsing a local buffer.
    EXPECT_TRUE(expectSemaRejects(
        "struct ViewDoc {\n"
        "    const char source[];\n"
        "    void parse(const char input[]) { this.source = input; }\n"
        "    const char[] get_view() { return this.source; }\n"
        "};\n"
        "const char[] leak_doc_view() {\n"
        "    char buf[4] = {65,66,67,68};\n"
        "    ViewDoc doc;\n"
        "    doc.parse(buf[0..4]);\n"
        "    return doc.get_view();\n"
        "}\n"
        "int main() { return 0; }\n",
        "cannot return pointer or reference to local stack variable"));
    // Allow doc.release() BEFORE s.release() and allow parsing string literals.
    EXPECT_TRUE(expectSemaPasses(
        "struct ViewDoc {\n"
        "    const char source[];\n"
        "    void parse(const char input[]) { this.source = input; }\n"
        "    void release() {}\n"
        "};\n"
        "struct Buf {\n"
        "    char data[8];\n"
        "    const char[] view() { return this.data[0..8]; }\n"
        "    void release() {}\n"
        "    ~Buf() { this.release(); }\n"
        "};\n"
        "int main() {\n"
        "    Buf s;\n"
        "    ViewDoc doc;\n"
        "    doc.parse(s.view());\n"
        "    doc.release();\n"
        "    s.release();\n"
        "    doc.parse(\"{\\\"ok\\\":1}\");\n"
        "    doc.release();\n"
        "    return 0;\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(Sema, V120LoopAwareNll) {
    // Textbook NLL: borrow ends after last use `*p`, allowing subsequent mutation of `x`.
    EXPECT_TRUE(expectSemaPasses(
        "int main() {\n"
        "    int x = 1;\n"
        "    int* p = &x;\n"
        "    int y = *p;\n"
        "    x = 2;\n"
        "    return x + y;\n"
        "}\n"));
    // Borrow declared & finished inside one loop iteration allows mutation after last use.
    EXPECT_TRUE(expectSemaPasses(
        "int main() {\n"
        "    int x = 1;\n"
        "    for (int i = 0; i < 4; ++i) {\n"
        "        int* p = &x;\n"
        "        int y = *p;\n"
        "        x = x + y;\n"
        "    }\n"
        "    return x;\n"
        "}\n"));
    // Loop-carried borrow: mutation inside loop before read on next iteration must be rejected.
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int x = 1;\n"
        "    int* p = &x;\n"
        "    int acc = 0;\n"
        "    for (int i = 0; i < 4; ++i) {\n"
        "        x = 2;\n"
        "        acc = acc + *p;\n"
        "    }\n"
        "    return acc;\n"
        "}\n",
        "cannot mutate"));
    // Even if read comes textually before mutation inside a loop, outer borrow stays live.
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int x = 1;\n"
        "    int* p = &x;\n"
        "    int acc = 0;\n"
        "    for (int i = 0; i < 4; ++i) {\n"
        "        acc = acc + *p;\n"
        "        x = 2;\n"
        "    }\n"
        "    return acc;\n"
        "}\n",
        "cannot mutate"));
    // Re-mutating `x` before `return *p;` must be rejected.
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int x = 1;\n"
        "    int* p = &x;\n"
        "    x = 2;\n"
        "    return *p;\n"
        "}\n",
        "cannot mutate"));
    // Re-mutating `x` before a `defer` reading `*p` must be rejected.
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int x = 1;\n"
        "    int sink = 0;\n"
        "    int* p = &x;\n"
        "    defer { sink = *p; };\n"
        "    x = 2;\n"
        "    return sink;\n"
        "}\n",
        "cannot mutate"));
    // Alias copy `int* q = p;` must keep `x` borrowed while `q` is live.
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int x = 1;\n"
        "    int* p = &x;\n"
        "    int* q = p;\n"
        "    x = 2;\n"
        "    return *q;\n"
        "}\n",
        "cannot mutate"));
    return true;
}

TAMARIN_TEST(Sema, V121HolderFieldBorrowPush) {
    // Bug #6 (r2_19): mutating struct field Vec/buffer while a slice of that field is live.
    EXPECT_TRUE(expectSemaRejects(
        "struct OwnedBuf {\n"
        "    int[] data;\n"
        "    int len;\n"
        "    void init() { this.len = 0; }\n"
        "    void push(int x) { this.len = this.len + 1; }\n"
        "    const int[] as_slice() const { return this.data; }\n"
        "    ~OwnedBuf() {}\n"
        "};\n"
        "struct Holder { OwnedBuf v; };\n"
        "int main() {\n"
        "    Holder h;\n"
        "    h.v.init();\n"
        "    h.v.push(1);\n"
        "    const int s[] = h.v.as_slice();\n"
        "    h.v.push(2);\n"
        "    return s[0];\n"
        "}\n",
        "while active borrow"));
    // Unrelated sibling field mutation remains valid.
    EXPECT_TRUE(expectSemaPasses(
        "struct OwnedBuf {\n"
        "    int[] data;\n"
        "    int len;\n"
        "    void init() { this.len = 0; }\n"
        "    void push(int x) { this.len = this.len + 1; }\n"
        "    const int[] as_slice() const { return this.data; }\n"
        "    ~OwnedBuf() {}\n"
        "};\n"
        "struct Holder { OwnedBuf a; OwnedBuf b; };\n"
        "int main() {\n"
        "    Holder h;\n"
        "    h.a.init();\n"
        "    h.b.init();\n"
        "    h.a.push(1);\n"
        "    const int s[] = h.a.as_slice();\n"
        "    h.b.push(2);\n"
        "    return s[0];\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(Sema, V121MethodThisAliasRef) {
    // Bug #9 (4e): implicit mutable `this` receiver cannot alias a mutable ref argument.
    EXPECT_TRUE(expectSemaRejects(
        "struct S {\n"
        "    int x;\n"
        "    void bad_swap(int& other) { int t = this.x; this.x = other; other = t; }\n"
        "};\n"
        "int main() {\n"
        "    S s = { 10 };\n"
        "    s.bad_swap(s.x);\n"
        "    return s.x;\n"
        "}\n",
        "cannot borrow"));
    // Disjoint object passed as mutable ref stays allowed.
    EXPECT_TRUE(expectSemaPasses(
        "struct S {\n"
        "    int x;\n"
        "    void swap_with(int& other) { int t = this.x; this.x = other; other = t; }\n"
        "};\n"
        "int main() {\n"
        "    S s = { 10 };\n"
        "    int y = 20;\n"
        "    s.swap_with(y);\n"
        "    return s.x + y;\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(Sema, V121AddrOfDerefReborrow) {
    // Bug #7 (2d / r2_3): reborrow via `&(*p)` must trace back to `x` and reject aliasing.
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int x = 1;\n"
        "    int* p = &x;\n"
        "    int* q = &(*p);\n"
        "    x = 99;\n"
        "    return *q;\n"
        "}\n",
        "already borrowed"));
    // Plain `*p` value read still expires under NLL so subsequent mutation of `x` passes.
    EXPECT_TRUE(expectSemaPasses(
        "int main() {\n"
        "    int x = 1;\n"
        "    int* p = &x;\n"
        "    int y = *p;\n"
        "    x = 99;\n"
        "    return x + y;\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(Sema, V121ReductionVarRead) {
    // Bug #12 (r4_pfor_red_plus_non_atomic_read): reject reads outside canonical reduction update.
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int total = 0;\n"
        "    parallel (reduction(+:total)) for (int i = 0; i < 32; ++i) {\n"
        "        total = total + total;\n"
        "    }\n"
        "    return total;\n"
        "}\n",
        "cannot read reduction variable"));
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int total = 0;\n"
        "    int out[32];\n"
        "    parallel (reduction(+:total)) for (int i = 0; i < 32; ++i) {\n"
        "        total += i;\n"
        "        out[i] = total;\n"
        "    }\n"
        "    return total + out[0];\n"
        "}\n",
        "cannot read reduction variable"));
    // Canonical updates remain accepted.
    EXPECT_TRUE(expectSemaPasses(
        "int main() {\n"
        "    int total = 0;\n"
        "    int lo = 100;\n"
        "    parallel (reduction(+:total), reduction(min:lo)) for (int i = 0; i < 16; ++i) {\n"
        "        total += i;\n"
        "        if (i < lo) { lo = i; }\n"
        "    }\n"
        "    return total + lo;\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(Sema, V121P2ReleaseFieldAndNegConstIndex) {
    // P2 (r2_8): w.d.release() clears field ViewDoc borrow of source.
    EXPECT_TRUE(expectSemaPasses(
        "struct SrcBuf {\n"
        "    char[] data;\n"
        "    void init() {}\n"
        "    const char[] view() const { return this.data; }\n"
        "    void release() {}\n"
        "    ~SrcBuf() {}\n"
        "};\n"
        "struct ViewDoc {\n"
        "    const char[] source;\n"
        "    void init() {}\n"
        "    void parse(const char src[]) { this.source = src; }\n"
        "    void release() {}\n"
        "    ~ViewDoc() {}\n"
        "};\n"
        "struct Wrap { ViewDoc d; };\n"
        "int main() {\n"
        "    SrcBuf s;\n"
        "    s.init();\n"
        "    Wrap w;\n"
        "    w.d.init();\n"
        "    w.d.parse(s.view());\n"
        "    w.d.release();\n"
        "    s.release();\n"
        "    return 0;\n"
        "}\n"));
    // P2 (4b): negative constant array index rejected statically.
    EXPECT_TRUE(expectSemaRejects(
        "int main() {\n"
        "    int arr[4] = {1, 2, 3, 4};\n"
        "    int* p = &arr[-1];\n"
        "    return *p;\n"
        "}\n",
        "negative"));
    return true;
}

TAMARIN_TEST(Sema, V130ConditionalStoredBorrowAccumulates) {
    // Bug #4 (1a): both branches' borrowed params must remain tracked on `d`.
    EXPECT_TRUE(expectSemaRejects(
        "struct Doc {\n"
        "    const char source[];\n"
        "    void pick(bool flag, const char a[], const char b[]) {\n"
        "        if (flag) { this.source = a; } else { this.source = b; }\n"
        "    }\n"
        "    char first() const { return this.source[0]; }\n"
        "};\n"
        "int main() {\n"
        "    char bufA[4] = {65, 66, 67, 68};\n"
        "    char bufB[4] = {88, 89, 90, 87};\n"
        "    Doc d;\n"
        "    d.pick(true, bufA, bufB);\n"
        "    bufA[0] = 33;\n"
        "    return (int)d.first();\n"
        "}\n",
        "cannot mutate"));
    // Branch B must also be tracked.
    EXPECT_TRUE(expectSemaRejects(
        "struct Doc {\n"
        "    const char source[];\n"
        "    void pick(bool flag, const char a[], const char b[]) {\n"
        "        if (flag) { this.source = a; } else { this.source = b; }\n"
        "    }\n"
        "    char first() const { return this.source[0]; }\n"
        "};\n"
        "int main() {\n"
        "    char bufA[4] = {65, 66, 67, 68};\n"
        "    char bufB[4] = {88, 89, 90, 87};\n"
        "    Doc d;\n"
        "    d.pick(false, bufA, bufB);\n"
        "    bufB[0] = 33;\n"
        "    return (int)d.first();\n"
        "}\n",
        "cannot mutate"));
    return true;
}

TAMARIN_TEST(Sema, V130TransitiveStoredBorrowInference) {
    // Bug #2 (1b): indirect local copy before storing into `this.source`.
    EXPECT_TRUE(expectSemaRejects(
        "struct Doc {\n"
        "    const char source[];\n"
        "    void attach(const char input[]) {\n"
        "        const char tmp[] = input;\n"
        "        this.source = tmp;\n"
        "    }\n"
        "    char first() const { return this.source[0]; }\n"
        "};\n"
        "int main() {\n"
        "    Doc d;\n"
        "    if (true) {\n"
        "        char local[4] = {65, 66, 67, 68};\n"
        "        d.attach(local);\n"
        "    }\n"
        "    return (int)d.first();\n"
        "}\n",
        "shorter-lived"));
    // Bug #3 (1c): helper method declared AFTER caller still propagates transitively.
    EXPECT_TRUE(expectSemaRejects(
        "struct Doc {\n"
        "    const char source[];\n"
        "    void attach_via_helper(const char input[]) { this.set_raw(input); }\n"
        "    void set_raw(const char raw[]) { this.source = raw; }\n"
        "    char first() const { return this.source[0]; }\n"
        "};\n"
        "int main() {\n"
        "    Doc d;\n"
        "    if (true) {\n"
        "        char local[4] = {72, 69, 76, 76};\n"
        "        d.attach_via_helper(local);\n"
        "    }\n"
        "    return (int)d.first();\n"
        "}\n",
        "shorter-lived"));
    // Bug #2 (r2_2): indirect hold of Vec::as_slice() blocks mutating Vec.
    EXPECT_TRUE(expectSemaRejects(
        "struct OwnedBuf {\n"
        "    int[] data;\n"
        "    int len;\n"
        "    void init() { this.len = 0; }\n"
        "    void push(int x) { this.len = this.len + 1; }\n"
        "    void release() { this.len = 0; }\n"
        "    const int[] as_slice() const { return this.data; }\n"
        "    ~OwnedBuf() {}\n"
        "};\n"
        "struct SliceHolder {\n"
        "    const int[] s;\n"
        "    void hold(const int[] input) { const int[] tmp = input; this.s = tmp; }\n"
        "};\n"
        "int main() {\n"
        "    OwnedBuf v;\n"
        "    v.init();\n"
        "    v.push(42);\n"
        "    SliceHolder h;\n"
        "    h.hold(v.as_slice());\n"
        "    v.release();\n"
        "    return h.s[0];\n"
        "}\n",
        "while active borrow"));
    return true;
}

TAMARIN_TEST(Sema, V130DanglingMoveAndStructRefReturn) {
    // Bug #1 (r2_1 / 1e): returning `move(doc)` when `doc` borrows a local owning buffer.
    EXPECT_TRUE(expectSemaRejects(
        "struct SrcStr {\n"
        "    char[] data;\n"
        "    void init() {}\n"
        "    const char[] view() const { return this.data; }\n"
        "    ~SrcStr() {}\n"
        "};\n"
        "struct ViewDoc {\n"
        "    const char[] source;\n"
        "    void init() {}\n"
        "    void parse(const char src[]) { this.source = src; }\n"
        "    ~ViewDoc() {}\n"
        "};\n"
        "ViewDoc build_dangling() {\n"
        "    SrcStr s;\n"
        "    s.init();\n"
        "    ViewDoc doc;\n"
        "    doc.init();\n"
        "    doc.parse(s.view());\n"
        "    return move(doc);\n"
        "}\n"
        "int main() {\n"
        "    ViewDoc d = build_dangling();\n"
        "    return 0;\n"
        "}\n",
        "cannot return struct"));
    // Bug #5: returning struct holding `const int&` bound to a local via compound init.
    EXPECT_TRUE(expectSemaRejects(
        "struct View { const int& r; };\n"
        "View bad() {\n"
        "    int x = 42;\n"
        "    View v = { x };\n"
        "    return v;\n"
        "}\n"
        "int main() {\n"
        "    View v = bad();\n"
        "    return v.r;\n"
        "}\n",
        "cannot return struct"));
    return true;
}

TAMARIN_TEST(Sema, V130ParallelForTransitiveEffects) {
    // Bug #11 (r2_22): direct global scalar mutation via helper.
    EXPECT_TRUE(expectSemaRejects(
        "int g_count = 0;\n"
        "void bump_g() { g_count = g_count + 1; }\n"
        "int main() {\n"
        "    parallel for (int i = 0; i < 16; ++i) { bump_g(); }\n"
        "    return g_count;\n"
        "}\n",
        "mutate global state"));
    // Bug #11: 2-hop helper mutation of global scalar.
    EXPECT_TRUE(expectSemaRejects(
        "int g_acc = 0;\n"
        "void leaf() { g_acc = g_acc + 1; }\n"
        "void mid() { leaf(); }\n"
        "int main() {\n"
        "    parallel for (int i = 0; i < 16; ++i) { mid(); }\n"
        "    return g_acc;\n"
        "}\n",
        "mutate global state"));
    // Bug #11: recursive cycle mutating global array.
    EXPECT_TRUE(expectSemaRejects(
        "int g_arr[16];\n"
        "void rec_a(int n) { if (n > 0) { rec_b(n - 1); } }\n"
        "void rec_b(int n) { g_arr[0] = n; rec_a(n); }\n"
        "int main() {\n"
        "    parallel for (int i = 0; i < 16; ++i) { rec_a(1); }\n"
        "    return g_arr[0];\n"
        "}\n",
        "mutate global state"));
    // Bug #11 (r3_pfor_write_via_slice_of_global): global array mutated via slice helper.
    EXPECT_TRUE(expectSemaRejects(
        "int g_buf[16];\n"
        "void write_global_slice(int idx, int v) { int s[] = g_buf[0..16]; s[idx] = v; }\n"
        "int main() {\n"
        "    parallel for (int i = 0; i < 16; ++i) { write_global_slice(0, i); }\n"
        "    return g_buf[0];\n"
        "}\n",
        "mutate global state"));
    // Bug #10 (r2_5): helper writing non-disjoint index of outer slice.
    EXPECT_TRUE(expectSemaRejects(
        "void write_idx(int s[], int idx, int v) { s[idx] = v; }\n"
        "int main() {\n"
        "    int data[16];\n"
        "    parallel for (int i = 0; i < 16; ++i) { write_idx(data, 0, i); }\n"
        "    return data[0];\n"
        "}\n",
        "shared slice or reference"));
    // Bug #10 (r4_pfor_helper_reads_slice_written): helper reads whole slice written in loop.
    EXPECT_TRUE(expectSemaRejects(
        "int sum_all(const int s[]) {\n"
        "    int acc = 0;\n"
        "    for (int k = 0; k < (int)len(s); ++k) { acc = acc + s[k]; }\n"
        "    return acc;\n"
        "}\n"
        "int main() {\n"
        "    int data[16];\n"
        "    int out[16];\n"
        "    parallel for (int i = 0; i < 16; ++i) {\n"
        "        data[i] = i;\n"
        "        out[i] = sum_all(data);\n"
        "    }\n"
        "    return out[0];\n"
        "}\n",
        "reads shared slice/array"));
    // Valid: pure helper and disjoint stride-K subslice pass cleanly.
    EXPECT_TRUE(expectSemaPasses(
        "int pure_add(int a, int b) { return a + b; }\n"
        "void fill_chunk(int c[], int v) {\n"
        "    for (int k = 0; k < (int)len(c); ++k) { c[k] = v + k; }\n"
        "}\n"
        "int main() {\n"
        "    int data[64];\n"
        "    parallel for (int i = 0; i < 16; ++i) {\n"
        "        int chunk[] = data[(i * 4)..((i + 1) * 4)];\n"
        "        fill_chunk(chunk, pure_add(i, 1));\n"
        "    }\n"
        "    return data[0];\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(Sema, V130InterproceduralDisjointSlices) {
    // Bug #8 (4c): 1-hop bounce with two slices sharing base array `data`.
    EXPECT_TRUE(expectSemaRejects(
        "void swap_ref(int& a, int& b) { int t = a; a = b; b = t; }\n"
        "void bounce(int x[], int y[]) { swap_ref(x[0], y[0]); }\n"
        "int main() {\n"
        "    int data[8] = {1, 2, 3, 4, 5, 6, 7, 8};\n"
        "    int a[] = data[0..6];\n"
        "    int b[] = data[0..6];\n"
        "    bounce(a, b);\n"
        "    return data[0];\n"
        "}\n",
        "requires disjoint parameters"));
    // 2-hop transitive bounce through middle helper.
    EXPECT_TRUE(expectSemaRejects(
        "void swap_ref(int& a, int& b) { int t = a; a = b; b = t; }\n"
        "void bounce1(int x[], int y[]) { swap_ref(x[0], y[0]); }\n"
        "void bounce2(int p[], int q[]) { bounce1(p, q); }\n"
        "int main() {\n"
        "    int data[8] = {1, 2, 3, 4, 5, 6, 7, 8};\n"
        "    int a[] = data[0..6];\n"
        "    int b[] = data[1..7];\n"
        "    bounce2(a, b);\n"
        "    return data[0];\n"
        "}\n",
        "requires disjoint parameters"));
    // Same array passed directly as both arguments.
    EXPECT_TRUE(expectSemaRejects(
        "void swap_ref(int& a, int& b) { int t = a; a = b; b = t; }\n"
        "void bounce(int x[], int y[]) { swap_ref(x[0], y[0]); }\n"
        "int main() {\n"
        "    int data[8] = {1, 2, 3, 4, 5, 6, 7, 8};\n"
        "    bounce(data, data);\n"
        "    return data[0];\n"
        "}\n",
        "requires disjoint parameters"));
    // Disjoint base arrays must still pass cleanly.
    EXPECT_TRUE(expectSemaPasses(
        "void swap_ref(int& a, int& b) { int t = a; a = b; b = t; }\n"
        "void bounce(int x[], int y[]) { swap_ref(x[0], y[0]); }\n"
        "int main() {\n"
        "    int buf1[4] = {1, 2, 3, 4};\n"
        "    int buf2[4] = {5, 6, 7, 8};\n"
        "    int a[] = buf1[0..4];\n"
        "    int b[] = buf2[0..4];\n"
        "    bounce(a, b);\n"
        "    return buf1[0] + buf2[0];\n"
        "}\n"));
    return true;
}






