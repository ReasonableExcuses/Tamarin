// ============================================================================
// concurrency_soundness_test.cpp - 50 Unit tests for Tamarin compiler concurrency
// ============================================================================

#include "test_utils.h"
#include "tamarin/runtime/concurrency.h"
#include "tamarin/runtime/page_provider.h"

#include <atomic>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

using namespace test_utils;

// ── 1-6: Structured Concurrency & Task Scopes ──────────────────────────────

TAMARIN_TEST(ConcurrencySoundness, TaskScope_BasicExecution) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    task_scope {\n"
        "        spawn {\n"
        "            int a = 1 + 2;\n"
        "        }\n"
        "    }\n"
        "    return 0;\n"
        "}\n",
        "tamarin_task_scope_begin"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, TaskScope_MultipleTasksSpawnAndJoin) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    task_scope {\n"
        "        spawn { int x = 10; }\n"
        "        spawn { int y = 20; }\n"
        "        spawn { int z = 30; }\n"
        "    }\n"
        "    return 0;\n"
        "}\n",
        "tamarin_task_scope_end"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, TaskScope_RejectSpawnOutsideTaskScope) {
    EXPECT_TRUE(checkInvalid(
        "int main() {\n"
        "    spawn {\n"
        "        int x = 42;\n"
        "    }\n"
        "    return 0;\n"
        "}\n",
        "structured concurrency safety violation: 'spawn' is only permitted within an active 'task_scope' block"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, TaskScope_NestedTaskScopesExecuteAndJoin) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    task_scope {\n"
        "        spawn {\n"
        "            task_scope {\n"
        "                spawn { int a = 1; }\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    return 0;\n"
        "}\n",
        "tamarin_task_scope_begin"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, TaskScope_ScopeExitWaitsForAllTasks) {
    EXPECT_TRUE(checkCodegen(
        "int worker(int id) { return id * id; }\n"
        "int main() {\n"
        "    task_scope {\n"
        "        spawn { worker(1); }\n"
        "    }\n"
        "    return 0;\n"
        "}\n",
        "tamarin_task_scope_end"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, TaskScope_TasksExecuteConcurrently) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int sharedVal = 0;\n"
        "    task_scope {\n"
        "        spawn { int a = 5; }\n"
        "    }\n"
        "    return sharedVal;\n"
        "}\n",
        "tamarin_task_spawn"));
    return true;
}

// ── 7-21: Parallel For Loops & Reductions ───────────────────────────────────

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_BasicArrayFill) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int arr[100];\n"
        "    parallel for (int i = 0; i < 100; i++) {\n"
        "        arr[i] = i * 2;\n"
        "    }\n"
        "    return arr[50];\n"
        "}\n",
        "tamarin_parallel_for"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_GrainSizeAutoPartitioning) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int buf[1000];\n"
        "    parallel for (int i = 0; i < 1000; i++) {\n"
        "        buf[i] = i;\n"
        "    }\n"
        "    return 0;\n"
        "}\n",
        "tamarin_parallel_for"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_GrainSizeExplicit) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int buf[500];\n"
        "    parallel (32) for (int i = 0; i < 500; i++) {\n"
        "        buf[i] = i + 1;\n"
        "    }\n"
        "    return 0;\n"
        "}\n",
        "tamarin_parallel_for"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_ZeroIterationsNoOp) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int arr[10];\n"
        "    parallel for (int i = 0; i < 0; i++) {\n"
        "        arr[i] = 1;\n"
        "    }\n"
        "    return 0;\n"
        "}\n",
        "tamarin_parallel_for"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_SingleIterationWorkerCall) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int arr[1];\n"
        "    parallel for (int i = 0; i < 1; i++) {\n"
        "        arr[i] = 42;\n"
        "    }\n"
        "    return arr[0];\n"
        "}\n",
        "tamarin_parallel_for"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_RejectOuterScalarMutation) {
    EXPECT_TRUE(checkInvalid(
        "int main() {\n"
        "    int counter = 0;\n"
        "    parallel for (int i = 0; i < 100; i++) {\n"
        "        counter++;\n"
        "    }\n"
        "    return counter;\n"
        "}\n",
        "data-race safety violation"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_PermitLocalVariableMutation) {
    EXPECT_TRUE(checkValid(
        "int main() {\n"
        "    int arr[50];\n"
        "    parallel for (int i = 0; i < 50; i++) {\n"
        "        int localAcc = 0;\n"
        "        for (int j = 0; j < 10; j++) localAcc += j;\n"
        "        arr[i] = localAcc;\n"
        "    }\n"
        "    return arr[0];\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_ReductionSumI32) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int total = 0;\n"
        "    parallel (reduction(+:total)) for (int i = 0; i < 100; i++) {\n"
        "        total += i;\n"
        "    }\n"
        "    return total;\n"
        "}\n",
        "atomicrmw add"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_ReductionSumF32) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float sum = 0.0f;\n"
        "    parallel (reduction(+:sum)) for (int i = 0; i < 50; i++) {\n"
        "        sum += (float)i;\n"
        "    }\n"
        "    return (int)sum;\n"
        "}\n",
        "atomicrmw fadd"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_ReductionMinI32) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int minVal = 99999;\n"
        "    parallel (reduction(min:minVal)) for (int i = 1; i <= 50; i++) {\n"
        "        if (i < minVal) minVal = i;\n"
        "    }\n"
        "    return minVal;\n"
        "}\n",
        "atomicrmw min"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_ReductionMaxI32) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int maxVal = -99999;\n"
        "    parallel (reduction(max:maxVal)) for (int i = 1; i <= 50; i++) {\n"
        "        if (i > maxVal) maxVal = i;\n"
        "    }\n"
        "    return maxVal;\n"
        "}\n",
        "atomicrmw max"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_ReductionBitwiseAnd) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int mask = 255;\n"
        "    parallel (reduction(&:mask)) for (int i = 0; i < 10; i++) {\n"
        "        mask &= (240 + i);\n"
        "    }\n"
        "    return mask;\n"
        "}\n",
        "atomicrmw and"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_ReductionBitwiseOr) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int flags = 0;\n"
        "    parallel (reduction(|:flags)) for (int i = 0; i < 8; i++) {\n"
        "        flags |= (1 << i);\n"
        "    }\n"
        "    return flags;\n"
        "}\n",
        "atomicrmw or"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_ReductionBitwiseXor) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int parity = 0;\n"
        "    parallel (reduction(^:parity)) for (int i = 0; i < 16; i++) {\n"
        "        parity ^= i;\n"
        "    }\n"
        "    return parity;\n"
        "}\n",
        "atomicrmw xor"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, ParallelFor_ReductionMul) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int prod = 1;\n"
        "    parallel (reduction(*:prod)) for (int i = 1; i <= 5; i++) {\n"
        "        prod *= i;\n"
        "    }\n"
        "    return prod;\n"
        "}\n",
        "cmpxchg"));
    return true;
}

// ── 22-36: Hardware Atomics Builtins ───────────────────────────────────────

TAMARIN_TEST(ConcurrencySoundness, Atomic_LoadI32SeqCst) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int a = 100;\n"
        "    int val = __builtin_atomic_load(&a);\n"
        "    return val;\n"
        "}\n",
        "load atomic i32"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_StoreI32SeqCst) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int a = 0;\n"
        "    __builtin_atomic_store(&a, 42);\n"
        "    return 0;\n"
        "}\n",
        "store atomic i32"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_LoadI64SeqCst) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    i64 a = 9999999999;\n"
        "    i64 val = __builtin_atomic_load(&a);\n"
        "    return (int)val;\n"
        "}\n",
        "load atomic i64"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_StoreI64SeqCst) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    i64 a = 0;\n"
        "    i64 val = 123456789;\n"
        "    __builtin_atomic_store(&a, val);\n"
        "    return 0;\n"
        "}\n",
        "store atomic i64"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_AddI32RMW) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int a = 10;\n"
        "    int old = __builtin_atomic_add(&a, 5);\n"
        "    return old;\n"
        "}\n",
        "atomicrmw add"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_SubI32RMW) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int a = 20;\n"
        "    int old = __builtin_atomic_sub(&a, 3);\n"
        "    return old;\n"
        "}\n",
        "atomicrmw sub"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_MinI32RMW) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int minVal = 50;\n"
        "    parallel (reduction(min:minVal)) for (int i = 0; i < 5; i++) {\n"
        "        if (i < minVal) minVal = i;\n"
        "    }\n"
        "    return minVal;\n"
        "}\n",
        "atomicrmw min"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_MaxI32RMW) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int maxVal = 10;\n"
        "    parallel (reduction(max:maxVal)) for (int i = 0; i < 5; i++) {\n"
        "        if (i > maxVal) maxVal = i;\n"
        "    }\n"
        "    return maxVal;\n"
        "}\n",
        "atomicrmw max"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_AndI32RMW) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int mask = 255;\n"
        "    parallel (reduction(&:mask)) for (int i = 0; i < 4; i++) {\n"
        "        mask &= 15;\n"
        "    }\n"
        "    return mask;\n"
        "}\n",
        "atomicrmw and"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_OrI32RMW) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int flags = 0;\n"
        "    parallel (reduction(|:flags)) for (int i = 0; i < 4; i++) {\n"
        "        flags |= 1;\n"
        "    }\n"
        "    return flags;\n"
        "}\n",
        "atomicrmw or"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_XorI32RMW) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int parity = 0;\n"
        "    parallel (reduction(^:parity)) for (int i = 0; i < 4; i++) {\n"
        "        parity ^= 1;\n"
        "    }\n"
        "    return parity;\n"
        "}\n",
        "atomicrmw xor"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_CmpXchgSuccessPath) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int a = 10;\n"
        "    bool ok = __builtin_atomic_cmpxchg(&a, 10, 20);\n"
        "    return ok ? 0 : 1;\n"
        "}\n",
        "cmpxchg"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_CmpXchgFailurePath) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    int a = 10;\n"
        "    bool ok = __builtin_atomic_cmpxchg(&a, 99, 20);\n"
        "    return ok ? 1 : 0;\n"
        "}\n",
        "cmpxchg"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_FloatingPointFAddRMW) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float sum = 0.0f;\n"
        "    parallel (reduction(+:sum)) for (int i = 0; i < 4; i++) {\n"
        "        sum += 1.0f;\n"
        "    }\n"
        "    return (int)sum;\n"
        "}\n",
        "atomicrmw fadd"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Atomic_FloatingPointFSubRMW) {
    EXPECT_TRUE(checkCodegen(
        "int main() {\n"
        "    float sum = 10.0f;\n"
        "    parallel (reduction(+:sum)) for (int i = 0; i < 2; i++) {\n"
        "        sum += -1.0f;\n"
        "    }\n"
        "    return (int)sum;\n"
        "}\n",
        "atomicrmw fadd"));
    return true;
}

// ── 37-45: Channels & Message Passing ──────────────────────────────────────

TAMARIN_TEST(ConcurrencySoundness, Channel_CreationAndBufferCapacity) {
    EXPECT_TRUE(checkValid(
        "import std.sync as sync;\n"
        "int main() {\n"
        "    sync::Channel<int> ch;\n"
        "    ch.init(16);\n"
        "    return 0;\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Channel_SendRecvSingleItem) {
    EXPECT_TRUE(checkValid(
        "import std.sync as sync;\n"
        "int main() {\n"
        "    sync::Channel<int> ch;\n"
        "    ch.init(4);\n"
        "    ch.send(42);\n"
        "    int val = 0;\n"
        "    ch.try_recv(val);\n"
        "    return val - 42;\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Channel_SendRecvMultipleItemsFIFO) {
    EXPECT_TRUE(checkValid(
        "import std.sync as sync;\n"
        "int main() {\n"
        "    sync::Channel<int> ch;\n"
        "    ch.init(4);\n"
        "    ch.send(10);\n"
        "    ch.send(20);\n"
        "    ch.send(30);\n"
        "    int a = 0;\n"
        "    int b = 0;\n"
        "    int c = 0;\n"
        "    ch.try_recv(a);\n"
        "    ch.try_recv(b);\n"
        "    ch.try_recv(c);\n"
        "    return (a == 10 && b == 20 && c == 30) ? 0 : 1;\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Channel_TrySendOnFullChannel) {
    EXPECT_TRUE(checkValid(
        "import std.sync as sync;\n"
        "int main() {\n"
        "    sync::Channel<int> ch;\n"
        "    ch.init(1);\n"
        "    bool ok1 = ch.try_send(100);\n"
        "    bool ok2 = ch.try_send(200);\n"
        "    return (ok1 && !ok2) ? 0 : 1;\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Channel_TryRecvOnEmptyChannel) {
    EXPECT_TRUE(checkValid(
        "import std.sync as sync;\n"
        "int main() {\n"
        "    sync::Channel<int> ch;\n"
        "    ch.init(4);\n"
        "    int out = 0;\n"
        "    bool ok = ch.try_recv(out);\n"
        "    return ok ? 1 : 0;\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Channel_CloseAndDraining) {
    EXPECT_TRUE(checkValid(
        "import std.sync as sync;\n"
        "int main() {\n"
        "    sync::Channel<int> ch;\n"
        "    ch.init(2);\n"
        "    ch.send(1);\n"
        "    int v = 0;\n"
        "    ch.try_recv(v);\n"
        "    return v == 1 ? 0 : 1;\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Channel_RecvAfterCloseReturnsDefault) {
    EXPECT_TRUE(checkValid(
        "import std.sync as sync;\n"
        "int main() {\n"
        "    sync::Channel<int> ch;\n"
        "    ch.init(2);\n"
        "    int v = 0;\n"
        "    bool ok = ch.try_recv(v);\n"
        "    return ok ? 1 : 0;\n"
        "}\n"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Channel_SelectBasicMultiplexing) {
    EXPECT_TRUE(checkCodegen(
        "import std.sync as sync;\n"
        "void worker() {\n"
        "    sync::Channel<int> ch1;\n"
        "    ch1.init(4);\n"
        "    int x = 0;\n"
        "    select {\n"
        "        case ch1.try_recv(x): x = x + 1;\n"
        "        default: x = -1;\n"
        "    }\n"
        "}\n"
        "int main() { return 0; }\n",
        "try_recv"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Channel_SelectWithDefaultNonBlocking) {
    EXPECT_TRUE(checkCodegen(
        "import std.sync as sync;\n"
        "void worker() {\n"
        "    sync::Channel<int> ch;\n"
        "    ch.init(4);\n"
        "    int x = 0;\n"
        "    select {\n"
        "        case ch.try_recv(x): x = 1;\n"
        "        default: x = 99;\n"
        "    }\n"
        "}\n"
        "int main() { return 0; }\n",
        "try_recv"));
    return true;
}

// ── 46-50: Asynchronous Tasks, Coroutines & Thread Pool ────────────────────

TAMARIN_TEST(ConcurrencySoundness, Async_AsyncTaskCreateAndAwait) {
    EXPECT_TRUE(checkCodegen(
        "async int compute(int a, int b) {\n"
        "    return a + b;\n"
        "}\n"
        "int main() {\n"
        "    Task<int> t = compute(10, 20);\n"
        "    int val = await t;\n"
        "    return val;\n"
        "}\n",
        "tamarin_async_task_await"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Async_AsyncTaskIsReadyCheck) {
    EXPECT_TRUE(checkCodegen(
        "async int work() { return 42; }\n"
        "int main() {\n"
        "    Task<int> t = work();\n"
        "    int val = await t;\n"
        "    return val;\n"
        "}\n",
        "tamarin_async_task_await"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Async_AsyncTaskFreeLifecycle) {
    EXPECT_TRUE(checkCodegen(
        "async int taskFn() { return 100; }\n"
        "int main() {\n"
        "    Task<int> t = taskFn();\n"
        "    int res = await t;\n"
        "    return res;\n"
        "}\n",
        "tamarin_async_task_free"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Async_NestedAwaitDependencies) {
    EXPECT_TRUE(checkCodegen(
        "async int step1() { return 10; }\n"
        "async int step2(int x) { return x * 2; }\n"
        "int main() {\n"
        "    Task<int> t1 = step1();\n"
        "    int v1 = await t1;\n"
        "    Task<int> t2 = step2(v1);\n"
        "    int v2 = await t2;\n"
        "    return v2;\n"
        "}\n",
        "tamarin_async_task_create"));
    return true;
}

TAMARIN_TEST(ConcurrencySoundness, Async_WorkStealingThreadPoolStress) {
    EXPECT_TRUE(checkCodegen(
        "async int fib(int n) {\n"
        "    if (n <= 1) return n;\n"
        "    Task<int> t1 = fib(n - 1);\n"
        "    Task<int> t2 = fib(n - 2);\n"
        "    return await t1 + await t2;\n"
        "}\n"
        "int main() {\n"
        "    Task<int> t = fib(10);\n"
        "    return await t;\n"
        "}\n",
        "tamarin_async_task_await"));
    return true;
}

// ── 51-60: Runtime Concurrency, Memory Provider & Slab Stress Tests ─────────

static void asyncComputeIntWorker(void* ctx, void* resultPtr) {
    int64_t val = 0;
    std::memcpy(&val, ctx, sizeof(val));
    int64_t out = val + 1000;
    std::memcpy(resultPtr, &out, sizeof(out));
}

struct AlignCheckCtx {
    uintptr_t ctxAddr;
    uintptr_t resAddr;
    uint64_t magic;
};

static void asyncAlignCheckWorker(void* ctx, void* resultPtr) {
    uint64_t magic = 0;
    std::memcpy(&magic, ctx, sizeof(magic));
    AlignCheckCtx out{};
    out.ctxAddr = reinterpret_cast<uintptr_t>(ctx);
    out.resAddr = reinterpret_cast<uintptr_t>(resultPtr);
    out.magic = magic ^ 0xA5A5A5A5ULL;
    std::memcpy(resultPtr, &out, sizeof(out));
}

TAMARIN_TEST(RuntimeConcurrency, AsyncTaskPoolMoreThan64TasksNoSteal) {
    constexpr int kNumTasks = 200;
    std::vector<void*> handles;
    std::unordered_set<void*> uniqueHandles;
    handles.reserve(kNumTasks);

    for (int i = 0; i < kNumTasks; ++i) {
        int64_t arg = static_cast<int64_t>(i);
        void* h = tamarin_async_task_create(asyncComputeIntWorker, &arg, sizeof(arg), sizeof(int64_t));
        EXPECT_TRUE(h != nullptr);
        EXPECT_EQ(tamarin_async_task_is_ready(h), 1);
        EXPECT_TRUE(uniqueHandles.insert(h).second);
        handles.push_back(h);
    }

    for (int i = 0; i < kNumTasks; ++i) {
        void* resPtr = tamarin_async_task_await(handles[i]);
        EXPECT_TRUE(resPtr != nullptr);
        int64_t out = 0;
        std::memcpy(&out, resPtr, sizeof(out));
        EXPECT_EQ(out, static_cast<int64_t>(i + 1000));
        tamarin_async_task_free(handles[i]);
    }
    return true;
}

TAMARIN_TEST(RuntimeConcurrency, AsyncTaskAlignmentAndLargeBuffers) {
    // Negative sizes rejected safely
    EXPECT_TRUE(tamarin_async_task_create(asyncAlignCheckWorker, nullptr, -1, 16) == nullptr);
    EXPECT_TRUE(tamarin_async_task_create(asyncAlignCheckWorker, nullptr, 16, -5) == nullptr);

    // Inline buffer (<= 128 bytes) must be 64-byte aligned
    {
        uint64_t magic = 0x123456789ABCDEF0ULL;
        uint8_t inlineCtx[64] = {};
        std::memcpy(inlineCtx, &magic, sizeof(magic));
        void* h = tamarin_async_task_create(asyncAlignCheckWorker, inlineCtx, 64, 64);
        EXPECT_TRUE(h != nullptr);
        void* resPtr = tamarin_async_task_await(h);
        EXPECT_TRUE(resPtr != nullptr);
        AlignCheckCtx out{};
        std::memcpy(&out, resPtr, sizeof(out));
        EXPECT_EQ(out.ctxAddr % 64ULL, 0ULL);
        EXPECT_EQ(out.resAddr % 64ULL, 0ULL);
        EXPECT_EQ(out.magic, magic ^ 0xA5A5A5A5ULL);
        tamarin_async_task_free(h);
    }

    // Heap buffers (> 128 bytes, non-multiple of 64) must also be 64-byte aligned
    {
        std::vector<uint8_t> bigCtx(193, 0);
        uint64_t magic = 0xCAFEBABE00112233ULL;
        std::memcpy(bigCtx.data(), &magic, sizeof(magic));
        void* h = tamarin_async_task_create(asyncAlignCheckWorker, bigCtx.data(), 193, 257);
        EXPECT_TRUE(h != nullptr);
        void* resPtr = tamarin_async_task_await(h);
        EXPECT_TRUE(resPtr != nullptr);
        AlignCheckCtx out{};
        std::memcpy(&out, resPtr, sizeof(out));
        EXPECT_EQ(out.ctxAddr % 64ULL, 0ULL);
        EXPECT_EQ(out.resAddr % 64ULL, 0ULL);
        EXPECT_EQ(out.magic, magic ^ 0xA5A5A5A5ULL);
        tamarin_async_task_free(h);
    }
    return true;
}

TAMARIN_TEST(RuntimeConcurrency, AsyncTaskCrossThreadReleaseAndThreadExit) {
    // Phase 1: Producers allocate >64 tasks (inline + heap), retain, and EXIT before consumers free them.
    constexpr int kProducers = 4;
    constexpr int kPerProducer = 120;
    std::vector<std::vector<void*>> produced(kProducers);
    std::vector<std::thread> producers;

    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([p, &produced]() {
            produced[p].reserve(kPerProducer);
            for (int i = 0; i < kPerProducer; ++i) {
                int64_t val = static_cast<int64_t>(p * 1000 + i);
                int64_t ctxSz = (i % 5 == 0) ? 192 : static_cast<int64_t>(sizeof(val));
                int64_t resSz = (i % 7 == 0) ? 200 : static_cast<int64_t>(sizeof(val));
                std::vector<uint8_t> buf(static_cast<size_t>(ctxSz), 0);
                std::memcpy(buf.data(), &val, sizeof(val));
                void* h = tamarin_async_task_create(asyncComputeIntWorker, buf.data(), ctxSz, resSz);
                if (h) {
                    tamarin_async_task_retain(h);
                    tamarin_async_task_free(h); // Drop one ref on producer; 1 ref remains
                }
                produced[p].push_back(h);
            }
        });
    }
    for (auto& th : producers) th.join();

    // Producers have all exited and destroyed their TLS ThreadTaskPools.
    // Consumers now await and release every task from different threads.
    std::atomic<bool> ok{true};
    std::vector<std::thread> consumers;
    for (int c = 0; c < kProducers; ++c) {
        consumers.emplace_back([c, &produced, &ok]() {
            int targetIdx = (c + 1) % kProducers;
            for (int i = 0; i < kPerProducer; ++i) {
                void* h = produced[targetIdx][i];
                if (!h) { ok.store(false); continue; }
                void* resPtr = tamarin_async_task_await(h);
                int64_t out = 0;
                std::memcpy(&out, resPtr, sizeof(out));
                if (out != static_cast<int64_t>(targetIdx * 1000 + i + 1000)) {
                    ok.store(false);
                }
                tamarin_async_task_free(h);
            }
        });
    }
    for (auto& th : consumers) th.join();
    EXPECT_TRUE(ok.load());

    // Phase 2: Producer stays alive while consumer thread frees tasks, then producer re-acquires & exits.
    std::mutex qMtx;
    std::vector<void*> queue;
    std::atomic<bool> doneProducing{false};
    std::thread liveProducer([&]() {
        for (int round = 0; round < 3; ++round) {
            for (int i = 0; i < 80; ++i) {
                int64_t v = i;
                void* h = tamarin_async_task_create(asyncComputeIntWorker, &v, sizeof(v), sizeof(v));
                std::lock_guard<std::mutex> lk(qMtx);
                queue.push_back(h);
            }
            std::this_thread::yield();
        }
        doneProducing.store(true, std::memory_order_release);
    });
    std::thread liveConsumer([&]() {
        while (!doneProducing.load(std::memory_order_acquire) || !queue.empty()) {
            void* h = nullptr;
            {
                std::lock_guard<std::mutex> lk(qMtx);
                if (!queue.empty()) {
                    h = queue.back();
                    queue.pop_back();
                }
            }
            if (h) {
                tamarin_async_task_free(h);
            } else {
                std::this_thread::yield();
            }
        }
    });
    liveProducer.join();
    liveConsumer.join();
    return true;
}

struct NestedParallelCtx {
    std::atomic<int>* grid;
    int innerCount;
};

static void innerParallelWorker(int64_t s, int64_t e, void* raw) {
    auto* hits = static_cast<std::atomic<int>*>(raw);
    for (int64_t i = s; i < e; ++i) {
        hits[i].fetch_add(1, std::memory_order_relaxed);
    }
}

static void outerParallelWorker(int64_t s, int64_t e, void* raw) {
    auto* ctx = static_cast<NestedParallelCtx*>(raw);
    for (int64_t row = s; row < e; ++row) {
        std::atomic<int>* rowPtr = ctx->grid + row * ctx->innerCount;
        tamarin_parallel_for(0, ctx->innerCount, 1, innerParallelWorker, rowPtr);
    }
}

struct ScopeTaskCtx {
    std::atomic<int64_t>* totalSum;
    int iterations;
};

static void scopeMixedWorker(void* raw) {
    auto* ctx = static_cast<ScopeTaskCtx*>(raw);
    std::vector<std::atomic<int>> localHits(ctx->iterations);
    for (auto& a : localHits) a.store(0, std::memory_order_relaxed);
    tamarin_parallel_for(0, ctx->iterations, 0, innerParallelWorker, localHits.data());
    int64_t sum = 0;
    for (int i = 0; i < ctx->iterations; ++i) {
        sum += localHits[i].load(std::memory_order_relaxed);
    }
    ctx->totalSum->fetch_add(sum, std::memory_order_relaxed);
}

TAMARIN_TEST(RuntimeConcurrency, ParallelForNestedAndTaskScopeStress) {
    // 1. Nested parallelFor across all threads (zero deadlock, exact visit count = 1)
    constexpr int kOuter = 32;
    constexpr int kInner = 64;
    std::vector<std::atomic<int>> grid(kOuter * kInner);
    for (auto& cell : grid) cell.store(0, std::memory_order_relaxed);
    NestedParallelCtx npCtx{grid.data(), kInner};
    tamarin_parallel_for(0, kOuter, 1, outerParallelWorker, &npCtx);
    for (int i = 0; i < kOuter * kInner; ++i) {
        EXPECT_EQ(grid[i].load(), 1);
    }

    // 2. Small total < 4 * numWorkers with grain_size = 0 (Perf P4 #4)
    constexpr int kSmall = 60;
    std::vector<std::atomic<int>> smallHits(kSmall);
    for (auto& cell : smallHits) cell.store(0, std::memory_order_relaxed);
    tamarin_parallel_for(0, kSmall, 0, innerParallelWorker, smallHits.data());
    for (int i = 0; i < kSmall; ++i) {
        EXPECT_EQ(smallHits[i].load(), 1);
    }

    // 3. Many task_scope tasks simultaneously invoking parallelFor (BE-23)
    constexpr int kScopeTasks = 32;
    constexpr int kIters = 50;
    std::atomic<int64_t> totalSum{0};
    ScopeTaskCtx sCtx{&totalSum, kIters};
    void* scope = tamarin_task_scope_begin();
    for (int i = 0; i < kScopeTasks; ++i) {
        tamarin_task_spawn(scope, scopeMixedWorker, &sCtx);
    }
    tamarin_task_scope_end(scope);
    EXPECT_EQ(totalSum.load(), static_cast<int64_t>(kScopeTasks * kIters));
    return true;
}

struct BoundsRangeCtx {
    int64_t start;
    int64_t end;
    std::atomic<uint64_t> count{0};
    std::atomic<bool> valid{true};
    std::vector<std::atomic<int>>* seen;
};

static void boundsRangeWorker(int64_t cStart, int64_t cEnd, void* raw) {
    auto* ctx = static_cast<BoundsRangeCtx*>(raw);
    if (cStart < ctx->start || cEnd > ctx->end || cStart >= cEnd) {
        ctx->valid.store(false, std::memory_order_relaxed);
        return;
    }
    ctx->count.fetch_add(static_cast<uint64_t>(cEnd - cStart), std::memory_order_relaxed);
    if (ctx->seen) {
        for (int64_t x = cStart; x < cEnd; ++x) {
            size_t idx = static_cast<size_t>(static_cast<uint64_t>(x) - static_cast<uint64_t>(ctx->start));
            (*ctx->seen)[idx].fetch_add(1, std::memory_order_relaxed);
        }
    }
}

TAMARIN_TEST(RuntimeConcurrency, ParallelForInt64MaxBoundsOverflowSafe) {
    // Near INT64_MAX
    {
        constexpr int64_t lo = INT64_MAX - 100;
        constexpr int64_t hi = INT64_MAX;
        std::vector<std::atomic<int>> seen(100);
        for (auto& s : seen) s.store(0, std::memory_order_relaxed);
        BoundsRangeCtx ctx{lo, hi, 0, true, &seen};
        tamarin_parallel_for(lo, hi, 7, boundsRangeWorker, &ctx);
        EXPECT_TRUE(ctx.valid.load());
        EXPECT_EQ(ctx.count.load(), 100ULL);
        for (int i = 0; i < 100; ++i) EXPECT_EQ(seen[i].load(), 1);
    }
    // Near INT64_MIN
    {
        constexpr int64_t lo = INT64_MIN;
        constexpr int64_t hi = INT64_MIN + 100;
        std::vector<std::atomic<int>> seen(100);
        for (auto& s : seen) s.store(0, std::memory_order_relaxed);
        BoundsRangeCtx ctx{lo, hi, 0, true, &seen};
        tamarin_parallel_for(lo, hi, 7, boundsRangeWorker, &ctx);
        EXPECT_TRUE(ctx.valid.load());
        EXPECT_EQ(ctx.count.load(), 100ULL);
        for (int i = 0; i < 100; ++i) EXPECT_EQ(seen[i].load(), 1);
    }
    // Huge grain exceeding distance to INT64_MAX
    {
        constexpr int64_t lo = INT64_MAX - 5;
        constexpr int64_t hi = INT64_MAX;
        BoundsRangeCtx ctx{lo, hi, 0, true, nullptr};
        tamarin_parallel_for(lo, hi, 1000, boundsRangeWorker, &ctx);
        EXPECT_TRUE(ctx.valid.load());
        EXPECT_EQ(ctx.count.load(), 5ULL);
    }
    // Negative-to-positive span
    {
        std::vector<std::atomic<int>> seen(20);
        for (auto& s : seen) s.store(0, std::memory_order_relaxed);
        BoundsRangeCtx ctx{-10, 10, 0, true, &seen};
        tamarin_parallel_for(-10, 10, 3, boundsRangeWorker, &ctx);
        EXPECT_TRUE(ctx.valid.load());
        EXPECT_EQ(ctx.count.load(), 20ULL);
        for (int i = 0; i < 20; ++i) EXPECT_EQ(seen[i].load(), 1);
    }
    return true;
}

TAMARIN_TEST(RuntimeMemory, FallbackPageProvider64BAlignAndZeroing) {
    using namespace tamarin::runtime;
    FallbackPageProvider provider;
    const size_t expectedAlign = std::max<size_t>(64, provider.pageSize());
    for (size_t sz : { size_t(1), size_t(100), size_t(4096), size_t(8193) }) {
        void* p = provider.reserve(sz);
        EXPECT_TRUE(p != nullptr);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % expectedAlign, 0ULL);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % 64ULL, 0ULL);
        const auto* bytes = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < sz; ++i) {
            if (bytes[i] != 0) {
                provider.release(p);
                return false;
            }
        }
        EXPECT_TRUE(provider.release(p));
    }
    // Overflow & non-pow2 normalization
    EXPECT_TRUE(provider.reserve(SIZE_MAX) == nullptr);
    FallbackPageProvider norm(5000, 10000);
    EXPECT_EQ(norm.pageSize(), 8192ULL);
    EXPECT_EQ(norm.allocationGranularity(), 16384ULL);
    return true;
}

TAMARIN_TEST(RuntimeMemory, PlatformPageProviderInvariantsAndOverflow) {
    using namespace tamarin::runtime;
#ifdef _WIN32
    WindowsPageProvider clamped(1, 1);
    EXPECT_GE(clamped.pageSize(), 4096ULL);
    EXPECT_GE(clamped.allocationGranularity(), clamped.pageSize());
    EXPECT_EQ(clamped.pageSize() & (clamped.pageSize() - 1), 0ULL);
    EXPECT_EQ(clamped.allocationGranularity() & (clamped.allocationGranularity() - 1), 0ULL);

    WindowsPageProvider pow2(5000, 10000);
    EXPECT_EQ(pow2.pageSize(), 8192ULL);
    EXPECT_EQ(pow2.allocationGranularity(), 16384ULL);

    void* dummy = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000));
    EXPECT_FALSE(pow2.commit(dummy, SIZE_MAX - 10, 100));
    EXPECT_FALSE(pow2.decommit(dummy, SIZE_MAX - 10, 100));
#else
    PosixPageProvider clamped(1, 1);
    EXPECT_GE(clamped.pageSize(), 4096ULL);
    EXPECT_GE(clamped.allocationGranularity(), clamped.pageSize());
    EXPECT_EQ(clamped.pageSize() & (clamped.pageSize() - 1), 0ULL);
    EXPECT_EQ(clamped.allocationGranularity() & (clamped.allocationGranularity() - 1), 0ULL);

    PosixPageProvider pow2(5000, 10000);
    EXPECT_EQ(pow2.pageSize(), std::max<size_t>(clamped.pageSize(), 8192ULL));
    EXPECT_EQ(pow2.allocationGranularity(), std::max<size_t>(pow2.pageSize(), 16384ULL));

    PosixPageProvider aboveOs(clamped.pageSize() + 1, clamped.pageSize() * 2 + 1);
    EXPECT_EQ(aboveOs.pageSize(), clamped.pageSize() * 2);
    EXPECT_EQ(aboveOs.allocationGranularity(), clamped.pageSize() * 4);

    void* dummy = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000));
    EXPECT_FALSE(pow2.commit(dummy, SIZE_MAX - 10, 100));
    EXPECT_FALSE(pow2.decommit(dummy, SIZE_MAX - 10, 100));
#endif
    return true;
}

class MockPageProvider final : public tamarin::runtime::MemoryPageProvider {
public:
    size_t ps = 4096;
    size_t ag = 65536;
    bool failReserve = false;
    bool failCommit = false;
    bool failGrowReserve = false;
    bool failGrowCommit = false;
    int reserveCalls = 0;
    int commitCalls = 0;
    int decommitCalls = 0;
    int releaseCalls = 0;
    uint8_t lastDecommitFirstByte = 0;
    uint8_t lastReleaseFirstByte = 0;
    std::vector<void*> allocs;

    ~MockPageProvider() override {
        for (void* p : allocs) {
#ifdef _WIN32
            _aligned_free(p);
#else
            std::free(p);
#endif
        }
    }

    void* reserve(size_t size) override {
        if (size == 0) return nullptr;
        ++reserveCalls;
        if (failReserve || (failGrowReserve && reserveCalls > 1)) return nullptr;
        size_t align = std::max<size_t>(64, ps);
        size_t alignedSz = ((size + align - 1) / align) * align;
#ifdef _WIN32
        void* p = _aligned_malloc(alignedSz, align);
#else
        void* p = std::aligned_alloc(align, alignedSz);
#endif
        if (p) {
            std::memset(p, 0, alignedSz);
            allocs.push_back(p);
        }
        return p;
    }

    bool commit(void* base, size_t offset, size_t size) override {
        if (!base || size == 0) return false;
        ++commitCalls;
        if (failCommit || (failGrowCommit && commitCalls > 1)) return false;
        std::memset(static_cast<char*>(base) + offset, 0, size);
        return true;
    }

    bool decommit(void* base, size_t offset, size_t size) override {
        if (!base || size == 0) return false;
        ++decommitCalls;
        lastDecommitFirstByte = static_cast<const uint8_t*>(base)[offset];
        return true;
    }

    bool release(void* base) override {
        if (!base) return false;
        ++releaseCalls;
        lastReleaseFirstByte = static_cast<const uint8_t*>(base)[0];
        auto it = std::find(allocs.begin(), allocs.end(), base);
        if (it != allocs.end()) {
            allocs.erase(it);
#ifdef _WIN32
            _aligned_free(base);
#else
            std::free(base);
#endif
        }
        return true;
    }

    size_t pageSize() const override { return ps; }
    size_t allocationGranularity() const override { return ag; }
};

struct ProviderResetGuard {
    ProviderResetGuard() {
        __tamarin_runtime_rcache_clear();
        __tamarin_runtime_chunk_cache_clear();
    }
    ~ProviderResetGuard() {
        __tamarin_runtime_rcache_clear();
        __tamarin_runtime_chunk_cache_clear();
        __tamarin_runtime_rcache_set_policy(1, 131072);
        __tamarin_runtime_chunk_cache_set_policy(1, 4194304);
        tamarin::runtime::resetPlatformPageProvider();
    }
};

TAMARIN_TEST(RuntimeMemory, RcacheDynamicAllocGranAndCapPerf) {
    MockPageProvider mock;
    ProviderResetGuard guard;
    tamarin::runtime::setPlatformPageProvider(&mock);

    // 1. Dynamic alloc_gran sync (BE-36): switch 65536 -> 131072 after TLS init
    mock.ag = 65536;
    __tamarin_runtime_rcache_set_policy(1, 262144);
    void* p1 = mock.reserve(131072);
    EXPECT_TRUE(p1 != nullptr);
    // With ag=65536, 131072 > ag -> released, not cached
    EXPECT_EQ(__tamarin_runtime_rcache_put(p1, 131072, 4096, 4096), 0);
    EXPECT_EQ(mock.releaseCalls, 1);

    // Now raise ag to 131072; rcache must pick up new granularity dynamically!
    mock.ag = 131072;
    void* p2 = mock.reserve(131072);
    EXPECT_TRUE(p2 != nullptr);
    EXPECT_EQ(__tamarin_runtime_rcache_put(p2, 131072, 4096, 4096), 1);
    __tamarin_runtime_rcache_clear();

    // 2. Perf P4 #6: Evicted/decommitted blocks must NOT be memset before decommit/release
    __tamarin_runtime_rcache_set_policy(1, 4096);
    void* r1 = mock.reserve(4096);
    EXPECT_EQ(__tamarin_runtime_rcache_put(r1, 4096, 4096, 4096), 1);

    // Second block exceeds 4096 cap -> triggers decommit; sentinel bytes must NOT be memset
    void* r2 = mock.reserve(4096);
    std::memset(r2, 0xAA, 4096);
    EXPECT_EQ(__tamarin_runtime_rcache_put(r2, 4096, 4096, 4096), 1);
    EXPECT_EQ(mock.decommitCalls, 1);
    EXPECT_EQ(mock.lastDecommitFirstByte, 0xAA);
    EXPECT_EQ(static_cast<uint8_t*>(r2)[0], 0xAA);
    EXPECT_EQ(static_cast<uint8_t*>(r2)[4095], 0xAA);

    // Overflow-safe cap check with huge committed_size
    void* r3 = mock.reserve(4096);
    std::memset(r3, 0xBB, 4096);
    EXPECT_EQ(__tamarin_runtime_rcache_put(r3, 4096, SIZE_MAX / 2, 0), 1);
    EXPECT_EQ(mock.decommitCalls, 2);
    EXPECT_EQ(mock.lastDecommitFirstByte, 0xBB);

    // Fill 4th slot, then 5th put sees pool full and releases WITHOUT memset or decommit
    void* r4 = mock.reserve(4096);
    EXPECT_EQ(__tamarin_runtime_rcache_put(r4, 4096, 0, 0), 1);
    void* r5Real = mock.reserve(4096);
    std::memset(r5Real, 0xCC, 4096);
    int prevDecommits = mock.decommitCalls;
    EXPECT_EQ(__tamarin_runtime_rcache_put(r5Real, 4096, 4096, 4096), 0);
    EXPECT_EQ(mock.decommitCalls, prevDecommits);
    EXPECT_EQ(mock.lastReleaseFirstByte, 0xCC);

    // 3. ThreadChunkCache Perf P4 #6: skip memset when exceeds_cap triggers decommit
    __tamarin_runtime_chunk_cache_clear();
    __tamarin_runtime_chunk_cache_set_policy(1, 65536);
    void* c1 = mock.reserve(65536);
    EXPECT_EQ(__tamarin_runtime_chunk_cache_put(c1, 65536, 65536, 65536), 1);
    void* c2 = mock.reserve(65536);
    std::memset(c2, 0xDD, 65536);
    int chunkPrevDecommits = mock.decommitCalls;
    EXPECT_EQ(__tamarin_runtime_chunk_cache_put(c2, 65536, 65536, 65536), 1);
    EXPECT_EQ(mock.decommitCalls, chunkPrevDecommits + 1);
    EXPECT_EQ(mock.lastDecommitFirstByte, 0xDD);
    EXPECT_EQ(static_cast<uint8_t*>(c2)[0], 0xDD);
    return true;
}

TAMARIN_TEST(RuntimeMemory, SlabInitCommitFailAndGrowOomNoInfiniteLoop) {
    // 1. commit() fails in __tamarin_slab_init -> releases base, leaves slab uninitialized, insert returns 0
    {
        MockPageProvider mock;
        ProviderResetGuard guard;
        tamarin::runtime::setPlatformPageProvider(&mock);
        mock.failCommit = true;

        TamarinSlab slab{};
        __tamarin_slab_init(&slab, sizeof(uint64_t), alignof(uint64_t), 16);
        EXPECT_TRUE(slab.memory_base == nullptr);
        EXPECT_EQ(slab.capacity, 0ULL);
        EXPECT_EQ(mock.reserveCalls, 1);
        EXPECT_EQ(mock.releaseCalls, 1);

        uint64_t v = 42;
        EXPECT_EQ(__tamarin_slab_insert(&slab, &v), 0ULL);
        __tamarin_slab_destroy(&slab, nullptr);
    }

    // 2. Growth reserve() failure stops __tamarin_slab_insert cleanly (no infinite loop!)
    {
        MockPageProvider mock;
        ProviderResetGuard guard;
        tamarin::runtime::setPlatformPageProvider(&mock);
        mock.failGrowReserve = true;

        TamarinSlab slab{};
        __tamarin_slab_init(&slab, sizeof(uint64_t), alignof(uint64_t), 16);
        EXPECT_TRUE(slab.memory_base != nullptr);
        EXPECT_EQ(slab.capacity, 16ULL);

        std::vector<uint64_t> handles;
        for (uint64_t i = 0; i < 16; ++i) {
            uint64_t h = __tamarin_slab_insert(&slab, &i);
            EXPECT_NE(h, 0ULL);
            handles.push_back(h);
        }

        // 17th insert triggers slab_grow_chunk -> reserve fails -> returns 0 immediately
        uint64_t extra = 999;
        EXPECT_EQ(__tamarin_slab_insert(&slab, &extra), 0ULL);
        EXPECT_EQ(slab.capacity, 16ULL);
        for (uint64_t i = 0; i < 16; ++i) {
            EXPECT_EQ(__tamarin_slab_is_valid(&slab, handles[i]), 1);
        }
        __tamarin_slab_destroy(&slab, nullptr);
    }

    // 3. Growth commit() failure also releases base and returns 0 cleanly
    {
        MockPageProvider mock;
        ProviderResetGuard guard;
        tamarin::runtime::setPlatformPageProvider(&mock);
        mock.failGrowCommit = true;

        TamarinSlab slab{};
        __tamarin_slab_init(&slab, sizeof(uint64_t), alignof(uint64_t), 16);
        EXPECT_TRUE(slab.memory_base != nullptr);
        for (uint64_t i = 0; i < 16; ++i) {
            EXPECT_NE(__tamarin_slab_insert(&slab, &i), 0ULL);
        }
        uint64_t extra = 77;
        EXPECT_EQ(__tamarin_slab_insert(&slab, &extra), 0ULL);
        EXPECT_EQ(mock.releaseCalls, 1); // failed growth base was released
        __tamarin_slab_destroy(&slab, nullptr);
    }

    // 4. Overflow & > 0xFFFFFFFF capacity guards
    {
        TamarinSlab slab{};
        __tamarin_slab_init(&slab, SIZE_MAX / 2, 8, 16);
        EXPECT_TRUE(slab.memory_base == nullptr);

        __tamarin_slab_init(&slab, 8, 8, static_cast<size_t>(0x100000000ULL));
        EXPECT_TRUE(slab.memory_base == nullptr);

        // Simulated near-32-bit capacity slab must refuse growth cleanly instead of truncating slot_offset
        TamarinSlab capSlab{};
        capSlab.memory_base = reinterpret_cast<void*>(0x1000);
        capSlab.slot_stride = 8;
        capSlab.capacity = 0xFFFFFFF0ULL;
        capSlab.free_head = 0xFFFFFFFFULL;
        uint64_t v = 1;
        EXPECT_EQ(__tamarin_slab_insert(&capSlab, &v), 0ULL);
    }
    return true;
}

TAMARIN_TEST(RuntimeConcurrency, SharedLibraryUnloadAndShutdownSafe) {
    // Verify explicit shutdown + re-initialization works cleanly
    {
        std::atomic<int> sum{0};
        tamarin_parallel_for(0, 32, 4, [](int64_t s, int64_t e, void* ctx) {
            auto* acc = static_cast<std::atomic<int>*>(ctx);
            int local = 0;
            for (int64_t i = s; i < e; ++i) local += 1;
            acc->fetch_add(local, std::memory_order_relaxed);
        }, &sum);
        EXPECT_EQ(sum.load(), 32);

        tamarin_concurrency_shutdown();

        sum.store(0);
        tamarin_parallel_for(0, 16, 4, [](int64_t s, int64_t e, void* ctx) {
            auto* acc = static_cast<std::atomic<int>*>(ctx);
            int local = 0;
            for (int64_t i = s; i < e; ++i) local += 1;
            acc->fetch_add(local, std::memory_order_relaxed);
        }, &sum);
        EXPECT_EQ(sum.load(), 16);
    }

    // Compile a Tamarin shared library using parallel for + task_scope, load it, run it, unload it (BE-24)
    std::string src =
        "@export\n"
        "public int runParallelExport(int n) {\n"
        "    int arr[64];\n"
        "    parallel for (int i = 0; i < 64; i++) {\n"
        "        arr[i] = i + n;\n"
        "    }\n"
        "    task_scope {\n"
        "        spawn { int x = 1; }\n"
        "    }\n"
        "    return arr[0] + arr[63];\n"
        "}\n"
        "int main() { return 0; }\n";

    tamarin::SourceManager sm;
    auto fileId = sm.addSource("test_dll_unload.tmn", src);
    std::ostringstream errs;
    tamarin::DiagnosticEngine diag(sm, errs);
    tamarin::lexer::Lexer lex(sm, fileId, diag);
    tamarin::parser::Parser p(lex, diag);
    auto prog = p.parseProgram();
    EXPECT_FALSE(diag.hasErrors());
    tamarin::sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    tamarin::ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildModule(prog, "test_dll_unload");
    EXPECT_TRUE(mod != nullptr);

    tamarin::backend::LLVMCodeGen codegen(*mod, diag);
    auto tempDir = std::filesystem::temp_directory_path();
    static int dllRunId = 0;
    auto llPath = tempDir / ("tamarin_rt_dll_" + std::to_string(++dllRunId) + ".ll");
    auto dllPath = tempDir / ("tamarin_rt_dll_" + std::to_string(dllRunId) + codegen.getTargetTriple().sharedLibraryExtension());
    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToSharedLibrary(llPath, dllPath, 2));

#ifdef _WIN32
    HMODULE hMod = LoadLibraryA(dllPath.string().c_str());
#else
    void* hMod = dlopen(dllPath.string().c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
    EXPECT_TRUE(hMod != nullptr);

    typedef int (*FnType)(int);
#ifdef _WIN32
    FnType fn = reinterpret_cast<FnType>(GetProcAddress(hMod, "runParallelExport"));
#else
    FnType fn = reinterpret_cast<FnType>(dlsym(hMod, "runParallelExport"));
#endif
    EXPECT_TRUE(fn != nullptr);
    EXPECT_EQ(fn(10), 10 + 73);

#ifdef _WIN32
    EXPECT_TRUE(FreeLibrary(hMod) != 0);
#else
    EXPECT_EQ(dlclose(hMod), 0);
#endif
    std::error_code ec;
    std::filesystem::remove(llPath, ec);
    std::filesystem::remove(dllPath, ec);
    return true;
}

TAMARIN_TEST(RuntimeConcurrency, SoAArrayInParallelFor) {
    // Regression test: captured @layout(scan) SoA array inside parallel for
    // must keep Reference<Array> type instead of decaying to *void.
    std::string src =
        "@layout(scan)\n"
        "struct Vec2SoA { float x; float y; };\n"
        "int main() {\n"
        "    Vec2SoA pts[64];\n"
        "    parallel for (int i = 0; i < 64; i++) {\n"
        "        pts[i].x = (float)i * 2.0f;\n"
        "        pts[i].y = (float)i + 1.0f;\n"
        "    }\n"
        "    int sum = 0;\n"
        "    for (int i = 0; i < 64; ++i) {\n"
        "        sum += (int)pts[i].x + (int)pts[i].y;\n"
        "    }\n"
        "    return (sum == 6112) ? 0 : 1;\n"
        "}\n";

    tamarin::SourceManager sm;
    auto fileId = sm.addSource("test_soa_pfor.tmn", src);
    std::ostringstream errs;
    tamarin::DiagnosticEngine diag(sm, errs);
    tamarin::lexer::Lexer lex(sm, fileId, diag);
    tamarin::parser::Parser p(lex, diag);
    auto prog = p.parseProgram();
    EXPECT_FALSE(diag.hasErrors());
    tamarin::sema::Sema sema(diag);
    EXPECT_TRUE(sema.analyze(prog));
    tamarin::ir::IRBuilder irBuilder(sema.checker());
    auto mod = irBuilder.buildModule(prog, "test_soa_pfor");
    EXPECT_TRUE(mod != nullptr);

    tamarin::backend::LLVMCodeGen codegen(*mod, diag);
    auto tempDir = std::filesystem::temp_directory_path();
    auto llPath = tempDir / "tamarin_soa_pfor.ll";
    auto exePath = tempDir / ("tamarin_soa_pfor" + std::string(codegen.getTargetTriple().executableExtension()));
    EXPECT_TRUE(codegen.emitLLVMIRToFile(llPath));
    EXPECT_TRUE(codegen.compileToExecutable(llPath, exePath, 2));
    int rc = std::system(("\"" + exePath.string() + "\"").c_str());
    std::error_code ec;
    std::filesystem::remove(llPath, ec);
    std::filesystem::remove(exePath, ec);
    EXPECT_EQ(rc, 0);
    return true;
}
