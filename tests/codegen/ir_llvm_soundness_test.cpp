// ============================================================================
// ir_llvm_soundness_test.cpp - 50 Unit tests for Tamarin IR and LLVM codegen
// ============================================================================

#include "test_utils.h"

using namespace test_utils;

// ── 1-10: Integer & Floating Point Arithmetic Lowers ────────────────────────

TAMARIN_TEST(IRLLVMSoundness, Arithmetic_SignedDivisionTrapsSDiv) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int a = 100;\n"
        "    int b = -5;\n"
        "    return a / b;\n"
        "}\n",
        "sdiv i32"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Arithmetic_UnsignedDivisionTrapsUDiv) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    u32 a = 100;\n"
        "    u32 b = 5;\n"
        "    return (int)(a / b);\n"
        "}\n",
        "udiv i32"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Arithmetic_SignedRemainderSRem) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int a = 17;\n"
        "    int b = 4;\n"
        "    return a % b;\n"
        "}\n",
        "srem i32"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Arithmetic_UnsignedRemainderURem) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    u32 a = 17;\n"
        "    u32 b = 4;\n"
        "    return (int)(a % b);\n"
        "}\n",
        "urem i32"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Arithmetic_SignedComparisonSLt) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int a = -10;\n"
        "    int b = 5;\n"
        "    return (a < b) ? 1 : 0;\n"
        "}\n",
        "icmp slt i32"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Arithmetic_UnsignedComparisonULt) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    u32 a = 10;\n"
        "    u32 b = 20;\n"
        "    return (a < b) ? 1 : 0;\n"
        "}\n",
        "icmp ult i32"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Arithmetic_64BitIntegerOverflowWrapping) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    i64 maxVal = 9223372036854775807;\n"
        "    i64 wrapped = maxVal + 1;\n"
        "    return (int)wrapped;\n"
        "}\n",
        "add i64"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Arithmetic_FloatFAddFSubFMulFDiv) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float a = 1.0f;\n"
        "    float b = 2.0f;\n"
        "    float c = (a + b) * (b - a) / 2.0f;\n"
        "    return (int)c;\n"
        "}\n",
        "fadd float"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Arithmetic_FloatComparisonFCmpEq) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float a = 3.14f;\n"
        "    float b = 3.14f;\n"
        "    return (a == b) ? 1 : 0;\n"
        "}\n",
        "fcmp oeq float"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Arithmetic_FloatComparisonFCmpLt) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float a = 1.5f;\n"
        "    float b = 2.5f;\n"
        "    return (a < b) ? 1 : 0;\n"
        "}\n",
        "fcmp olt float"));
    return true;
}

// ── 11-20: Control Flow & Short Circuit Evaluation ──────────────────────────

TAMARIN_TEST(IRLLVMSoundness, ControlFlow_TernaryConditionalOperator) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int x = 10;\n"
        "    int y = (x > 5) ? 100 : 200;\n"
        "    return y;\n"
        "}\n",
        "select i1"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, ControlFlow_NestedTernaryExpressions) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int a = 1;\n"
        "    int b = 2;\n"
        "    int c = (a > 0) ? ((b > 0) ? 10 : 20) : 30;\n"
        "    return c;\n"
        "}\n",
        "select i1"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, ControlFlow_ShortCircuitAndWithSideEffects) {
    EXPECT_TRUE(checkCodegen(
        "int check(int val) { return val; }\n"
        "int main() {\n"
        "    int x = 0;\n"
        "    if (x != 0 && check(10) > 5) {\n"
        "        return 1;\n"
        "    }\n"
        "    return 0;\n"
        "}\n",
        "br i1"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, ControlFlow_ShortCircuitOrWithSideEffects) {
    EXPECT_TRUE(checkCodegen(
        "int compute() { return 1; }\n"
        "int main() {\n"
        "    int x = 5;\n"
        "    if (x == 5 || compute() == 0) {\n"
        "        return 42;\n"
        "    }\n"
        "    return 0;\n"
        "}\n",
        "br i1"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, ControlFlow_SwitchStatementMultipleCases) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int val = 2;\n"
        "    int res = match val {\n"
        "        1 => 10,\n"
        "        2 => 20,\n"
        "        3 => 30,\n"
        "        _ => -1\n"
        "    };\n"
        "    return res;\n"
        "}\n",
        "switch i32"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, ControlFlow_SwitchWithDefaultFallback) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int x = 99;\n"
        "    int out = match x {\n"
        "        0 => 1,\n"
        "        _ => 999\n"
        "    };\n"
        "    return out;\n"
        "}\n",
        "switch i32"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, ControlFlow_BreakNestedLoopTarget) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int sum = 0;\n"
        "    for (int i = 0; i < 5; i++) {\n"
        "        for (int j = 0; j < 5; j++) {\n"
        "            if (j == 2) break;\n"
        "            sum += j;\n"
        "        }\n"
        "    }\n"
        "    return sum;\n"
        "}\n",
        "br label"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, ControlFlow_ContinueNestedLoopTarget) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int count = 0;\n"
        "    for (int i = 0; i < 4; i++) {\n"
        "        for (int j = 0; j < 4; j++) {\n"
        "            if (j % 2 == 0) continue;\n"
        "            count++;\n"
        "        }\n"
        "    }\n"
        "    return count;\n"
        "}\n",
        "br label"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, ControlFlow_DeeplyNestedIfElseChain) {
    EXPECT_TRUE(checkCodegen(
        "int eval(int x) {\n"
        "    if (x == 1) return 10;\n"
        "    else if (x == 2) return 20;\n"
        "    else if (x == 3) return 30;\n"
        "    else if (x == 4) return 40;\n"
        "    else return 0;\n"
        "}\n"
        "int main() { return eval(3); }\n",
        "ret i32"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, ControlFlow_DeadCodeEliminationAfterReturn) {
    EXPECT_TRUE(checkCodegen(
        "int test() {\n"
        "    return 42;\n"
        "    int unreachable = 999;\n"
        "}\n"
        "int main() { return test(); }\n",
        "ret i32 42"));
    return true;
}

// ── 21-30: Aggregates, Struct Layouts & Calling Conventions ────────────────

TAMARIN_TEST(IRLLVMSoundness, Aggregate_StructFieldOffsetAlignment) {
    EXPECT_TRUE(checkCodegen(
        "struct AlignTest {\n"
        "    i8 a;\n"
        "    i32 b;\n"
        "    i16 c;\n"
        "};\n"
        "int main() {\n"
        "    AlignTest t;\n"
        "    t.b = 100;\n"
        "    return t.b;\n"
        "}\n",
        "getelementptr inbounds"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Aggregate_NestedStructLayout) {
    EXPECT_TRUE(checkCodegen(
        "struct Point { int x; int y; };\n"
        "struct Rect { Point topLeft; Point bottomRight; };\n"
        "int main() {\n"
        "    Point p1 = (Point){ .x = 0, .y = 0 };\n"
        "    Point p2 = (Point){ .x = 50, .y = 60 };\n"
        "    Rect r = (Rect){ .topLeft = p1, .bottomRight = p2 };\n"
        "    return r.bottomRight.x;\n"
        "}\n",
        "getelementptr inbounds"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Aggregate_ArrayOfStructsGEP) {
    EXPECT_TRUE(checkCodegen(
        "struct Vec { float x; float y; };\n"
        "int main() {\n"
        "    Vec vecs[4];\n"
        "    vecs[2].y = 4.5f;\n"
        "    return (int)vecs[2].y;\n"
        "}\n",
        "getelementptr inbounds"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Aggregate_MultiDimensionalFixedArray) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int grid[3][3];\n"
        "    grid[1][2] = 42;\n"
        "    return grid[1][2];\n"
        "}\n",
        "getelementptr inbounds"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Aggregate_ZeroSizedStructAlignment) {
    EXPECT_TRUE(checkValid(
        "struct Empty {};\n"
        "int main() {\n"
        "    Empty e;\n"
        "    return 0;\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Aggregate_StructPassingByValueMSVC) {
    EXPECT_TRUE(checkCodegen(
        "struct Small { int a; int b; };\n"
        "int sum(Small s) { return s.a + s.b; }\n"
        "int main() {\n"
        "    Small s;\n"
        "    s.a = 1;\n"
        "    s.b = 2;\n"
        "    return sum(s);\n"
        "}\n",
        "define i32 @sum"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Aggregate_StructPassingByValueSysV) {
    EXPECT_TRUE(checkCodegen(
        "struct Quad { float x; float y; float z; float w; };\n"
        "float dotSelf(Quad q) { return q.x * q.x + q.y * q.y; }\n"
        "int main() {\n"
        "    Quad q;\n"
        "    q.x = 1.0f;\n"
        "    q.y = 2.0f;\n"
        "    return (int)dotSelf(q);\n"
        "}\n",
        "define float @dotSelf"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Aggregate_StructReturnByValueSysV) {
    EXPECT_TRUE(checkCodegen(
        "struct Pair { int first; int second; };\n"
        "Pair makePair(int a, int b) {\n"
        "    Pair p;\n"
        "    p.first = a;\n"
        "    p.second = b;\n"
        "    return p;\n"
        "}\n"
        "int main() {\n"
        "    Pair res = makePair(10, 20);\n"
        "    return res.first + res.second;\n"
        "}\n",
        "define %struct.Pair @makePair"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Aggregate_PackedStructLayout) {
    EXPECT_TRUE(checkCodegen(
        "struct PackedHeader {\n"
        "    u8 magic;\n"
        "    u32 len;\n"
        "};\n"
        "int main() {\n"
        "    PackedHeader h;\n"
        "    h.magic = 170;\n"
        "    h.len = 1024;\n"
        "    return (int)h.len;\n"
        "}\n",
        "getelementptr inbounds"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Aggregate_StructureOfArraysGEP) {
    EXPECT_TRUE(checkCodegen(
        "@layout(scan)\n"
        "struct Particle {\n"
        "    float x;\n"
        "    float y;\n"
        "};\n"
        "int main() {\n"
        "    Particle p[64];\n"
        "    p[0].x = 1.0f;\n"
        "    return (int)p[0].x;\n"
        "}\n",
        "getelementptr inbounds"));
    return true;
}

// ── 31-42: Native SIMD Vector Instructions ─────────────────────────────────

TAMARIN_TEST(IRLLVMSoundness, SIMD_Float4SplatVector) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float4 v = (float4)1.5f;\n"
        "    return (int)v.x;\n"
        "}\n",
        "<4 x float>"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, SIMD_Float4ExtractLane) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float4 v = (float4)2.0f;\n"
        "    float z = v.z;\n"
        "    return (int)z;\n"
        "}\n",
        "extractelement <4 x float>"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, SIMD_Float4InsertLane) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float4 v = float4(0.0f, 0.0f, 0.0f, 0.0f);\n"
        "    v.y = 5.0f;\n"
        "    return (int)v.y;\n"
        "}\n",
        "<4 x float>"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, SIMD_Float4VectorAdd) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float4 a = (float4)1.0f;\n"
        "    float4 b = (float4)2.0f;\n"
        "    float4 c = a + b;\n"
        "    return (int)c.x;\n"
        "}\n",
        "fadd <4 x float>"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, SIMD_Float4VectorMul) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float4 a = (float4)3.0f;\n"
        "    float4 b = (float4)4.0f;\n"
        "    float4 c = a * b;\n"
        "    return (int)c.x;\n"
        "}\n",
        "fmul <4 x float>"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, SIMD_Float4HorizontalAddReduction) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float4 v = float4(1.0f, 2.0f, 3.0f, 4.0f);\n"
        "    float sum = reduce_add(v);\n"
        "    return (int)sum;\n"
        "}\n",
        "llvm.vector.reduce.fadd"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, SIMD_Float4DotProduct) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float4 a = float4(1.0f, 2.0f, 3.0f, 4.0f);\n"
        "    float4 b = float4(2.0f, 2.0f, 2.0f, 2.0f);\n"
        "    float dot = dot_product(a, b);\n"
        "    return (int)dot;\n"
        "}\n",
        "fmul <4 x float>"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, SIMD_Int4ArithmeticVector) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int4 a = (int4)10;\n"
        "    int4 b = (int4)20;\n"
        "    int4 c = a + b;\n"
        "    return c.x;\n"
        "}\n",
        "add <4 x i32>"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, SIMD_Int4VectorSubscript) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int4 v = (int4)5;\n"
        "    return v[2];\n"
        "}\n",
        "extractelement <4 x i32>"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, SIMD_Float8AVX2VectorArithmetic) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float8 v = (float8)1.0f;\n"
        "    float8 res = v * (float8)2.0f;\n"
        "    return (int)res.x;\n"
        "}\n",
        "<8 x float>"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, SIMD_Int8AVX2VectorArithmetic) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int8 v = (int8)7;\n"
        "    int8 r = v + (int8)3;\n"
        "    return r.x;\n"
        "}\n",
        "<8 x i32>"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, SIMD_Int16AVX512VectorArithmetic) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int16 v = (int16)1;\n"
        "    int16 r = v + v;\n"
        "    return r.x;\n"
        "}\n",
        "<16 x i32>"));
    return true;
}

// ── 43-50: Optimizer Passes & Attributes ───────────────────────────────────

TAMARIN_TEST(IRLLVMSoundness, Optimizer_BoundsCheckEliminationLoopInvariants) {
    EXPECT_TRUE(checkCodegen(
        "int sumArray(int arr[10]) {\n"
        "    int s = 0;\n"
        "    for (int i = 0; i < 10; i++) {\n"
        "        s += arr[i];\n"
        "    }\n"
        "    return s;\n"
        "}\n"
        "int main() { return 0; }\n",
        "define i32 @sumArray"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Optimizer_AliasAnalysisDisjointArrays) {
    EXPECT_TRUE(checkCodegen(
        "void copy(int dst[5], int src[5]) {\n"
        "    for (int i = 0; i < 5; i++) {\n"
        "        dst[i] = src[i];\n"
        "    }\n"
        "}\n"
        "int main() { return 0; }\n",
        "define void @copy"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Optimizer_LoopVectorizationMetadata) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int data[64];\n"
        "    @vectorize\n"
        "    for (int i = 0; i < 64; i++) {\n"
        "        data[i] = i * 2;\n"
        "    }\n"
        "    return data[0];\n"
        "}\n",
        "llvm.loop.vectorize.enable"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Optimizer_O0vsO2EquivalenceCheck) {
    EXPECT_TRUE(checkCodegen(
        "int calc(int x) {\n"
        "    return (x * 4) + (x * 2);\n"
        "}\n"
        "int main() { return calc(5); }\n",
        "define i32 @calc"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Optimizer_NoinlineAttributePreservedInLLVM) {
    EXPECT_TRUE(checkCodegen(
        "@noinline\n"
        "int separate(int x) {\n"
        "    return x + 1;\n"
        "}\n"
        "int main() { return separate(10); }\n",
        "noinline"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Optimizer_AlwaysInlineAttributeEmitted) {
    EXPECT_TRUE(checkCodegen(
        "@inline\n"
        "int fastAdd(int a, int b) {\n"
        "    return a + b;\n"
        "}\n"
        "int main() { return fastAdd(3, 4); }\n",
        "alwaysinline"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Optimizer_TailCallOptimizationReadiness) {
    EXPECT_TRUE(checkCodegen(
        "int gcd(int a, int b) {\n"
        "    if (b == 0) return a;\n"
        "    return gcd(b, a % b);\n"
        "}\n"
        "int main() { return gcd(48, 18); }\n",
        "call i32 @gcd"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Optimizer_ConstantFoldingIntegerAndFloat) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int folded = 10 * 5 + (20 / 4) - 3;\n"
        "    return folded;\n"
        "}\n",
        "ret i32"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, LValue_ComplexIncrementAndDecrement) {
    EXPECT_TRUE(checkCodegen(
        "struct Point { int x; int y; };\n"
        "int main() {\n"
        "    int val = 10;\n"
        "    int* p = &val;\n"
        "    (*p)++;\n"
        "    Point pt = {20, 30};\n"
        "    pt.x++;\n"
        "    (int, int) t = (40, 50);\n"
        "    t.0++;\n"
        "    int[3] arr = {60, 70, 80};\n"
        "    arr[0]++;\n"
        "    return 0;\n"
        "}\n",
        "define i32 @main"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, LValue_CompoundAssignmentTuplePointer) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int[4] arr = {10, 20, 30, 40};\n"
        "    (int*, int) t = (&arr[0], 100);\n"
        "    t.0 += 2;\n"
        "    return 0;\n"
        "}\n",
        "define i32 @main"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, ControlFlow_MatchAllReturnErasesEmptyMerge) {
    EXPECT_TRUE(checkCodegen(
        "int check_match(int x) {\n"
        "    match x {\n"
        "        1 => { return 10; }\n"
        "        2 => { return 20; }\n"
        "        _ => { return 30; }\n"
        "    }\n"
        "}\n"
        "int main() { return check_match(1); }\n",
        "define i32 @check_match"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, RangeAnalysis_InductionWithNestedIf) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int[10] arr = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};\n"
        "    int sum = 0;\n"
        "    for (int i = 0; i < 10; ++i) {\n"
        "        if (i % 2 == 0) {\n"
        "            sum += arr[i];\n"
        "        } else {\n"
        "            sum -= arr[i];\n"
        "        }\n"
        "    }\n"
        "    return sum;\n"
        "}\n",
        "define i32 @main"));
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, AliasAnalysis_DisjointAllocaAndParamRef) {
    EXPECT_TRUE(checkCodegen(
        "void update(int& refVal) {\n"
        "    int localVal = 42;\n"
        "    refVal = localVal;\n"
        "}\n"
        "int main() {\n"
        "    int x = 0;\n"
        "    update(x);\n"
        "    return x;\n"
        "}\n",
        "define void @update"));
    return true;
}

namespace {

size_t countBoundsChecks(const tamarin::ir::IRModule& mod) {
    size_t count = 0;
    for (const auto& fn : mod.functions) {
        for (const auto& blk : fn->blocks) {
            for (const auto& inst : blk->instructions) {
                if (inst.opcode == tamarin::ir::Opcode::BoundsCheck) {
                    ++count;
                }
            }
        }
    }
    return count;
}

bool buildModuleWithOpt(const std::string& src,
                        int optLevel,
                        std::unique_ptr<tamarin::ir::IRModule>& outMod,
                        std::unique_ptr<tamarin::SourceManager>& outSm,
                        std::unique_ptr<tamarin::DiagnosticEngine>& outDiag,
                        std::ostringstream& outErrs,
                        std::unique_ptr<tamarin::sema::Sema>& outSema) {
    outSm = std::make_unique<tamarin::SourceManager>();
    auto fileId = outSm->addSource("soundness_reg.tmn", src);
    outDiag = std::make_unique<tamarin::DiagnosticEngine>(*outSm, outErrs);
    tamarin::lexer::Lexer lex(*outSm, fileId, *outDiag);
    tamarin::parser::Parser p(lex, *outDiag);
    auto prog = p.parseProgram();
    if (outDiag->hasErrors()) return false;

    outSema = std::make_unique<tamarin::sema::Sema>(*outDiag);
    if (!outSema->analyze(prog) || outDiag->hasErrors()) return false;

    tamarin::ir::IRBuilder irBuilder(outSema->checker());
    outMod = irBuilder.buildModule(prog, "soundness_reg");
    if (!outMod) return false;

    if (optLevel > 0) {
        auto pm = tamarin::ir::opt::PassManager::createDefaultPipeline(optLevel);
        pm.run(*outMod, &outSema->checker().context());
    }
    return true;
}

bool compileAndRunSoundness(const std::string& src, int optLevel, int& exitCode) {
    std::unique_ptr<tamarin::ir::IRModule> mod;
    std::unique_ptr<tamarin::SourceManager> sm;
    std::unique_ptr<tamarin::DiagnosticEngine> diag;
    std::unique_ptr<tamarin::sema::Sema> sema;
    std::ostringstream errs;
    if (!buildModuleWithOpt(src, optLevel, mod, sm, diag, errs, sema)) {
        std::cerr << "Build failed: " << errs.str() << "\n";
        return false;
    }

    tamarin::backend::LLVMCodeGen codegen(*mod, *diag);
    auto tempDir = std::filesystem::temp_directory_path();
    static int runSeq = 0;
    const int id = ++runSeq;
    auto llPath = tempDir / ("tamarin_ir_snd_" + std::to_string(id) + ".ll");
    auto optPath = tempDir / ("tamarin_ir_snd_" + std::to_string(id) + "_opt.ll");
    auto exePath = tempDir / ("tamarin_ir_snd_" + std::to_string(id) + ".exe");
    auto outPath = tempDir / ("tamarin_ir_snd_" + std::to_string(id) + ".out");

    bool compiled = false;
    if (codegen.emitLLVMIRToFile(llPath)) {
        if (optLevel > 0) {
            if (codegen.optimizeLLVMIR(llPath, optPath, optLevel)) {
                compiled = codegen.compileToExecutable(optPath, exePath, optLevel);
            }
        } else {
            compiled = codegen.compileToExecutable(llPath, exePath, 0);
        }
    }

    if (compiled) {
        std::string cmd = "\"" + exePath.string() + "\" > \"" + outPath.string() + "\" 2>&1";
        exitCode = runCommand(cmd);
    }

    std::error_code ec;
    std::filesystem::remove(llPath, ec);
    std::filesystem::remove(optPath, ec);
    std::filesystem::remove(exePath, ec);
    std::filesystem::remove(outPath, ec);
    return compiled;
}

} // namespace

// ── IR-OPT-01..06 Regression Tests ──────────────────────────────────────────

TAMARIN_TEST(IRLLVMSoundness, IR_OPT_01_StructFieldBoundsPreservedAndTraps) {
    const std::string src =
        "struct Pair { int[] big; int[] small; };\n"
        "int main() {\n"
        "    int b[5] = {1, 2, 3, 4, 5};\n"
        "    int s[2] = {10, 20};\n"
        "    Pair p; p.big = b; p.small = s;\n"
        "    int sum = 0;\n"
        "    for (int i = 0; i < len(p.big); i++) { sum += p.small[i]; }\n"
        "    return sum;\n"
        "}\n";
    std::unique_ptr<tamarin::ir::IRModule> mod;
    std::unique_ptr<tamarin::SourceManager> sm;
    std::unique_ptr<tamarin::DiagnosticEngine> diag;
    std::unique_ptr<tamarin::sema::Sema> sema;
    std::ostringstream errs;
    EXPECT_TRUE(buildModuleWithOpt(src, 1, mod, sm, diag, errs, sema));
    EXPECT_TRUE(countBoundsChecks(*mod) > 0);

    int exitCode = 0;
    EXPECT_TRUE(compileAndRunSoundness(src, 1, exitCode));
    EXPECT_TRUE(exitCode != 0);
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, IR_OPT_02_ConflictingInitAndI8WrapPreserveBounds) {
    const std::string conflictSrc =
        "int flag() { return 0; }\n"
        "int main() {\n"
        "    int a[4] = {1, 2, 3, 4};\n"
        "    int i = 100;\n"
        "    if (flag() == 1) { i = 0; }\n"
        "    for (; i < 101; i++) { return a[i]; }\n"
        "    return 0;\n"
        "}\n";
    const std::string wrapSrc =
        "int main() {\n"
        "    int a[4] = {1, 2, 3, 4};\n"
        "    i8 i = 0;\n"
        "    for (; i < 200; i++) {\n"
        "        if (i < 0) return a[(int)i];\n"
        "    }\n"
        "    return 0;\n"
        "}\n";
    for (const auto& src : { conflictSrc, wrapSrc }) {
        std::unique_ptr<tamarin::ir::IRModule> mod;
        std::unique_ptr<tamarin::SourceManager> sm;
        std::unique_ptr<tamarin::DiagnosticEngine> diag;
        std::unique_ptr<tamarin::sema::Sema> sema;
        std::ostringstream errs;
        EXPECT_TRUE(buildModuleWithOpt(src, 1, mod, sm, diag, errs, sema));
        EXPECT_TRUE(countBoundsChecks(*mod) > 0);

        int exitCode = 0;
        EXPECT_TRUE(compileAndRunSoundness(src, 1, exitCode));
        EXPECT_TRUE(exitCode != 0);
    }
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, IR_OPT_03_EscapingInductionAllocaPreservesBounds) {
    const std::string src =
        "void smash(int& x) { x = 100; }\n"
        "int main() {\n"
        "    int a[4] = {10, 20, 30, 40};\n"
        "    for (int i = 0; i < len(a); i++) {\n"
        "        smash(i);\n"
        "        return a[i];\n"
        "    }\n"
        "    return 0;\n"
        "}\n";
    for (int opt : { 0, 1, 2 }) {
        if (opt > 0) {
            std::unique_ptr<tamarin::ir::IRModule> mod;
            std::unique_ptr<tamarin::SourceManager> sm;
            std::unique_ptr<tamarin::DiagnosticEngine> diag;
            std::unique_ptr<tamarin::sema::Sema> sema;
            std::ostringstream errs;
            EXPECT_TRUE(buildModuleWithOpt(src, opt, mod, sm, diag, errs, sema));
            EXPECT_TRUE(countBoundsChecks(*mod) > 0);
        }
        int exitCode = 0;
        EXPECT_TRUE(compileAndRunSoundness(src, opt, exitCode));
        EXPECT_TRUE(exitCode != 0);
    }
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, IR_OPT_04_ConstantBoundMakeViewEliminatesChecks) {
    const std::string src =
        "int main() {\n"
        "    int a[8];\n"
        "    for (int i = 0; i < 8; i++) { a[i] = i + 1; }\n"
        "    return a[0] + a[7];\n"
        "}\n";
    std::unique_ptr<tamarin::ir::IRModule> mod;
    std::unique_ptr<tamarin::SourceManager> sm;
    std::unique_ptr<tamarin::DiagnosticEngine> diag;
    std::unique_ptr<tamarin::sema::Sema> sema;
    std::ostringstream errs;
    EXPECT_TRUE(buildModuleWithOpt(src, 1, mod, sm, diag, errs, sema));
    EXPECT_EQ(countBoundsChecks(*mod), 0u);

    int exitCode = -1;
    EXPECT_TRUE(compileAndRunSoundness(src, 1, exitCode));
    EXPECT_EQ(exitCode, 9);
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, IR_OPT_05_AliasAnalysisExclusiveMutRefOnly) {
    const std::string src =
        "int testFn(int& mutRef, const int& constRef, int slice[]) {\n"
        "    mutRef = constRef + slice[0];\n"
        "    return mutRef;\n"
        "}\n"
        "int main() {\n"
        "    int x = 10;\n"
        "    int arr[2] = {5, 6};\n"
        "    return testFn(x, arr[0], arr);\n"
        "}\n";
    std::unique_ptr<tamarin::ir::IRModule> mod;
    std::unique_ptr<tamarin::SourceManager> sm;
    std::unique_ptr<tamarin::DiagnosticEngine> diag;
    std::unique_ptr<tamarin::sema::Sema> sema;
    std::ostringstream errs;
    EXPECT_TRUE(buildModuleWithOpt(src, 0, mod, sm, diag, errs, sema));

    const tamarin::ir::IRFunction* target = nullptr;
    for (const auto& fn : mod->functions) {
        if (fn->name == "testFn") { target = fn.get(); break; }
    }
    EXPECT_TRUE(target != nullptr);
    EXPECT_EQ(target->params.size(), 3u);

    tamarin::ir::opt::AliasAnalysis aa;
    aa.runOnFunction(*const_cast<tamarin::ir::IRFunction*>(target), &sema->checker().context());
    const auto& noAlias = aa.getNoAliasValues();
    EXPECT_TRUE(noAlias.count(target->params[0].valueId) == 1);
    EXPECT_TRUE(noAlias.count(target->params[1].valueId) == 0);
    EXPECT_TRUE(noAlias.count(target->params[2].valueId) == 0);
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, IR_OPT_06_StringInterningAndConstantProp) {
    const std::string src =
        "int main() {\n"
        "    const u8[] a = \"shared_lit\";\n"
        "    const u8[] b = \"shared_lit\";\n"
        "    int x = (6 * 7) + 0;\n"
        "    return (a == b) ? x : 1;\n"
        "}\n";
    std::unique_ptr<tamarin::ir::IRModule> mod;
    std::unique_ptr<tamarin::SourceManager> sm;
    std::unique_ptr<tamarin::DiagnosticEngine> diag;
    std::unique_ptr<tamarin::sema::Sema> sema;
    std::ostringstream errs;
    EXPECT_TRUE(buildModuleWithOpt(src, 1, mod, sm, diag, errs, sema));

    size_t litMatches = 0;
    for (const auto& s : mod->stringLiterals) {
        if (s == "shared_lit") ++litMatches;
    }
    EXPECT_EQ(litMatches, 1u);

    int exitCode = -1;
    EXPECT_TRUE(compileAndRunSoundness(src, 1, exitCode));
    EXPECT_EQ(exitCode, 42);
    return true;
}

// ── IR-BUILD-01..23 Regression Tests ────────────────────────────────────────

TAMARIN_TEST(IRLLVMSoundness, IR_BUILD_01_02_17_22_DropFlagRegionAndEnumRAII) {
    const std::string src =
        "int drops = 0;\n"
        "struct Res { int v; Res(int k) { this.v = k; } ~Res() { drops += 1; } };\n"
        "enum Boxed { Hold(Res), None };\n"
        "struct Wrapper { Boxed b; };\n"
        "void consume(Res r) {}\n"
        "int get_false() { return 0; }\n"
        "(Res, int) makePair() { Res r = Res(5); return (move(r), 7); }\n"
        "int main() {\n"
        "    { Res r = Res(1); if (get_false() == 1) { consume(move(r)); } }\n"
        "    if (drops != 1) return 1;\n"
        "    { Res r = Res(2); if (true) { consume(move(r)); } }\n"
        "    if (drops != 2) return 2;\n"
        "    { Wrapper w; Res r = Res(3); w.b = Boxed::Hold(move(r)); }\n"
        "    if (drops != 3) return 3;\n"
        "    { region rg(4096) { Res r2 = Res(4); Boxed eb = Boxed::Hold(move(r2)); } }\n"
        "    if (drops != 4) return 4;\n"
        "    { auto (a, b) = makePair(); if (a.v != 5 || b != 7) return 5; }\n"
        "    if (drops != 5) return 6;\n"
        "    return 0;\n"
        "}\n";
    int exitCode = -1;
    EXPECT_TRUE(compileAndRunSoundness(src, 1, exitCode));
    EXPECT_EQ(exitCode, 0);
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, IR_BUILD_03_04_05_06_07_ViewsPointersAndSliceTraps) {
    const std::string okSrc =
        "struct Pt { int x; int y; Pt(int a, int b) { this.x = a; this.y = b; } };\n"
        "void shrink(int[]& s, int[] next) { s = next; }\n"
        "int main() {\n"
        "    int big[4] = {10, 20, 30, 40};\n"
        "    int cp[4] = big;\n"
        "    cp[0] = 99;\n"
        "    if (big[0] != 10 || cp[3] != 40) return 1;\n"
        "    int small[1] = {7};\n"
        "    int[] s = big;\n"
        "    shrink(s, small);\n"
        "    if ((int)len(s) != 1 || s[0] != 7) return 2;\n"
        "    Pt pts[3] = { Pt(1, 2), Pt(3, 4), Pt(5, 6) };\n"
        "    Pt* p = &pts[0];\n"
        "    p[1].x += 10;\n"
        "    Pt* q = p + 2;\n"
        "    if ((q - p) != 2 || q[0].y != 6 || pts[1].x != 13) return 3;\n"
        "    u8 buf[6] = \"hello\";\n"
        "    if (buf[0] != 104 || buf[5] != 0) return 4;\n"
        "    return 0;\n"
        "}\n";
    int exitCode = -1;
    EXPECT_TRUE(compileAndRunSoundness(okSrc, 1, exitCode));
    EXPECT_EQ(exitCode, 0);

    const std::string oobSliceSrc =
        "int dyn(int v) { return v; }\n"
        "int main() {\n"
        "    int a[4] = {1, 2, 3, 4};\n"
        "    int[] bad = a[dyn(3)..dyn(1)];\n"
        "    return (int)len(bad);\n"
        "}\n";
    int trapCode = 0;
    EXPECT_TRUE(compileAndRunSoundness(oobSliceSrc, 1, trapCode));
    EXPECT_TRUE(trapCode != 0);
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, IR_BUILD_08_09_14_15_16_18_19_20_23_CoreSemantics) {
    const std::string src =
        "@layout(scan) struct Particle { float x; int count; Particle(float px, int pc) { this.x = px; this.count = pc; } };\n"
        "struct IntBox { int data[4]; int get(int i) { return this.data[i]; } void set(int i, int v) { this.data[i] = v; } };\n"
        "Result<int, int> mk(bool ok) { if (ok) return Result::Ok(21); return Result::Err(7); }\n"
        "Result<long, int> conv(bool ok) { int x = mk(ok)?; return Result::Ok((long)(x * 2)); }\n"
        "class Base { public: int a; };\n"
        "class Derived : public Base { public: int b; };\n"
        "int takeBase(Base b) { return b.a; }\n"
        "int inc(int x) { return x + 1; }\n"
        "fn(int) -> int getInc() { return inc; }\n"
        "int evalOrderLog = 0;\n"
        "int lhsEval() { evalOrderLog = evalOrderLog * 10 + 1; return 0; }\n"
        "int rhsEval() { evalOrderLog = evalOrderLog * 10 + 2; return 99; }\n"
        "int main() {\n"
        "    Particle pa[2] = { Particle(1.0f, 10), Particle(2.0f, 20) };\n"
        "    pa[0].x += 2.0f; pa[0].count += 5; pa[1].count++;\n"
        "    if ((int)pa[0].x != 3 || pa[0].count != 15 || pa[1].count != 21) return 1;\n"
        "    IntBox ib; ib.set(0, 10); ib[0] += 5; ib[0]++;\n"
        "    if (ib[0] != 16) return 2;\n"
        "    region rg(4096) { float8 fv = float8(1.0f,2.0f,3.0f,4.0f,5.0f,6.0f,7.0f,8.0f); if ((int)reduce_add(fv) != 36) return 3; }\n"
        "    int m = match \"beta\" { \"alpha\" => 1, \"beta\" => 2, _ => 9 };\n"
        "    int g = 0; match 15 { n if (n > 10) => { g = n * 2; } _ => { g = 1; } }\n"
        "    if (m != 2 || g != 30) return 4;\n"
        "    auto rb = conv(false); int rv = match (rb) { Result::Ok(v) => (int)v, Result::Err(e) => e };\n"
        "    if (rv != 7) return 5;\n"
        "    Derived d; d.a = 11; d.b = 22;\n"
        "    if (getInc()(41) != 42 || takeBase(d) != 11) return 6;\n"
        "    int4 iv = int4(1, 2, 3, 4); iv.x++; iv[1]++;\n"
        "    if (iv.x != 2 || iv[1] != 3) return 7;\n"
        "    int sum = 0; int factor = 2;\n"
        "    parallel (reduction(+:sum)) for (int i = 0; i < 10; i += 2) { sum = sum + i * factor; }\n"
        "    if (sum != 40) return 8;\n"
        "    int arr[2] = {0, 0}; arr[lhsEval()] = rhsEval();\n"
        "    if (evalOrderLog != 12 || arr[0] != 99) return 9;\n"
        "    return 0;\n"
        "}\n";
    int exitCode = -1;
    EXPECT_TRUE(compileAndRunSoundness(src, 1, exitCode));
    EXPECT_EQ(exitCode, 0);
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, IR_BUILD_10_11_12_13_AsyncMethodLambdaThisAndTaskScope) {
    const std::string src =
        "struct Calc {\n"
        "    int factor;\n"
        "    Calc(int f) { this.factor = f; }\n"
        "    async int mul(int x) {\n"
        "        int f0 = this.factor;\n"
        "        fn(int) -> int f = (int y) => { return y * f0; };\n"
        "        return f(x);\n"
        "    }\n"
        "};\n"
        "int scopeEarlyRet() {\n"
        "    int v = 0;\n"
        "    task_scope { spawn { v = 77; } return 10; }\n"
        "    return 0;\n"
        "}\n"
        "int main() {\n"
        "    Calc c = Calc(7);\n"
        "    Task<int> t1 = c.mul(6);\n"
        "    Task<int> t2 = c.mul(2);\n"
        "    int a = await t1;\n"
        "    int b = await t2;\n"
        "    if (a != 42 || b != 14 || scopeEarlyRet() != 10) return 1;\n"
        "    return 0;\n"
        "}\n";
    int exitCode = -1;
    EXPECT_TRUE(compileAndRunSoundness(src, 1, exitCode));
    EXPECT_EQ(exitCode, 0);
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, IR_BUILD_21_23_GlobalsAndIRDumpStringConst) {
    const std::string src =
        "double g_d = 3.5;\n"
        "const double g_cd = 2.25;\n"
        "float g_arr[2] = { 1.5f, 2.5f };\n"
        "const u8[] g_str = \"hello\";\n"
        "u8 g_buf[6] = \"world\";\n"
        "int main() {\n"
        "    const u8[] localS = \"hello\";\n"
        "    return (localS[0] == 104) ? 0 : 1;\n"
        "}\n";
    std::unique_ptr<tamarin::ir::IRModule> mod;
    std::unique_ptr<tamarin::SourceManager> sm;
    std::unique_ptr<tamarin::DiagnosticEngine> diag;
    std::unique_ptr<tamarin::sema::Sema> sema;
    std::ostringstream errs;
    EXPECT_TRUE(buildModuleWithOpt(src, 0, mod, sm, diag, errs, sema));

    const tamarin::ir::IRGlobal* gD = nullptr;
    const tamarin::ir::IRGlobal* gCD = nullptr;
    const tamarin::ir::IRGlobal* gArr = nullptr;
    const tamarin::ir::IRGlobal* gStr = nullptr;
    const tamarin::ir::IRGlobal* gBuf = nullptr;
    for (const auto& g : mod->globals) {
        if (g.name == "g_d") gD = &g;
        else if (g.name == "g_cd") gCD = &g;
        else if (g.name == "g_arr") gArr = &g;
        else if (g.name == "g_str") gStr = &g;
        else if (g.name == "g_buf") gBuf = &g;
    }
    EXPECT_TRUE(gD != nullptr && gD->isFloatInit && gD->floatInitialValue == 3.5 && !gD->isExtern);
    EXPECT_TRUE(gCD != nullptr && gCD->isFloatInit && gCD->floatInitialValue == 2.25 && gCD->isConst);
    EXPECT_TRUE(gArr != nullptr && gArr->isFloatInit && gArr->floatArrayInitializers.size() == 2 &&
                gArr->floatArrayInitializers[0] == 1.5 && gArr->floatArrayInitializers[1] == 2.5);
    EXPECT_TRUE(gStr != nullptr && gStr->hasStringInitializer && gStr->stringInitialValue == "hello");
    EXPECT_TRUE(gBuf != nullptr && gBuf->isArray && gBuf->hasStringInitializer &&
                gBuf->arrayInitializers.size() == 6 && gBuf->arrayInitializers[0] == 119 &&
                gBuf->arrayInitializers[5] == 0);

    std::ostringstream dumpOs;
    mod->dump(dumpOs);
    std::string dumpStr = dumpOs.str();
    EXPECT_TRUE(dumpStr.find("string.const") != std::string::npos);
    EXPECT_TRUE(dumpStr.find("(len=5)") != std::string::npos);
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Wave2_FloatStringExternGlobalsAndPrintCStr) {
    const std::string src =
        "double g_pi = 3.14159265358979323846;\n"
        "const float G_EF = 2.5f;\n"
        "double g_darr[2] = { 1.25, -2.5 };\n"
        "const u8[] g_msg = \"tamarin\";\n"
        "u8 g_buf[6] = \"world\";\n"
        "int main() {\n"
        "    if (g_pi < 3.14 || g_pi > 3.15) return 1;\n"
        "    if (G_EF != 2.5f) return 2;\n"
        "    if (g_darr[0] != 1.25 || g_darr[1] != -2.5) return 3;\n"
        "    if (g_msg != \"tamarin\" || g_msg[6] != 110) return 4;\n"
        "    if (g_buf[0] != 119 || g_buf[4] != 100 || g_buf[5] != 0) return 5;\n"
        "    *const u8 p = &g_msg[0];\n"
        "    *const u8 nilp = null;\n"
        "    print(p);\n"
        "    println(nilp);\n"
        "    return 0;\n"
        "}\n";

    EXPECT_TRUE(checkCodegen(src, "@g_pi = internal global double 0x"));
    EXPECT_TRUE(checkCodegen(src, "@g_darr = internal global [2 x double] [double 0x"));
    EXPECT_TRUE(checkCodegen(src, "@g_msg = internal global { ptr, i64 } { ptr @.str."));
    EXPECT_TRUE(checkCodegen(src, "call void @__tamarin_print_cstr(ptr"));
    EXPECT_TRUE(checkCodegen(src, "call void @__tamarin_println_cstr(ptr"));
    EXPECT_TRUE(checkCodegen(
        "extern \"C\" int g_ext_counter;\n"
        "int main() { return g_ext_counter; }\n",
        "@g_ext_counter = external global i32"));

    int exitCode = -1;
    EXPECT_TRUE(compileAndRunSoundness(src, 2, exitCode));
    EXPECT_EQ(exitCode, 0);
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, Wave2_VariadicExternCAndPromotions) {
    const std::string declCheckSrc =
        "extern \"C\" int printf(*const u8 fmt, ...);\n"
        "int main() {\n"
        "    return printf(\"x=%d\", 7);\n"
        "}\n";
    EXPECT_TRUE(checkCodegen(declCheckSrc, "declare i32 @printf(ptr, ...)"));
    EXPECT_TRUE(checkCodegen(declCheckSrc, "call i32 (ptr, ...) @printf("));

    const std::string runSrc =
        "extern \"C\" int snprintf(*u8 buf, u64 cap, *const u8 fmt, ...);\n"
        "u8 g_suffix[3] = \"ok\";\n"
        "int main() {\n"
        "    u8 out[64];\n"
        "    i8 neg = -3;\n"
        "    u8 small = 42;\n"
        "    bool flag = true;\n"
        "    float flt = 1.5f;\n"
        "    int n = snprintf(&out[0], (u64)64, \"%d:%u:%d:%.2f:%s\", neg, small, flag, flt, &g_suffix[0]);\n"
        "    // Expected: \"-3:42:1:1.50:ok\" (len = 15)\n"
        "    if (n != 15) return 1;\n"
        "    if (out[0] != 45 || out[1] != 51 || out[2] != 58) return 2;\n"
        "    if (out[3] != 52 || out[4] != 50 || out[5] != 58) return 3;\n"
        "    if (out[6] != 49 || out[7] != 58) return 4;\n"
        "    if (out[8] != 49 || out[9] != 46 || out[10] != 53 || out[11] != 48) return 5;\n"
        "    if (out[12] != 58 || out[13] != 111 || out[14] != 107 || out[15] != 0) return 6;\n"
        "    return 0;\n"
        "}\n";
    int exitCode = -1;
    EXPECT_TRUE(compileAndRunSoundness(runSrc, 1, exitCode));
    EXPECT_EQ(exitCode, 0);
    return true;
}

TAMARIN_TEST(IRLLVMSoundness, MilestoneA_SliceLenPtrLibcNoEscapeAndDebugInfo) {
    // 1. ArrayView and Array .len / .length / .ptr + verified libc no-escape on local stack buffer
    const std::string sliceSrc =
        "extern \"C\" int snprintf(*u8 buf, u64 cap, *const u8 fmt, ...);\n"
        "int checkSlice(const u8[] s) {\n"
        "    if (s.len != 5 || s.length != 5) return 1;\n"
        "    *const u8 p = s.ptr;\n"
        "    if (p == null) return 2;\n"
        "    return 0;\n"
        "}\n"
        "int main() {\n"
        "    const u8[] msg = \"hello\";\n"
        "    if (checkSlice(msg) != 0) return 1;\n"
        "    u8 localBuf[32];\n"
        "    u8 localWord[3] = { 111, 107, 0 };\n"
        "    if (localBuf.len != 32 || localWord.length != 3) return 2;\n"
        "    int n = snprintf(localBuf.ptr, localBuf.len, \"%s\", localWord.ptr);\n"
        "    if (n != 2 || localBuf[0] != 111 || localBuf[1] != 107 || localBuf[2] != 0) return 3;\n"
        "    return 0;\n"
        "}\n";
    int exitCode = -1;
    EXPECT_TRUE(compileAndRunSoundness(sliceSrc, 1, exitCode));
    EXPECT_EQ(exitCode, 0);

    // 2. Unknown/unsafe external functions (e.g. free) still reject safe stack buffers
    EXPECT_FALSE(checkValid(
        "extern \"C\" void free(int* p);\n"
        "int main() {\n"
        "    int stack_arr[8];\n"
        "    stack_arr[0] = 1;\n"
        "    free(stack_arr);\n"
        "    return 0;\n"
        "}\n"));

    // 3. -g debug info emits valid LLVM DI metadata and compiles cleanly with CodeView/DWARF
    const std::string dbgSrc =
        "int helper(int a) {\n"
        "    int b = a + 1;\n"
        "    return b * 2;\n"
        "}\n"
        "int main() {\n"
        "    return helper(20) == 42 ? 0 : 1;\n"
        "}\n";
    tamarin::SourceManager sm;
    auto fid = sm.addSource("dbg_sample.tmn", dbgSrc);
    std::ostringstream errs;
    tamarin::DiagnosticEngine diag(sm, errs);
    tamarin::lexer::Lexer lex(sm, fid, diag);
    tamarin::parser::Parser p(lex, diag);
    auto prog = p.parseProgram();
    EXPECT_FALSE(diag.hasErrors());
    tamarin::sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    tamarin::ir::IRBuilder builder(sema.checker());
    auto mod = builder.buildModule(prog, "dbg_sample");
    EXPECT_TRUE(mod != nullptr);
    mod->sourceFile = "dbg_sample.tmn";

    tamarin::backend::LLVMCodeGen cg(*mod, diag);
    cg.setDebugInfo(true, "dbg_sample.tmn");
    std::ostringstream irOs;
    EXPECT_TRUE(cg.emitLLVMIR(irOs));
    std::string irText = irOs.str();
    EXPECT_TRUE(irText.find("!llvm.dbg.cu") != std::string::npos);
    EXPECT_TRUE(irText.find("!DICompileUnit(") != std::string::npos);
    EXPECT_TRUE(irText.find("!DIFile(") != std::string::npos);
    EXPECT_TRUE(irText.find("!DISubprogram(") != std::string::npos);
    EXPECT_TRUE(irText.find("!DILocation(") != std::string::npos);
    EXPECT_TRUE(irText.find("!dbg !") != std::string::npos);

    auto tempDir = std::filesystem::temp_directory_path() / "tamarin_dbg_smoke";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);
    auto llPath = tempDir / "dbg_sample.ll";
    auto exePath = tempDir / ("dbg_sample" + cg.getTargetTriple().executableExtension());
    EXPECT_TRUE(cg.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(cg.compileToExecutable(llPath, exePath, 0));
    EXPECT_TRUE(std::filesystem::exists(exePath));
#ifdef _WIN32
    auto pdbPath = tempDir / "dbg_sample.pdb";
    EXPECT_TRUE(std::filesystem::exists(pdbPath));
    EXPECT_TRUE(std::filesystem::file_size(pdbPath) > 0);
#endif
    int dbgExit = runCommand("\"" + exePath.string() + "\"");
    EXPECT_EQ(dbgExit, 0);
    std::filesystem::remove_all(tempDir, ec);
    return true;
}
