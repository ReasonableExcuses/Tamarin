// concurrency.cpp - Thread pool, TaskScope, and async task runtime.
#include "tamarin/runtime/concurrency.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

namespace tamarin::runtime {

static inline void* alignedAlloc64(size_t size) {
    if (size == 0 || size > SIZE_MAX - 63) return nullptr;
    size_t alignedSize = (size + 63) & ~static_cast<size_t>(63);
#ifdef _WIN32
    return _aligned_malloc(alignedSize, 64);
#else
    return std::aligned_alloc(64, alignedSize);
#endif
}

static inline void alignedFree64(void* ptr) {
    if (!ptr) return;
#ifdef _WIN32
    _aligned_free(ptr);
#else
    std::free(ptr);
#endif
}

struct TamarinAsyncTask;

struct TaskPoolState {
    std::mutex mtx;
    std::vector<TamarinAsyncTask*> remoteFree;
    std::atomic<bool> ownerAlive{true};
    std::atomic<bool> hasRemoteFree{false};
    // Refcount: 1 for owning ThreadTaskPool + 1 per live TamarinAsyncTask;
    // whichever drops the last ref frees TaskPoolState after TLS teardown.
    std::atomic<size_t> stateRefs{1};
};

struct TamarinAsyncTask {
    tamarin_async_fn fn = nullptr;
    std::atomic<bool> ready{false};
    std::atomic<bool> started{false};
    std::atomic<int32_t> refCount{0};
    std::mutex mtx;
    std::condition_variable cv;
    TaskPoolState* ownerState = nullptr;

    alignas(64) uint8_t inlineCtx[128];
    alignas(64) uint8_t inlineResult[128];
    void* ctxPtr = inlineCtx;
    void* resultPtr = inlineResult;
    int64_t ctxSize = 0;
    int64_t resultSize = 0;
    bool heapCtx = false;
    bool heapResult = false;

    inline void reset() {
        if (heapCtx) {
            alignedFree64(ctxPtr);
            ctxPtr = inlineCtx;
            heapCtx = false;
        }
        if (heapResult) {
            alignedFree64(resultPtr);
            resultPtr = inlineResult;
            heapResult = false;
        }
        ctxSize = 0;
        resultSize = 0;
        fn = nullptr;
        ready.store(false, std::memory_order_relaxed);
        started.store(false, std::memory_order_relaxed);
        refCount.store(0, std::memory_order_relaxed);
    }
};

struct ThreadTaskPool;
static thread_local ThreadTaskPool* t_asyncTaskPoolPtr = nullptr;
static thread_local bool t_asyncPoolDestroyed = false;

struct ThreadTaskPool {
    static constexpr size_t MAX_CACHED = 512;
    TamarinAsyncTask* pool[MAX_CACHED]{};
    size_t count = 0;
    TaskPoolState* state = nullptr;

    ThreadTaskPool() {
        state = new TaskPoolState();
        for (size_t i = 0; i < 64; ++i) {
            auto* t = new TamarinAsyncTask();
            t->ownerState = state;
            state->stateRefs.fetch_add(1, std::memory_order_relaxed);
            pool[count++] = t;
        }
        t_asyncTaskPoolPtr = this;
    }

    ~ThreadTaskPool() {
        t_asyncPoolDestroyed = true;
        t_asyncTaskPoolPtr = nullptr;

        size_t deleted = 0;
        for (size_t i = 0; i < count; ++i) {
            if (pool[i]) {
                pool[i]->reset();
                delete pool[i];
                pool[i] = nullptr;
                ++deleted;
            }
        }
        count = 0;

        if (state) {
            std::vector<TamarinAsyncTask*> toDelete;
            {
                std::lock_guard<std::mutex> lk(state->mtx);
                state->ownerAlive.store(false, std::memory_order_release);
                state->hasRemoteFree.store(false, std::memory_order_release);
                toDelete.swap(state->remoteFree);
            }
            for (auto* t : toDelete) {
                if (t) {
                    t->reset();
                    delete t;
                    ++deleted;
                }
            }
            const size_t drop = 1 + deleted;
            if (state->stateRefs.fetch_sub(drop, std::memory_order_acq_rel) == drop) {
                delete state;
            }
            state = nullptr;
        }
    }

    inline TamarinAsyncTask* acquire() {
        if (!t_asyncPoolDestroyed) {
            if (count > 0) {
                return pool[--count];
            }
            if (state && state->hasRemoteFree.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lk(state->mtx);
                while (!state->remoteFree.empty() && count < MAX_CACHED) {
                    pool[count++] = state->remoteFree.back();
                    state->remoteFree.pop_back();
                }
                if (state->remoteFree.empty()) {
                    state->hasRemoteFree.store(false, std::memory_order_release);
                }
                if (count > 0) {
                    return pool[--count];
                }
            }
        }

        auto* t = new (std::nothrow) TamarinAsyncTask();
        if (!t) return nullptr;
        if (!t_asyncPoolDestroyed && state) {
            t->ownerState = state;
            state->stateRefs.fetch_add(1, std::memory_order_relaxed);
        } else {
            t->ownerState = nullptr;
        }
        return t;
    }
};

static thread_local ThreadTaskPool t_asyncTaskPool;

static inline TamarinAsyncTask* acquireAsyncTask() {
    if (!t_asyncPoolDestroyed) {
        return t_asyncTaskPool.acquire();
    }
    return new (std::nothrow) TamarinAsyncTask();
}

static inline void releaseAsyncTask(TamarinAsyncTask* t) {
    if (!t) return;
    t->reset();

    if (!t_asyncPoolDestroyed && t_asyncTaskPoolPtr && t->ownerState == t_asyncTaskPoolPtr->state) {
        if (t_asyncTaskPoolPtr->count < ThreadTaskPool::MAX_CACHED) {
            t_asyncTaskPoolPtr->pool[t_asyncTaskPoolPtr->count++] = t;
            return;
        }
        TaskPoolState* st = t->ownerState;
        delete t;
        if (st && st->stateRefs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete st;
        }
        return;
    }

    TaskPoolState* st = t->ownerState;
    if (st) {
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            if (st->ownerAlive.load(std::memory_order_acquire) &&
                st->remoteFree.size() < ThreadTaskPool::MAX_CACHED) {
                st->remoteFree.push_back(t);
                st->hasRemoteFree.store(true, std::memory_order_release);
                return;
            }
        }
        delete t;
        if (st->stateRefs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete st;
        }
    } else {
        delete t;
    }
}

struct TaskItem {
    tamarin_task_fn fn = nullptr;
    void* ctx = nullptr;
    struct TaskScope* scope = nullptr;
};

struct ParallelJob {
    int64_t start = 0;
    int64_t end = 0;
    uint64_t total = 0;
    uint64_t grain = 1;
    tamarin_parallel_worker_fn worker = nullptr;
    void* ctx = nullptr;
    alignas(64) std::atomic<uint64_t> nextOffset{0};
    alignas(64) std::atomic<int64_t> activeWorkers{0};
    // 3-state completion latch avoids missed wakeups and stack-allocated ParallelJob UAF:
    //   0 = running, 1 = caller parked/waiting on cv, 2 = last worker finished.
    alignas(64) std::atomic<int> completionState{0};
    alignas(64) std::mutex mtx;
    std::condition_variable cv;
    bool completed = false;
};

static inline void cpuRelax() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
    __asm__ __volatile__("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

struct TaskScope {
    std::atomic<int32_t> pendingTasks{0};
    std::atomic<bool> anySpawned{false};
    std::mutex mtx;
    std::condition_variable cv;
    bool completed = false;
};

class ThreadPool {
public:
    ThreadPool() {
        unsigned int hw = std::thread::hardware_concurrency();
        numWorkers_ = (hw > 0) ? static_cast<size_t>(hw) : 4;
    }

    ~ThreadPool() {
        shutdown(isRunningInWindowsDll());
    }

    static ThreadPool& instance() {
        static ThreadPool pool;
        return pool;
    }

    size_t maxWorkers() const noexcept {
        return numWorkers_;
    }

    size_t numWorkers() const noexcept {
        size_t limit = activeThreadLimit_.load(std::memory_order_relaxed);
        return (limit == 0 || limit > numWorkers_) ? numWorkers_ : limit;
    }

    void setActiveThreads(int32_t n) noexcept {
        if (n <= 0) {
            activeThreadLimit_.store(0, std::memory_order_relaxed);
            return;
        }
        size_t clamped = static_cast<size_t>(n);
        if (clamped < 1) clamped = 1;
        if (clamped > numWorkers_) clamped = numWorkers_;
        activeThreadLimit_.store(clamped, std::memory_order_relaxed);
    }

    void shutdown(bool avoidJoinOnWindowsDll = false) {
        std::vector<std::thread> toJoin;
        std::deque<TamarinAsyncTask*> remainingAsync;
        {
            std::unique_lock<std::mutex> lock(queueMutex_, std::defer_lock);
            if (avoidJoinOnWindowsDll) {
                // Under DLL_PROCESS_DETACH the loader lock is held; if a worker
                // holds queueMutex_ while waiting on the loader lock, blocking here deadlocks.
                if (!lock.try_lock()) {
                    stop_.store(true, std::memory_order_release);
                    cvTask_.notify_all();
                    for (auto& t : workers_) {
                        if (t.joinable()) {
                            t.detach();
                        }
                    }
                    workers_.clear();
                    return;
                }
            } else {
                lock.lock();
            }

            if (workers_.empty() && asyncQueue_.empty() && tasksQueue_.empty() && parallelQueue_.empty()) {
                stop_.store(true, std::memory_order_release);
                return;
            }

            stop_.store(true, std::memory_order_release);
            toJoin.swap(workers_);
            remainingAsync.swap(asyncQueue_);
            tasksQueue_.clear();
            parallelQueue_.clear();
            pendingCount_.store(0, std::memory_order_release);
        }

        cvTask_.notify_all();

#ifdef _WIN32
        if (avoidJoinOnWindowsDll) {
            bool anyStillActive = false;
            for (auto& t : toJoin) {
                if (!t.joinable()) continue;
                DWORD exitCode = 0;
                if (GetExitCodeThread(t.native_handle(), &exitCode) && exitCode != STILL_ACTIVE) {
                    t.join();
                } else {
                    anyStillActive = true;
                }
            }
            if (anyStillActive) {
                // Give live workers a short window to leave DLL workerLoop code
                // before DllMain(DLL_PROCESS_DETACH) finishes unloading the DLL.
                for (int i = 0; i < 50 && activeWorkerLoops_.load(std::memory_order_acquire) > 0; ++i) {
                    Sleep(1);
                }
                if (activeWorkerLoops_.load(std::memory_order_acquire) == 0) {
                    Sleep(1);
                }
                for (auto& t : toJoin) {
                    if (!t.joinable()) continue;
                    DWORD exitCode = 0;
                    if (GetExitCodeThread(t.native_handle(), &exitCode) && exitCode != STILL_ACTIVE) {
                        t.join();
                    } else {
                        // Never join a live thread under the Windows OS loader lock.
                        t.detach();
                    }
                }
            }
        } else
#endif
        {
            for (auto& t : toJoin) {
                if (t.joinable()) {
                    t.join();
                }
            }
        }

        for (auto* aTask : remainingAsync) {
            if (aTask) {
                if (aTask->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    releaseAsyncTask(aTask);
                }
            }
        }
    }

    void parallelFor(int64_t start, int64_t end, int64_t grainSize,
                     tamarin_parallel_worker_fn worker, void* ctx) {
        if (!worker || start >= end) return;
        const uint64_t total = static_cast<uint64_t>(end) - static_cast<uint64_t>(start);

        const size_t effWorkers = std::max<size_t>(1, numWorkers());
        uint64_t effGrain = 1;
        if (grainSize <= 0) {
            const uint64_t nw = static_cast<uint64_t>(effWorkers);
            if (total >= nw * 4) {
                effGrain = total / (nw * 4);
            } else {
                effGrain = std::max<uint64_t>(1, total / nw);
            }
        } else {
            effGrain = static_cast<uint64_t>(grainSize);
        }

        // Run inline when the range fits one grain or the thread limit is 1.
        if (total <= effGrain || effWorkers <= 1) {
            worker(start, end, ctx);
            return;
        }

        ParallelJob job;
        job.start = start;
        job.end = end;
        job.total = total;
        job.grain = effGrain;
        job.worker = worker;
        job.ctx = ctx;
        job.nextOffset.store(0, std::memory_order_relaxed);

        const uint64_t numChunks = (total / effGrain) + ((total % effGrain) != 0 ? 1ULL : 0ULL);
        const size_t tasksToSpawn = static_cast<size_t>(
            std::min<uint64_t>(numChunks, static_cast<uint64_t>(effWorkers)));
        job.activeWorkers.store(static_cast<int64_t>(tasksToSpawn), std::memory_order_release);

        if (tasksToSpawn > 1) {
            const size_t queuedWorkers = tasksToSpawn - 1;
            {
                std::unique_lock<std::mutex> lock(queueMutex_);
                ensureWorkersLocked();
                for (size_t i = 0; i < queuedWorkers; ++i) {
                    parallelQueue_.push_back(&job);
                }
                pendingCount_.fetch_add(queuedWorkers, std::memory_order_release);
            }
            if (queuedWorkers >= numWorkers_) {
                cvTask_.notify_all();
            } else {
                for (size_t i = 0; i < queuedWorkers; ++i) {
                    cvTask_.notify_one();
                }
            }
        }

        // Calling thread participates directly
        runParallelJob(&job);

        // Drain pending work to prevent nested parallelFor/TaskScope deadlocks.
        // Guard with pendingCount_ so empty-queue spins do not contend on queueMutex_.
        for (int spin = 0; spin < 4096; ++spin) {
            if (job.completionState.load(std::memory_order_acquire) == 2) {
                return;
            }
            if (pendingCount_.load(std::memory_order_acquire) > 0 && executeOnePendingTask()) {
                spin = 0;
                continue;
            }
            cpuRelax();
        }
        int expected = 0;
        if (job.completionState.compare_exchange_strong(
                expected, 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lk(job.mtx);
            job.cv.wait(lk, [&]() { return job.completed; });
        }
    }

    void spawn(TaskScope* scope, tamarin_task_fn fn, void* ctx) {
        if (scope) {
            std::lock_guard<std::mutex> lk(scope->mtx);
            scope->pendingTasks.fetch_add(1, std::memory_order_release);
            scope->completed = false;
            scope->anySpawned.store(true, std::memory_order_release);
        }
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            ensureWorkersLocked();
            tasksQueue_.push_back(TaskItem{fn, ctx, scope});
            pendingCount_.fetch_add(1, std::memory_order_release);
        }
        cvTask_.notify_one();
    }

    void spawnAsync(TamarinAsyncTask* task) {
        if (!task) return;
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            ensureWorkersLocked();
            asyncQueue_.push_back(task);
            pendingCount_.fetch_add(1, std::memory_order_release);
        }
        cvTask_.notify_one();
    }

    bool executeOnePendingTask() {
        ParallelJob* pJob = nullptr;
        TaskItem tItem;
        TamarinAsyncTask* aTask = nullptr;
        bool hasPJob = false;
        bool hasTItem = false;
        bool hasATask = false;

        if (pendingCount_.load(std::memory_order_acquire) == 0) {
            return false;
        }
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            if (!parallelQueue_.empty()) {
                pJob = parallelQueue_.front();
                parallelQueue_.pop_front();
                pendingCount_.fetch_sub(1, std::memory_order_release);
                hasPJob = true;
            } else if (!tasksQueue_.empty()) {
                tItem = tasksQueue_.front();
                tasksQueue_.pop_front();
                pendingCount_.fetch_sub(1, std::memory_order_release);
                hasTItem = true;
            } else if (!asyncQueue_.empty()) {
                aTask = asyncQueue_.front();
                asyncQueue_.pop_front();
                pendingCount_.fetch_sub(1, std::memory_order_release);
                hasATask = true;
            }
        }

        if (hasPJob && pJob) {
            runParallelJob(pJob);
            return true;
        }
        if (hasTItem) {
            runTaskItem(tItem);
            return true;
        }
        if (hasATask) {
            runAsyncTaskItem(aTask);
            return true;
        }

        return false;
    }

    void waitScope(TaskScope* scope) {
        if (!scope) return;
        if (!scope->anySpawned.load(std::memory_order_acquire)) return;

        // Wait for all remaining tasks in this scope to finish, helping drain queues meanwhile.
        while (true) {
            {
                std::unique_lock<std::mutex> lk(scope->mtx);
                if (scope->completed) {
                    scope->anySpawned.store(false, std::memory_order_relaxed);
                    scope->completed = false;
                    return;
                }
            }
            if (executeOnePendingTask()) {
                continue;
            }
            std::unique_lock<std::mutex> lk(scope->mtx);
            if (!scope->completed) {
                scope->cv.wait(lk, [&]() { return scope->completed; });
            }
            if (scope->completed) {
                scope->anySpawned.store(false, std::memory_order_relaxed);
                scope->completed = false;
                return;
            }
        }
    }

private:
    static bool isRunningInWindowsDll() {
#ifdef _WIN32
        HMODULE selfMod = nullptr;
        if (GetModuleHandleExA(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCSTR>(&ThreadPool::isRunningInWindowsDll),
                &selfMod)) {
            HMODULE exeMod = GetModuleHandleA(nullptr);
            return selfMod != nullptr && selfMod != exeMod;
        }
#endif
        return false;
    }

    static void runParallelJob(ParallelJob* j) {
        uint64_t off = j->nextOffset.load(std::memory_order_relaxed);
        while (off < j->total) {
            uint64_t rem = j->total - off;
            uint64_t chunkLen = std::min(j->grain, rem);
            uint64_t next = off + chunkLen;
            if (j->nextOffset.compare_exchange_weak(off, next,
                    std::memory_order_relaxed, std::memory_order_relaxed)) {
                int64_t cStart = static_cast<int64_t>(static_cast<uint64_t>(j->start) + off);
                int64_t cEnd = static_cast<int64_t>(static_cast<uint64_t>(cStart) + chunkLen);
                j->worker(cStart, cEnd, j->ctx);
                off = j->nextOffset.load(std::memory_order_relaxed);
            }
        }
        if (j->activeWorkers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (j->completionState.exchange(2, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lk(j->mtx);
                j->completed = true;
                j->cv.notify_all();
            }
        }
    }

    static void runTaskItem(const TaskItem& item) {
        if (item.fn) {
            item.fn(item.ctx);
        }
        if (item.scope) {
            if (item.scope->pendingTasks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lk(item.scope->mtx);
                if (item.scope->pendingTasks.load(std::memory_order_acquire) == 0) {
                    item.scope->completed = true;
                    item.scope->cv.notify_all();
                }
            }
        }
    }

    static void runAsyncTaskItem(TamarinAsyncTask* aTask) {
        if (!aTask) return;
        // Single-start guard ensures only one thread runs fn even if awaited concurrently.
        bool expected = false;
        if (aTask->started.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            if (aTask->fn) {
                aTask->fn(aTask->ctxPtr, aTask->resultPtr);
            }
            {
                std::lock_guard<std::mutex> lk(aTask->mtx);
                aTask->ready.store(true, std::memory_order_release);
                aTask->cv.notify_all();
            }
        }
        if (aTask->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            releaseAsyncTask(aTask);
        }
    }

    void ensureWorkersLocked() {
        if (!workers_.empty()) return;
        stop_.store(false, std::memory_order_relaxed);
        workers_.reserve(numWorkers_);
        for (size_t i = 0; i < numWorkers_; ++i) {
            workers_.emplace_back([this]() {
                workerLoop();
            });
        }
    }

    void workerLoop() {
        activeWorkerLoops_.fetch_add(1, std::memory_order_relaxed);
        while (true) {
            ParallelJob* pJob = nullptr;
            TaskItem tItem;
            TamarinAsyncTask* aTask = nullptr;
            bool hasPJob = false;
            bool hasTItem = false;
            bool hasATask = false;

            // Briefly spin-wait before parking on cvTask_ to avoid OS wake/sleep latency
            // between back-to-back parallel loops and spawned tasks.
            for (int spin = 0; spin < 1024; ++spin) {
                if (stop_.load(std::memory_order_acquire) ||
                    pendingCount_.load(std::memory_order_acquire) > 0) {
                    break;
                }
                cpuRelax();
            }

            {
                std::unique_lock<std::mutex> lock(queueMutex_);
                cvTask_.wait(lock, [this]() {
                    return stop_.load(std::memory_order_acquire) ||
                           !parallelQueue_.empty() ||
                           !tasksQueue_.empty() ||
                           !asyncQueue_.empty();
                });

                if (stop_.load(std::memory_order_acquire) &&
                    parallelQueue_.empty() &&
                    tasksQueue_.empty() &&
                    asyncQueue_.empty()) {
                    break;
                }

                if (!parallelQueue_.empty()) {
                    pJob = parallelQueue_.front();
                    parallelQueue_.pop_front();
                    pendingCount_.fetch_sub(1, std::memory_order_release);
                    hasPJob = true;
                } else if (!tasksQueue_.empty()) {
                    tItem = tasksQueue_.front();
                    tasksQueue_.pop_front();
                    pendingCount_.fetch_sub(1, std::memory_order_release);
                    hasTItem = true;
                } else if (!asyncQueue_.empty()) {
                    aTask = asyncQueue_.front();
                    asyncQueue_.pop_front();
                    pendingCount_.fetch_sub(1, std::memory_order_release);
                    hasATask = true;
                }
            }

            if (hasPJob && pJob) {
                runParallelJob(pJob);
            } else if (hasTItem) {
                runTaskItem(tItem);
            } else if (hasATask) {
                runAsyncTaskItem(aTask);
            }
        }
        activeWorkerLoops_.fetch_sub(1, std::memory_order_release);
    }

    size_t numWorkers_ = 0;
    std::atomic<size_t> activeThreadLimit_{0};
    std::vector<std::thread> workers_;
    std::deque<ParallelJob*> parallelQueue_;
    std::deque<TaskItem> tasksQueue_;
    std::deque<TamarinAsyncTask*> asyncQueue_;
    std::mutex queueMutex_;
    std::condition_variable cvTask_;
    std::atomic<bool> stop_{false};
    std::atomic<size_t> pendingCount_{0};
    std::atomic<size_t> activeWorkerLoops_{0};
};

} // namespace tamarin::runtime

extern "C" {

void tamarin_parallel_for(int64_t start, int64_t end, int64_t grain_size,
                          tamarin_parallel_worker_fn worker, void* ctx) {
    if (!worker || start >= end) return;
    tamarin::runtime::ThreadPool::instance().parallelFor(start, end, grain_size, worker, ctx);
}

void* tamarin_task_scope_begin(void) {
    return new tamarin::runtime::TaskScope();
}

void tamarin_task_spawn(void* scope_handle, tamarin_task_fn task, void* ctx) {
    if (!task) return;
    auto* scope = static_cast<tamarin::runtime::TaskScope*>(scope_handle);
    tamarin::runtime::ThreadPool::instance().spawn(scope, task, ctx);
}

void tamarin_task_scope_end(void* scope_handle) {
    if (!scope_handle) return;
    auto* scope = static_cast<tamarin::runtime::TaskScope*>(scope_handle);
    tamarin::runtime::ThreadPool::instance().waitScope(scope);
    delete scope;
}

void* tamarin_async_task_create(tamarin_async_fn fn, const void* ctx_data, int64_t ctx_size, int64_t result_size) {
    if (!fn || ctx_size < 0 || result_size < 0) return nullptr;
    auto* task = tamarin::runtime::acquireAsyncTask();
    if (!task) return nullptr;
    task->fn = fn;
    task->ctxSize = ctx_size;
    task->resultSize = result_size;
    task->ready.store(false, std::memory_order_relaxed);
    task->started.store(true, std::memory_order_relaxed);
    task->refCount.store(1, std::memory_order_relaxed);

    if (ctx_size > 0) {
        if (ctx_size > 128) {
            void* mem = tamarin::runtime::alignedAlloc64(static_cast<size_t>(ctx_size));
            if (!mem) {
                tamarin::runtime::releaseAsyncTask(task);
                return nullptr;
            }
            task->ctxPtr = mem;
            task->heapCtx = true;
        }
        if (ctx_data) {
            std::memcpy(task->ctxPtr, ctx_data, static_cast<size_t>(ctx_size));
        } else {
            std::memset(task->ctxPtr, 0, static_cast<size_t>(ctx_size));
        }
    }

    if (result_size > 128) {
        void* mem = tamarin::runtime::alignedAlloc64(static_cast<size_t>(result_size));
        if (!mem) {
            tamarin::runtime::releaseAsyncTask(task);
            return nullptr;
        }
        task->resultPtr = mem;
        task->heapResult = true;
    }

    // Caller owns the initial ref (refCount = 1); queued workers hold their own ref if dispatched.
    // Fiber eager execution: execute body immediately on current fiber stack with zero thread-switch latency
    task->fn(task->ctxPtr, task->resultPtr);
    task->ready.store(true, std::memory_order_release);

    return task;
}

void* tamarin_async_task_await(void* task_handle) {
    if (!task_handle) return nullptr;
    auto* task = static_cast<tamarin::runtime::TamarinAsyncTask*>(task_handle);

    // Fast path: task is already completed (eager execution)
    if (task->ready.load(std::memory_order_acquire)) {
        return task->resultPtr;
    }

    // Fallback path: task was not started yet
    bool expected = false;
    if (task->started.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        if (task->fn) {
            task->fn(task->ctxPtr, task->resultPtr);
        }
        {
            std::lock_guard<std::mutex> lk(task->mtx);
            task->ready.store(true, std::memory_order_release);
            task->cv.notify_all();
        }
        return task->resultPtr;
    }

    // Task is running on a worker thread: help execute pending work, then sleep on CV
    while (!task->ready.load(std::memory_order_acquire)) {
        if (tamarin::runtime::ThreadPool::instance().executeOnePendingTask()) {
            continue;
        }
        std::unique_lock<std::mutex> lk(task->mtx);
        if (!task->ready.load(std::memory_order_acquire)) {
            task->cv.wait(lk, [&]() {
                return task->ready.load(std::memory_order_acquire);
            });
        }
    }

    return task->resultPtr;
}

int32_t tamarin_async_task_is_ready(void* task_handle) {
    if (!task_handle) return 1;
    auto* task = static_cast<tamarin::runtime::TamarinAsyncTask*>(task_handle);
    return task->ready.load(std::memory_order_acquire) ? 1 : 0;
}

void tamarin_async_task_retain(void* task_handle) {
    if (!task_handle) return;
    auto* task = static_cast<tamarin::runtime::TamarinAsyncTask*>(task_handle);
    task->refCount.fetch_add(1, std::memory_order_relaxed);
}

void tamarin_async_task_free(void* task_handle) {
    if (!task_handle) return;
    auto* task = static_cast<tamarin::runtime::TamarinAsyncTask*>(task_handle);
    if (task->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        tamarin::runtime::releaseAsyncTask(task);
    }
}

void tamarin_yield(void) {
    std::this_thread::yield();
}

int32_t tamarin_concurrency_get_num_threads(void) {
    return static_cast<int32_t>(tamarin::runtime::ThreadPool::instance().numWorkers());
}

void tamarin_concurrency_set_num_threads(int32_t num_threads) {
    tamarin::runtime::ThreadPool::instance().setActiveThreads(num_threads);
}

int32_t tamarin_concurrency_get_max_threads(void) {
    return static_cast<int32_t>(tamarin::runtime::ThreadPool::instance().maxWorkers());
}

void tamarin_concurrency_shutdown(void) {
    tamarin::runtime::ThreadPool::instance().shutdown(false);
}

} // extern "C"
