// page_provider.cpp - Virtual memory page providers, thread-local caches, and generational slab.

#include "tamarin/runtime/page_provider.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#endif

namespace tamarin::runtime {

struct PageProviderStats {
    std::atomic<uint64_t> reserve_count{0};
    std::atomic<uint64_t> commit_count{0};
    std::atomic<uint64_t> decommit_count{0};
    std::atomic<uint64_t> release_count{0};
};
static PageProviderStats s_stats;

static inline bool isPowerOfTwo(size_t v) {
    return v > 0 && (v & (v - 1)) == 0;
}

static inline size_t normalizePow2AtLeast(size_t val, size_t minVal) {
    if (!isPowerOfTwo(minVal)) {
        minVal = 4096;
    }
    if (val <= minVal) return minVal;
    if (isPowerOfTwo(val)) return val;
    size_t p = minVal;
    while (p < val) {
        if (p > (SIZE_MAX >> 1)) {
            return p;
        }
        p <<= 1;
    }
    return p;
}

static inline void normalizePageConfig(size_t& ps, size_t& ag, size_t minOsPage, size_t minOsGran) {
    ps = normalizePow2AtLeast(ps, minOsPage);
    ag = normalizePow2AtLeast(ag, std::max(ps, minOsGran));
}

static inline bool safeAlignUp(size_t val, size_t align, size_t* out) {
    if (!out) return false;
    if (align <= 1) {
        *out = val;
        return true;
    }
    if (isPowerOfTwo(align)) {
        size_t mask = align - 1;
        if (val > SIZE_MAX - mask) return false;
        *out = (val + mask) & ~mask;
        return true;
    }
    size_t rem = val % align;
    if (rem == 0) {
        *out = val;
        return true;
    }
    size_t add = align - rem;
    if (val > SIZE_MAX - add) return false;
    *out = val + add;
    return true;
}

static inline bool safePtrOffset(void* base, size_t offset, size_t size, uintptr_t* outStart = nullptr) {
    if (!base || size == 0) return false;
    uintptr_t baseAddr = reinterpret_cast<uintptr_t>(base);
    if (offset > UINTPTR_MAX - baseAddr) return false;
    uintptr_t startAddr = baseAddr + offset;
    if (size > UINTPTR_MAX - startAddr) return false;
    if (outStart) *outStart = startAddr;
    return true;
}

static inline size_t parsePositiveSizeEnv(const char* name, size_t fallback) {
    const char* env = std::getenv(name);
    if (!env || !*env) return fallback;
    errno = 0;
    char* end = nullptr;
    unsigned long long val = std::strtoull(env, &end, 10);
    if (errno == ERANGE || end == env || val == 0 || val > SIZE_MAX) {
        return fallback;
    }
    return static_cast<size_t>(val);
}

// Provider registry and teardown guard (SDOF-safe).
// Prevents thread-local caches destroyed after ProviderState from touching freed globals.

static std::atomic<bool> s_providerStateDestroyed{false};
static std::atomic<size_t> s_activeProviderOps{0};

struct ProviderState {
#ifndef _WIN32
    std::mutex posixReservationMtx;
    std::unordered_map<void*, size_t> posixReservations;
#endif
    std::mutex providerMtx;
    std::unique_ptr<MemoryPageProvider> defaultProvider;
    MemoryPageProvider* activeProvider = nullptr;

    ~ProviderState() {
        s_providerStateDestroyed.store(true, std::memory_order_release);
        for (int i = 0; i < 1000 && s_activeProviderOps.load(std::memory_order_acquire) > 0; ++i) {
            // Drain concurrent provider operations before tearing down registries
        }
    }
};

static ProviderState& getProviderState() {
    static ProviderState state;
    return state;
}

struct ProviderOpGuard {
    bool active = false;
    ProviderOpGuard() {
        if (!s_providerStateDestroyed.load(std::memory_order_acquire)) {
            s_activeProviderOps.fetch_add(1, std::memory_order_acq_rel);
            if (!s_providerStateDestroyed.load(std::memory_order_acquire)) {
                active = true;
            } else {
                s_activeProviderOps.fetch_sub(1, std::memory_order_acq_rel);
            }
        }
    }
    ~ProviderOpGuard() {
        if (active) {
            s_activeProviderOps.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
};

#ifdef _WIN32

static inline void queryWindowsSystemSizes(size_t& osPage, size_t& osGran) {
    SYSTEM_INFO sysInfo;
    GetSystemInfo(&sysInfo);
    osPage = sysInfo.dwPageSize > 0 ? static_cast<size_t>(sysInfo.dwPageSize) : 4096;
    osGran = sysInfo.dwAllocationGranularity > 0 ? static_cast<size_t>(sysInfo.dwAllocationGranularity) : 65536;
}

WindowsPageProvider::WindowsPageProvider() {
    size_t osPage = 4096;
    size_t osGran = 65536;
    queryWindowsSystemSizes(osPage, osGran);

    pageSize_ = parsePositiveSizeEnv("TAMARIN_PAGE_SIZE", osPage);
    allocGranularity_ = parsePositiveSizeEnv("TAMARIN_ALLOC_GRANULARITY", std::max(osGran, osPage));
    normalizePageConfig(pageSize_, allocGranularity_, osPage, osPage);
}

WindowsPageProvider::WindowsPageProvider(size_t customPageSize, size_t customAllocGran)
    : pageSize_(customPageSize), allocGranularity_(customAllocGran) {
    size_t osPage = 4096;
    size_t osGran = 65536;
    queryWindowsSystemSizes(osPage, osGran);
    (void)osGran;
    normalizePageConfig(pageSize_, allocGranularity_, osPage, osPage);
}

void WindowsPageProvider::setPageSize(size_t ps) {
    size_t osPage = 4096;
    size_t osGran = 65536;
    queryWindowsSystemSizes(osPage, osGran);
    (void)osGran;
    pageSize_ = normalizePow2AtLeast(ps, osPage);
    if (allocGranularity_ < pageSize_ || !isPowerOfTwo(allocGranularity_)) {
        allocGranularity_ = normalizePow2AtLeast(allocGranularity_, pageSize_);
    }
}

void WindowsPageProvider::setAllocationGranularity(size_t ag) {
    allocGranularity_ = normalizePow2AtLeast(ag, pageSize_);
}

// Windows VirtualAlloc reserves at allocation granularity (typically 64 KiB)
// and commits/decommits at page granularity (typically 4 KiB).
void* WindowsPageProvider::reserve(size_t size) {
    if (size == 0) return nullptr;
    s_stats.reserve_count.fetch_add(1, std::memory_order_relaxed);
    return VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_READWRITE);
}

bool WindowsPageProvider::commit(void* base, size_t offset, size_t size) {
    if (!safePtrOffset(base, offset, size)) return false;
    char* target = static_cast<char*>(base) + offset;
    s_stats.commit_count.fetch_add(1, std::memory_order_relaxed);
    void* result = VirtualAlloc(target, size, MEM_COMMIT, PAGE_READWRITE);
    return result != nullptr;
}

bool WindowsPageProvider::decommit(void* base, size_t offset, size_t size) {
    if (!safePtrOffset(base, offset, size)) return false;
    char* target = static_cast<char*>(base) + offset;
    s_stats.decommit_count.fetch_add(1, std::memory_order_relaxed);
    return VirtualFree(target, size, MEM_DECOMMIT) != 0;
}

bool WindowsPageProvider::release(void* base) {
    if (!base) return false;
    s_stats.release_count.fetch_add(1, std::memory_order_relaxed);
    return VirtualFree(base, 0, MEM_RELEASE) != 0;
}

size_t WindowsPageProvider::getResidentWorkingSet() const {
    PROCESS_MEMORY_COUNTERS pmc;
    std::memset(&pmc, 0, sizeof(pmc));
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return static_cast<size_t>(pmc.WorkingSetSize);
    }
    return 0;
}

#else

static inline size_t queryPosixOsPageSize() {
    long sz = sysconf(_SC_PAGESIZE);
    return sz > 0 ? static_cast<size_t>(sz) : 4096;
}

PosixPageProvider::PosixPageProvider() {
    size_t osPage = queryPosixOsPageSize();
    pageSize_ = parsePositiveSizeEnv("TAMARIN_PAGE_SIZE", std::max<size_t>(4096, osPage));
    allocGranularity_ = parsePositiveSizeEnv("TAMARIN_ALLOC_GRANULARITY", 65536);
    normalizePageConfig(pageSize_, allocGranularity_, osPage, osPage);
}

PosixPageProvider::PosixPageProvider(size_t customPageSize, size_t customAllocGran)
    : pageSize_(customPageSize), allocGranularity_(customAllocGran) {
    size_t osPage = queryPosixOsPageSize();
    normalizePageConfig(pageSize_, allocGranularity_, osPage, osPage);
}

void PosixPageProvider::setPageSize(size_t ps) {
    size_t osPage = queryPosixOsPageSize();
    pageSize_ = normalizePow2AtLeast(ps, osPage);
    if (allocGranularity_ < pageSize_ || !isPowerOfTwo(allocGranularity_)) {
        allocGranularity_ = normalizePow2AtLeast(allocGranularity_, pageSize_);
    }
}

void PosixPageProvider::setAllocationGranularity(size_t ag) {
    allocGranularity_ = normalizePow2AtLeast(ag, pageSize_);
}

// POSIX mmap aligns only to OS page size; over-allocate and unmap prefix/suffix
// to guarantee allocGranularity_ alignment, and record size for munmap in release().
void* PosixPageProvider::reserve(size_t size) {
    if (size == 0) return nullptr;
    size_t osPage = queryPosixOsPageSize();
    size_t gran = (allocGranularity_ > 0) ? allocGranularity_ : 65536;
    if (gran < osPage) gran = osPage;

    size_t alignedSize = 0;
    if (!safeAlignUp(size, gran, &alignedSize)) {
        return nullptr;
    }
    s_stats.reserve_count.fetch_add(1, std::memory_order_relaxed);

    void* finalPtr = nullptr;
    if (gran <= osPage) {
        finalPtr = mmap(nullptr, alignedSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (finalPtr == MAP_FAILED) return nullptr;
    } else {
        if (alignedSize > SIZE_MAX - gran) return nullptr;
        size_t totalReserve = alignedSize + gran;
        void* raw = mmap(nullptr, totalReserve, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (raw == MAP_FAILED) return nullptr;

        uintptr_t rawAddr = reinterpret_cast<uintptr_t>(raw);
        uintptr_t alignedAddr = 0;
        if (isPowerOfTwo(gran)) {
            alignedAddr = (rawAddr + gran - 1) & ~(static_cast<uintptr_t>(gran) - 1);
        } else {
            uintptr_t rem = rawAddr % gran;
            alignedAddr = (rem == 0) ? rawAddr : (rawAddr + (gran - rem));
        }

        size_t prefix = static_cast<size_t>(alignedAddr - rawAddr);
        if (prefix > 0) {
            munmap(raw, prefix);
        }

        size_t suffix = totalReserve - prefix - alignedSize;
        if (suffix > 0) {
            munmap(reinterpret_cast<void*>(alignedAddr + alignedSize), suffix);
        }

        finalPtr = reinterpret_cast<void*>(alignedAddr);
    }

    ProviderOpGuard guard;
    if (guard.active) {
        auto& st = getProviderState();
        std::lock_guard<std::mutex> lock(st.posixReservationMtx);
        st.posixReservations[finalPtr] = alignedSize;
    } else {
        munmap(finalPtr, alignedSize);
        return nullptr;
    }
    return finalPtr;
}

// Rounds [offset, offset + size) outward to OS page boundaries and enables R/W access.
bool PosixPageProvider::commit(void* base, size_t offset, size_t size) {
    uintptr_t addr = 0;
    if (!safePtrOffset(base, offset, size, &addr)) return false;
    size_t osPage = queryPosixOsPageSize();
    if (!isPowerOfTwo(osPage)) osPage = 4096;
    uintptr_t endAddr = addr + size;
    if (endAddr > UINTPTR_MAX - (osPage - 1)) return false;
    uintptr_t alignedStart = addr & ~(static_cast<uintptr_t>(osPage) - 1);
    uintptr_t alignedEnd = (endAddr + osPage - 1) & ~(static_cast<uintptr_t>(osPage) - 1);
    size_t alignedLen = static_cast<size_t>(alignedEnd - alignedStart);
    if (alignedLen == 0) return false;
    s_stats.commit_count.fetch_add(1, std::memory_order_relaxed);
    return mprotect(reinterpret_cast<void*>(alignedStart), alignedLen, PROT_READ | PROT_WRITE) == 0;
}

bool PosixPageProvider::decommit(void* base, size_t offset, size_t size) {
    uintptr_t addr = 0;
    if (!safePtrOffset(base, offset, size, &addr)) return false;
    size_t osPage = queryPosixOsPageSize();
    if (!isPowerOfTwo(osPage)) osPage = 4096;
    uintptr_t endAddr = addr + size;
    if (endAddr > UINTPTR_MAX - (osPage - 1)) return false;
    uintptr_t alignedStart = addr & ~(static_cast<uintptr_t>(osPage) - 1);
    uintptr_t alignedEnd = (endAddr + osPage - 1) & ~(static_cast<uintptr_t>(osPage) - 1);
    size_t alignedLen = static_cast<size_t>(alignedEnd - alignedStart);
    if (alignedLen == 0) return false;
    s_stats.decommit_count.fetch_add(1, std::memory_order_relaxed);
#if defined(__APPLE__)
    // macOS MADV_DONTNEED does not guarantee zero-fill on reuse; atomically remap PROT_NONE.
#ifdef MAP_ANONYMOUS
    constexpr int anonFlag = MAP_ANONYMOUS;
#else
    constexpr int anonFlag = MAP_ANON;
#endif
    void* remapped = mmap(reinterpret_cast<void*>(alignedStart), alignedLen, PROT_NONE,
                          MAP_PRIVATE | anonFlag | MAP_FIXED, -1, 0);
    return remapped != MAP_FAILED;
#else
#if defined(__linux__) && defined(MADV_DONTNEED)
    if (madvise(reinterpret_cast<void*>(alignedStart), alignedLen, MADV_DONTNEED) != 0) {
        void* remapped = mmap(reinterpret_cast<void*>(alignedStart), alignedLen, PROT_NONE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        return remapped != MAP_FAILED;
    }
    return mprotect(reinterpret_cast<void*>(alignedStart), alignedLen, PROT_NONE) == 0;
#else
    void* remapped = mmap(reinterpret_cast<void*>(alignedStart), alignedLen, PROT_NONE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    return remapped != MAP_FAILED;
#endif
#endif
}

bool PosixPageProvider::release(void* base) {
    if (!base) return false;
    ProviderOpGuard guard;
    if (!guard.active) return false;
    size_t size = 0;
    {
        auto& st = getProviderState();
        std::lock_guard<std::mutex> lock(st.posixReservationMtx);
        auto it = st.posixReservations.find(base);
        if (it != st.posixReservations.end()) {
            size = it->second;
            st.posixReservations.erase(it);
        }
    }
    if (size == 0) return false;
    s_stats.release_count.fetch_add(1, std::memory_order_relaxed);
    return munmap(base, size) == 0;
}

size_t PosixPageProvider::getResidentWorkingSet() const {
#if defined(__APPLE__)
    mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
        return static_cast<size_t>(info.resident_size);
    }
#else
    FILE* f = fopen("/proc/self/statm", "r");
    if (f) {
        long pages = 0;
        long resident = 0;
        if (fscanf(f, "%ld %ld", &pages, &resident) == 2) {
            fclose(f);
            if (resident <= 0) return 0;
            size_t osPage = queryPosixOsPageSize();
            size_t resPages = static_cast<size_t>(resident);
            if (resPages > SIZE_MAX / osPage) return SIZE_MAX;
            return resPages * osPage;
        }
        fclose(f);
    }
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) == 0 && usage.ru_maxrss > 0) {
        size_t maxRssKb = static_cast<size_t>(usage.ru_maxrss);
        if (maxRssKb > SIZE_MAX / 1024) return SIZE_MAX;
        return maxRssKb * 1024;
    }
#endif
    return 0;
}
#endif

// Fallback page provider.

FallbackPageProvider::FallbackPageProvider(size_t customPageSize, size_t customAllocGran)
    : pageSize_(customPageSize), allocGranularity_(customAllocGran) {
    normalizePageConfig(pageSize_, allocGranularity_, 4096, 4096);
}

void FallbackPageProvider::setPageSize(size_t ps) {
    pageSize_ = normalizePow2AtLeast(ps, 4096);
    if (allocGranularity_ < pageSize_ || !isPowerOfTwo(allocGranularity_)) {
        allocGranularity_ = normalizePow2AtLeast(allocGranularity_, pageSize_);
    }
}

void FallbackPageProvider::setAllocationGranularity(size_t ag) {
    allocGranularity_ = normalizePow2AtLeast(ag, pageSize_);
}

void* FallbackPageProvider::reserve(size_t size) {
    if (size == 0) return nullptr;
    size_t align = std::max<size_t>(64, pageSize_);
    if (!isPowerOfTwo(align)) {
        align = normalizePow2AtLeast(align, 64);
    }
    size_t allocSize = 0;
    if (!safeAlignUp(size, align, &allocSize)) {
        return nullptr;
    }
    s_stats.reserve_count.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
    void* ptr = _aligned_malloc(allocSize, align);
#else
    void* ptr = std::aligned_alloc(align, allocSize);
#endif
    if (!ptr) return nullptr;
    std::memset(ptr, 0, allocSize);
    return ptr;
}

bool FallbackPageProvider::commit(void* base, size_t offset, size_t size) {
    if (!safePtrOffset(base, offset, size)) return false;
    s_stats.commit_count.fetch_add(1, std::memory_order_relaxed);
    std::memset(static_cast<char*>(base) + offset, 0, size);
    return true;
}

bool FallbackPageProvider::decommit(void* base, size_t offset, size_t size) {
    if (!safePtrOffset(base, offset, size)) return false;
    s_stats.decommit_count.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool FallbackPageProvider::release(void* base) {
    if (!base) return false;
    s_stats.release_count.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
    _aligned_free(base);
#else
    std::free(base);
#endif
    return true;
}

// Platform provider registry.

static void ensureDefaultProviderLocked(ProviderState& st) {
    if (!st.defaultProvider) {
        const char* envFallback = std::getenv("TAMARIN_USE_FALLBACK_PROVIDER");
        if (envFallback && (std::strcmp(envFallback, "1") == 0 || std::strcmp(envFallback, "true") == 0)) {
            size_t ps = parsePositiveSizeEnv("TAMARIN_PAGE_SIZE", 4096);
            size_t ag = parsePositiveSizeEnv("TAMARIN_ALLOC_GRANULARITY", 65536);
            st.defaultProvider = std::make_unique<FallbackPageProvider>(ps, ag);
        } else {
#ifdef _WIN32
            st.defaultProvider = std::make_unique<WindowsPageProvider>();
#elif defined(__unix__) || defined(__APPLE__) || defined(__linux__)
            st.defaultProvider = std::make_unique<PosixPageProvider>();
#else
            st.defaultProvider = std::make_unique<FallbackPageProvider>();
#endif
        }
    }
}

MemoryPageProvider& getPlatformPageProvider() {
    auto& st = getProviderState();
    std::lock_guard<std::mutex> lock(st.providerMtx);
    if (st.activeProvider) return *st.activeProvider;
    ensureDefaultProviderLocked(st);
    return *st.defaultProvider;
}

void setPlatformPageProvider(MemoryPageProvider* provider) {
    if (s_providerStateDestroyed.load(std::memory_order_acquire)) return;
    auto& st = getProviderState();
    std::lock_guard<std::mutex> lock(st.providerMtx);
    st.activeProvider = provider;
}

void resetPlatformPageProvider() {
    if (s_providerStateDestroyed.load(std::memory_order_acquire)) return;
    auto& st = getProviderState();
    std::lock_guard<std::mutex> lock(st.providerMtx);
    st.activeProvider = nullptr;
}

// Shared thread-local cache slot helpers.

struct CacheSlot {
    void* base = nullptr;
    size_t reserved_size = 0;
    size_t committed_size = 0;
};

template <size_t N>
static inline void clearSlotPool(CacheSlot (&slots)[N], size_t& aggregate_committed) {
    if (s_providerStateDestroyed.load(std::memory_order_acquire)) {
        for (auto& s : slots) {
            s.base = nullptr;
            s.reserved_size = 0;
            s.committed_size = 0;
        }
        aggregate_committed = 0;
        return;
    }

    ProviderOpGuard guard;
    if (!guard.active) {
        for (auto& s : slots) {
            s.base = nullptr;
            s.reserved_size = 0;
            s.committed_size = 0;
        }
        aggregate_committed = 0;
        return;
    }

    auto& provider = getPlatformPageProvider();
    for (auto& s : slots) {
        if (s.base) {
            provider.release(s.base);
            s.base = nullptr;
            s.reserved_size = 0;
            s.committed_size = 0;
        }
    }
    aggregate_committed = 0;
}

template <size_t N>
static inline void* acquireBestFitSlot(CacheSlot (&slots)[N], size_t& aggregate_committed,
                                       size_t needed_res, size_t* out_reserved, size_t* out_committed,
                                       bool checkSlot0First) {
    size_t chosen = N;
    if (checkSlot0First && slots[0].base != nullptr && slots[0].reserved_size >= needed_res) {
        chosen = 0;
    } else {
        size_t startIdx = checkSlot0First ? 1 : 0;
        size_t best_diff = static_cast<size_t>(-1);
        for (size_t i = startIdx; i < N; ++i) {
            if (slots[i].base != nullptr && slots[i].reserved_size >= needed_res) {
                size_t diff = slots[i].reserved_size - needed_res;
                if (diff < best_diff) {
                    best_diff = diff;
                    chosen = i;
                    if (diff == 0) break;
                }
            }
        }
    }

    if (chosen < N) {
        void* base = slots[chosen].base;
        size_t rsize = slots[chosen].reserved_size;
        size_t csize = slots[chosen].committed_size;
        if (out_reserved) *out_reserved = rsize;
        if (out_committed) *out_committed = csize;
        slots[chosen].base = nullptr;
        slots[chosen].reserved_size = 0;
        slots[chosen].committed_size = 0;
        if (aggregate_committed >= csize) {
            aggregate_committed -= csize;
        } else {
            aggregate_committed = 0;
        }
        return base;
    }

    if (out_reserved) *out_reserved = 0;
    if (out_committed) *out_committed = 0;
    return nullptr;
}

template <size_t N>
static inline int32_t putSlotPool(CacheSlot (&slots)[N], size_t& aggregate_committed,
                                  int32_t policy, size_t memory_cap,
                                  void* base, size_t reserved_size, size_t committed_size, size_t used_size) {
    size_t free_idx = N;
    for (size_t i = 0; i < N; ++i) {
        if (slots[i].base == nullptr) {
            free_idx = i;
            break;
        }
    }

    if (free_idx >= N) {
        // Pool is full; release directly without redundant decommit or memset
        getPlatformPageProvider().release(base);
        return 0;
    }

    if (policy == 0) {
        if (committed_size > 0) {
            getPlatformPageProvider().decommit(base, 0, committed_size);
        }
        slots[free_idx].base = base;
        slots[free_idx].reserved_size = reserved_size;
        slots[free_idx].committed_size = 0;
        return 1;
    }

    // Policy 1: Retain committed up to memory_cap (overflow-safe cap check)
    const bool exceeds_cap = (committed_size > memory_cap) ||
                             (aggregate_committed > memory_cap - committed_size);
    if (exceeds_cap) {
        // Decommit before pooling; skip memset since decommit + re-commit zeroes pages
        if (committed_size > 0) {
            getPlatformPageProvider().decommit(base, 0, committed_size);
            committed_size = 0;
        }
    } else {
        const size_t bytes_to_zero = std::min(used_size > 0 ? used_size : committed_size, committed_size);
        if (bytes_to_zero > 0) {
            std::memset(base, 0, bytes_to_zero);
        }
    }

    slots[free_idx].base = base;
    slots[free_idx].reserved_size = reserved_size;
    slots[free_idx].committed_size = committed_size;
    aggregate_committed += committed_size;
    return 1;
}

// Thread-local reservation cache and fast small-region pool (4 slots, <= alloc_gran).
// Checks slot 0 first for single-region churn; t_rcacheDestroyed guards post-TLS teardown calls.

static thread_local bool t_rcacheDestroyed = false;

struct ThreadReservationCache {
    static constexpr size_t MAX_SLOTS = 4;
    CacheSlot slots[MAX_SLOTS];
    int32_t policy = 1; // 0 = decommit-on-reuse, 1 = fast small-region pool (retain-committed)
    size_t memory_cap = 131072; // default 128 KB aggregate cap across the entire pool
    size_t aggregate_committed = 0;

    ThreadReservationCache() {
        const char* envPol = std::getenv("TAMARIN_RCACHE_POLICY");
        if (envPol && *envPol) {
            policy = std::atoi(envPol);
        }
        memory_cap = parsePositiveSizeEnv("TAMARIN_RCACHE_MEMCAP", 131072);
    }

    ~ThreadReservationCache() {
        t_rcacheDestroyed = true;
        clear();
    }

    void clear() {
        clearSlotPool(slots, aggregate_committed);
    }

    void* acquire(size_t needed_res, size_t* out_reserved, size_t* out_committed) {
        return acquireBestFitSlot(slots, aggregate_committed, needed_res, out_reserved, out_committed, true);
    }

    int32_t put(void* base, size_t reserved_size, size_t committed_size, size_t used_size) {
        if (!base) return 0;
        if (s_providerStateDestroyed.load(std::memory_order_acquire)) return 0;

        ProviderOpGuard guard;
        if (!guard.active) return 0;

        // Query allocationGranularity dynamically so provider updates are always respected
        const size_t alloc_gran = getPlatformPageProvider().allocationGranularity();
        if (reserved_size > alloc_gran) {
            getPlatformPageProvider().release(base);
            return 0;
        }

        return putSlotPool(slots, aggregate_committed, policy, memory_cap,
                           base, reserved_size, committed_size, used_size);
    }
};

static thread_local ThreadReservationCache t_rcache;

// Thread-local large-chunk and growth-chunk reuse pool (8 slots, <= 8 MiB, best-fit).

static thread_local bool t_chunkCacheDestroyed = false;

struct ThreadChunkCache {
    static constexpr size_t MAX_SLOTS = 8;
    CacheSlot slots[MAX_SLOTS];
    int32_t policy = 1; // 1 = retain-committed, 0 = decommit-on-reuse
    size_t memory_cap = 4194304; // 4 MB default aggregate committed cap
    size_t aggregate_committed = 0;

    ThreadChunkCache() {
        const char* envPol = std::getenv("TAMARIN_CHUNK_CACHE_POLICY");
        if (envPol && *envPol) {
            policy = std::atoi(envPol);
        }
        memory_cap = parsePositiveSizeEnv("TAMARIN_CHUNK_CACHE_MEMCAP", 4194304);
    }

    ~ThreadChunkCache() {
        t_chunkCacheDestroyed = true;
        clear();
    }

    void clear() {
        clearSlotPool(slots, aggregate_committed);
    }

    void* acquire(size_t needed_res, size_t* out_reserved, size_t* out_committed) {
        return acquireBestFitSlot(slots, aggregate_committed, needed_res, out_reserved, out_committed, false);
    }

    int32_t put(void* base, size_t reserved_size, size_t committed_size, size_t used_size) {
        if (!base) return 0;
        if (s_providerStateDestroyed.load(std::memory_order_acquire)) return 0;

        ProviderOpGuard guard;
        if (!guard.active) return 0;

        static constexpr size_t MAX_CHUNK_SIZE = 8 * 1024 * 1024; // 8 MB max
        if (reserved_size > MAX_CHUNK_SIZE || reserved_size > memory_cap) {
            getPlatformPageProvider().release(base);
            return 0;
        }

        return putSlotPool(slots, aggregate_committed, policy, memory_cap,
                           base, reserved_size, committed_size, used_size);
    }
};

static thread_local ThreadChunkCache t_chunk_cache;

// Thread-local sidecar chunk reuse pool (single-slot malloc/free cache).

static thread_local bool t_sidecarCacheDestroyed = false;

struct ThreadSidecarCache {
    void* cached_chunk = nullptr;

    ~ThreadSidecarCache() {
        t_sidecarCacheDestroyed = true;
        clear();
    }

    void clear() {
        if (cached_chunk) {
            std::free(cached_chunk);
            cached_chunk = nullptr;
        }
    }

    void* acquire() {
        void* p = cached_chunk;
        cached_chunk = nullptr;
        return p;
    }

    void put(void* chunk) {
        if (!chunk) return;
        if (!cached_chunk) {
            cached_chunk = chunk;
        } else {
            std::free(chunk);
        }
    }
};

static thread_local ThreadSidecarCache t_sidecar_cache;

} // namespace tamarin::runtime

// C-linkage runtime exports.

extern "C" {

void* __tamarin_runtime_page_reserve(size_t size) {
    return tamarin::runtime::getPlatformPageProvider().reserve(size);
}

void* __tamarin_runtime_page_commit(void* base, size_t offset, size_t size) {
    if (tamarin::runtime::getPlatformPageProvider().commit(base, offset, size)) {
        return static_cast<char*>(base) + offset;
    }
    return nullptr;
}

int32_t __tamarin_runtime_page_decommit(void* base, size_t offset, size_t size) {
    return tamarin::runtime::getPlatformPageProvider().decommit(base, offset, size) ? 1 : 0;
}

int32_t __tamarin_runtime_page_release(void* base) {
    return tamarin::runtime::getPlatformPageProvider().release(base) ? 1 : 0;
}

size_t __tamarin_runtime_page_size() {
    return tamarin::runtime::getPlatformPageProvider().pageSize();
}

size_t __tamarin_runtime_allocation_granularity() {
    return tamarin::runtime::getPlatformPageProvider().allocationGranularity();
}

size_t __tamarin_runtime_working_set_bytes() {
    return tamarin::runtime::getPlatformPageProvider().getResidentWorkingSet();
}

void* __tamarin_runtime_rcache_acquire(size_t needed_res, size_t* out_reserved, size_t* out_committed) {
    if (tamarin::runtime::t_rcacheDestroyed) {
        if (out_reserved) *out_reserved = 0;
        if (out_committed) *out_committed = 0;
        return nullptr;
    }
    return tamarin::runtime::t_rcache.acquire(needed_res, out_reserved, out_committed);
}

int32_t __tamarin_runtime_rcache_put(void* base, size_t reserved_size, size_t committed_size, size_t used_size) {
    if (tamarin::runtime::t_rcacheDestroyed) {
        if (base && !tamarin::runtime::s_providerStateDestroyed.load(std::memory_order_acquire)) {
            tamarin::runtime::getPlatformPageProvider().release(base);
        }
        return 0;
    }
    return tamarin::runtime::t_rcache.put(base, reserved_size, committed_size, used_size);
}

size_t __tamarin_runtime_rcache_get_aggregate_committed() {
    if (tamarin::runtime::t_rcacheDestroyed) return 0;
    return tamarin::runtime::t_rcache.aggregate_committed;
}

void __tamarin_runtime_rcache_clear() {
    if (tamarin::runtime::t_rcacheDestroyed) return;
    tamarin::runtime::t_rcache.clear();
}

void __tamarin_runtime_rcache_set_policy(int32_t policy, size_t memory_cap) {
    if (tamarin::runtime::t_rcacheDestroyed) return;
    tamarin::runtime::t_rcache.policy = policy;
    if (memory_cap > 0) tamarin::runtime::t_rcache.memory_cap = memory_cap;
}

int32_t __tamarin_runtime_rcache_get_policy() {
    if (tamarin::runtime::t_rcacheDestroyed) return 0;
    return tamarin::runtime::t_rcache.policy;
}

void* __tamarin_runtime_chunk_cache_acquire(size_t needed_res, size_t* out_reserved, size_t* out_committed) {
    if (tamarin::runtime::t_chunkCacheDestroyed) {
        if (out_reserved) *out_reserved = 0;
        if (out_committed) *out_committed = 0;
        return nullptr;
    }
    return tamarin::runtime::t_chunk_cache.acquire(needed_res, out_reserved, out_committed);
}

int32_t __tamarin_runtime_chunk_cache_put(void* base, size_t reserved_size, size_t committed_size, size_t used_size) {
    if (tamarin::runtime::t_chunkCacheDestroyed) {
        if (base && !tamarin::runtime::s_providerStateDestroyed.load(std::memory_order_acquire)) {
            tamarin::runtime::getPlatformPageProvider().release(base);
        }
        return 0;
    }
    return tamarin::runtime::t_chunk_cache.put(base, reserved_size, committed_size, used_size);
}

void __tamarin_runtime_chunk_cache_clear() {
    if (tamarin::runtime::t_chunkCacheDestroyed) return;
    tamarin::runtime::t_chunk_cache.clear();
}

void __tamarin_runtime_chunk_cache_set_policy(int32_t policy, size_t memory_cap) {
    if (tamarin::runtime::t_chunkCacheDestroyed) return;
    tamarin::runtime::t_chunk_cache.policy = policy;
    if (memory_cap > 0) tamarin::runtime::t_chunk_cache.memory_cap = memory_cap;
}

int32_t __tamarin_runtime_chunk_cache_get_policy() {
    if (tamarin::runtime::t_chunkCacheDestroyed) return 0;
    return tamarin::runtime::t_chunk_cache.policy;
}

size_t __tamarin_runtime_chunk_cache_get_aggregate_committed() {
    if (tamarin::runtime::t_chunkCacheDestroyed) return 0;
    return tamarin::runtime::t_chunk_cache.aggregate_committed;
}

void* __tamarin_runtime_sidecar_cache_acquire() {
    if (tamarin::runtime::t_sidecarCacheDestroyed) return nullptr;
    return tamarin::runtime::t_sidecar_cache.acquire();
}

void __tamarin_runtime_sidecar_cache_put(void* chunk) {
    if (tamarin::runtime::t_sidecarCacheDestroyed) {
        std::free(chunk);
        return;
    }
    tamarin::runtime::t_sidecar_cache.put(chunk);
}

void __tamarin_runtime_sidecar_cache_clear() {
    if (tamarin::runtime::t_sidecarCacheDestroyed) return;
    tamarin::runtime::t_sidecar_cache.clear();
}

uint64_t __tamarin_runtime_get_reserve_count() {
    return tamarin::runtime::s_stats.reserve_count.load(std::memory_order_relaxed);
}

uint64_t __tamarin_runtime_get_commit_count() {
    return tamarin::runtime::s_stats.commit_count.load(std::memory_order_relaxed);
}

uint64_t __tamarin_runtime_get_decommit_count() {
    return tamarin::runtime::s_stats.decommit_count.load(std::memory_order_relaxed);
}

uint64_t __tamarin_runtime_get_release_count() {
    return tamarin::runtime::s_stats.release_count.load(std::memory_order_relaxed);
}

void __tamarin_runtime_reset_counters() {
    tamarin::runtime::s_stats.reserve_count.store(0, std::memory_order_relaxed);
    tamarin::runtime::s_stats.commit_count.store(0, std::memory_order_relaxed);
    tamarin::runtime::s_stats.decommit_count.store(0, std::memory_order_relaxed);
    tamarin::runtime::s_stats.release_count.store(0, std::memory_order_relaxed);
}

void __tamarin_runtime_set_page_provider(tamarin::runtime::MemoryPageProvider* provider) {
    tamarin::runtime::setPlatformPageProvider(provider);
}

tamarin::runtime::MemoryPageProvider* __tamarin_runtime_get_page_provider() {
    return &tamarin::runtime::getPlatformPageProvider();
}

// Generational slab runtime.
// Generation parity: 0 = never used, odd = live, even (>0) = free.
// Once a slot reaches SLAB_RETIRE_THRESHOLD it becomes SLAB_RETIRED_GEN and is never
// pushed back onto the free list, preventing 32-bit counter wraparound from aliasing old handles.

static constexpr uint32_t SLAB_RETIRED_GEN = 0xFFFFFFFF;
static constexpr uint32_t SLAB_RETIRE_THRESHOLD = 0xFFFFFFFE;

static bool slab_compute_layout(size_t slot_count, size_t stride, size_t align_req,
                                size_t* out_gens_bytes, size_t* out_gens_bytes_aligned,
                                size_t* out_total_res, size_t* out_total_com) {
    if (slot_count == 0 || stride == 0) return false;
    if (slot_count > SIZE_MAX / sizeof(uint32_t)) return false;
    if (slot_count > SIZE_MAX / stride) return false;

    size_t gens_bytes = slot_count * sizeof(uint32_t);
    size_t align_eff = std::max<size_t>(align_req, 16);
    size_t gens_bytes_aligned = 0;
    if (!tamarin::runtime::safeAlignUp(gens_bytes, align_eff, &gens_bytes_aligned)) {
        return false;
    }

    size_t slots_bytes = slot_count * stride;
    if (gens_bytes_aligned > SIZE_MAX - slots_bytes) return false;
    size_t total_memory = gens_bytes_aligned + slots_bytes;

    auto& provider = tamarin::runtime::getPlatformPageProvider();
    size_t gran = provider.allocationGranularity();
    size_t page_sz = provider.pageSize();

    size_t total_res = 0;
    size_t total_com = 0;
    if (!tamarin::runtime::safeAlignUp(total_memory, gran, &total_res)) return false;
    if (!tamarin::runtime::safeAlignUp(total_memory, page_sz, &total_com)) return false;
    if (total_res < total_com) total_res = total_com;

    *out_gens_bytes = gens_bytes;
    *out_gens_bytes_aligned = gens_bytes_aligned;
    *out_total_res = total_res;
    *out_total_com = total_com;
    return true;
}

static void* slab_acquire_backing(size_t total_res, size_t total_com, size_t* out_res, size_t* out_com) {
    auto& provider = tamarin::runtime::getPlatformPageProvider();
    size_t c_res = 0, c_com = 0;
    void* base = tamarin::runtime::t_chunk_cache.acquire(total_res, &c_res, &c_com);
    if (!base) {
        base = provider.reserve(total_res);
        if (!base) return nullptr;
        if (!provider.commit(base, 0, total_com)) {
            provider.release(base);
            return nullptr;
        }
        c_res = total_res;
        c_com = total_com;
    } else if (c_com < total_com) {
        if (c_res < total_com || !provider.commit(base, c_com, total_com - c_com)) {
            provider.release(base);
            return nullptr;
        }
        c_com = total_com;
    }
    *out_res = c_res;
    *out_com = c_com;
    return base;
}

static bool find_slab_slot(tamarin::runtime::TamarinSlab* slab, uint32_t slot,
                           uint32_t** out_gen_ptr, uint8_t** out_slot_ptr) {
    if (!slab || slot >= slab->capacity) return false;
    uint32_t cap0 = slab->chunks ? slab->chunks->slot_offset : static_cast<uint32_t>(slab->capacity);
    if (slot < cap0) {
        if (out_gen_ptr) *out_gen_ptr = &slab->generations[slot];
        if (out_slot_ptr) *out_slot_ptr = slab->slots + static_cast<size_t>(slot) * slab->slot_stride;
        return true;
    }
    for (auto* chunk = slab->chunks; chunk != nullptr; chunk = chunk->next) {
        if (slot >= chunk->slot_offset && slot < chunk->slot_offset + chunk->capacity) {
            uint32_t local = slot - chunk->slot_offset;
            if (out_gen_ptr) *out_gen_ptr = &chunk->generations[local];
            if (out_slot_ptr) *out_slot_ptr = chunk->slots + static_cast<size_t>(local) * slab->slot_stride;
            return true;
        }
    }
    return false;
}

static bool slab_grow_chunk(tamarin::runtime::TamarinSlab* slab) {
    if (!slab || slab->slot_stride == 0) return false;
    uint64_t raw_cap = slab->capacity;
    uint32_t chunk_cap = (raw_cap < 64ULL) ? 64U
                       : (raw_cap > 65536ULL ? 65536U : static_cast<uint32_t>(raw_cap));

    if (slab->capacity > 0xFFFFFFFFULL ||
        static_cast<uint64_t>(chunk_cap) > (0xFFFFFFFFULL - slab->capacity)) {
        return false;
    }

    size_t align_req = 16;
    if (slab->slot_stride % 64 == 0) align_req = 64;
    else if (slab->slot_stride % 32 == 0) align_req = 32;

    size_t gens_bytes = 0, gens_bytes_aligned = 0, total_res = 0, total_com = 0;
    if (!slab_compute_layout(static_cast<size_t>(chunk_cap), static_cast<size_t>(slab->slot_stride),
                             align_req, &gens_bytes, &gens_bytes_aligned, &total_res, &total_com)) {
        return false;
    }

    auto* chunk = new (std::nothrow) tamarin::runtime::TamarinSlabChunk();
    if (!chunk) return false;

    size_t c_res = 0, c_com = 0;
    void* base = slab_acquire_backing(total_res, total_com, &c_res, &c_com);
    if (!base) {
        delete chunk;
        return false;
    }

    chunk->generations = reinterpret_cast<uint32_t*>(base);
    chunk->slots = reinterpret_cast<uint8_t*>(base) + gens_bytes_aligned;
    chunk->capacity = chunk_cap;
    chunk->count = 0;
    chunk->slot_offset = static_cast<uint32_t>(slab->capacity);
    chunk->memory_base = base;
    chunk->memory_reserved = c_res;
    chunk->memory_committed = c_com;
    chunk->next = nullptr;

    std::memset(chunk->generations, 0, gens_bytes);

    for (uint32_t i = 0; i < chunk_cap; ++i) {
        uint32_t nxt = (i + 1 < chunk_cap) ? (chunk->slot_offset + i + 1) : 0xFFFFFFFF;
        *reinterpret_cast<uint32_t*>(chunk->slots + static_cast<size_t>(i) * slab->slot_stride) = nxt;
    }

    chunk->free_head = chunk->slot_offset;

    if (!slab->chunks) {
        slab->chunks = chunk;
    } else {
        auto* curr = slab->chunks;
        while (curr->next) curr = curr->next;
        curr->next = chunk;
    }

    slab->free_head = chunk->slot_offset;
    slab->capacity += chunk_cap;
    return true;
}

void __tamarin_slab_init(tamarin::runtime::TamarinSlab* slab, size_t elem_size, size_t elem_align, size_t initial_cap) {
    if (!slab) return;
    std::memset(slab, 0, sizeof(tamarin::runtime::TamarinSlab));
    slab->free_head = 0xFFFFFFFF;

    if (initial_cap == 0) initial_cap = 64;
    if (initial_cap > 0xFFFFFFFFULL) return;

    // Intrusive free list stores next-slot uint32_t directly in each free slot (hence stride >= 4).
    size_t stride = std::max(elem_size, static_cast<size_t>(4));
    size_t align = std::max(elem_align, static_cast<size_t>(4));
    if (!tamarin::runtime::safeAlignUp(stride, align, &stride)) return;

    size_t gens_bytes = 0, gens_bytes_aligned = 0, total_res = 0, total_com = 0;
    if (!slab_compute_layout(initial_cap, stride, align,
                             &gens_bytes, &gens_bytes_aligned, &total_res, &total_com)) {
        return;
    }

    size_t c_res = 0, c_com = 0;
    void* base = slab_acquire_backing(total_res, total_com, &c_res, &c_com);
    if (!base) return;

    slab->generations = reinterpret_cast<uint32_t*>(base);
    slab->slots = reinterpret_cast<uint8_t*>(base) + gens_bytes_aligned;
    std::memset(slab->generations, 0, gens_bytes);

    for (size_t i = 0; i < initial_cap; ++i) {
        uint32_t nxt = (i + 1 < initial_cap) ? static_cast<uint32_t>(i + 1) : 0xFFFFFFFF;
        *reinterpret_cast<uint32_t*>(slab->slots + i * stride) = nxt;
    }

    slab->capacity = initial_cap;
    slab->count = 0;
    slab->free_head = 0;
    slab->elem_size = elem_size;
    slab->slot_stride = stride;
    slab->chunks = nullptr;
    slab->memory_base = base;
    slab->memory_reserved = c_res;
    slab->memory_committed = c_com;
}

// Returns 0 on failure; valid handles always carry an odd generation >= 1.
uint64_t __tamarin_slab_insert(tamarin::runtime::TamarinSlab* slab, const void* elem_val) {
    if (!slab || !slab->memory_base || slab->slot_stride == 0) return 0;
    while (slab->free_head == 0xFFFFFFFF) {
        if (!slab_grow_chunk(slab)) {
            return 0;
        }
    }

    while (slab->free_head != 0xFFFFFFFF) {
        uint32_t slot = static_cast<uint32_t>(slab->free_head);
        uint32_t* gen_ptr = nullptr;
        uint8_t* slot_ptr = nullptr;
        if (!find_slab_slot(slab, slot, &gen_ptr, &slot_ptr)) {
            return 0;
        }

        slab->free_head = *reinterpret_cast<uint32_t*>(slot_ptr);

        if (*gen_ptr >= SLAB_RETIRE_THRESHOLD) {
            *gen_ptr = SLAB_RETIRED_GEN;
            if (slab->free_head == 0xFFFFFFFF) {
                if (!slab_grow_chunk(slab)) {
                    return 0;
                }
            }
            continue;
        }

        uint32_t cur_gen = *gen_ptr;
        cur_gen++; // advances to odd = active
        *gen_ptr = cur_gen;

        std::memset(slot_ptr, 0, slab->slot_stride);
        if (elem_val && slab->elem_size > 0) {
            std::memcpy(slot_ptr, elem_val, slab->elem_size);
        }

        slab->count++;
        return (static_cast<uint64_t>(cur_gen) << 32) | static_cast<uint64_t>(slot);
    }
    return 0;
}

void __tamarin_slab_panic(uint32_t slot, uint32_t handle_gen, uint32_t actual_gen) {
    char buf[256];
    int len = std::snprintf(buf, sizeof(buf),
        "\nTAMARIN Panic: Invalid generational handle access! Slot: %u, Handle Gen: %u, Slot Gen: %u (use-after-free or invalid handle)\n",
        slot, handle_gen, actual_gen);
    if (len > 0) {
        size_t writeLen = std::min(static_cast<size_t>(len), sizeof(buf) - 1);
#ifdef _WIN32
        DWORD written = 0;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, static_cast<DWORD>(writeLen), &written, nullptr);
#else
        std::fwrite(buf, 1, writeLen, stderr);
#endif
    }
    std::exit(1);
}

int32_t __tamarin_slab_is_valid(const tamarin::runtime::TamarinSlab* slab, uint64_t handle) {
    if (!slab) return 0;
    uint32_t slot = static_cast<uint32_t>(handle & 0xFFFFFFFF);
    uint32_t gen = static_cast<uint32_t>(handle >> 32);
    if (gen == 0 || gen == SLAB_RETIRED_GEN || slot >= slab->capacity) return 0;

    uint32_t* gen_ptr = nullptr;
    uint8_t* slot_ptr = nullptr;
    if (!find_slab_slot(const_cast<tamarin::runtime::TamarinSlab*>(slab), slot, &gen_ptr, &slot_ptr)) {
        return 0;
    }

    if (*gen_ptr != SLAB_RETIRED_GEN && *gen_ptr == gen && (*gen_ptr & 1) != 0) return 1;
    return 0;
}

void* __tamarin_slab_get(tamarin::runtime::TamarinSlab* slab, uint64_t handle) {
    if (!slab) __tamarin_slab_panic(0, 0, 0);
    uint32_t slot = static_cast<uint32_t>(handle & 0xFFFFFFFF);
    uint32_t gen = static_cast<uint32_t>(handle >> 32);
    if (gen == 0 || gen == SLAB_RETIRED_GEN || slot >= slab->capacity) {
        __tamarin_slab_panic(slot, gen, 0);
    }

    uint32_t* gen_ptr = nullptr;
    uint8_t* slot_ptr = nullptr;
    if (!find_slab_slot(slab, slot, &gen_ptr, &slot_ptr)) {
        __tamarin_slab_panic(slot, gen, 0);
    }

    if (*gen_ptr == SLAB_RETIRED_GEN || *gen_ptr != gen || (*gen_ptr & 1) == 0) {
        __tamarin_slab_panic(slot, gen, *gen_ptr);
    }

    return slot_ptr;
}

int32_t __tamarin_slab_try_get(const tamarin::runtime::TamarinSlab* slab, uint64_t handle, void* out_val) {
    if (!__tamarin_slab_is_valid(slab, handle)) return 0;
    uint32_t slot = static_cast<uint32_t>(handle & 0xFFFFFFFF);
    uint32_t* gen_ptr = nullptr;
    uint8_t* slot_ptr = nullptr;
    find_slab_slot(const_cast<tamarin::runtime::TamarinSlab*>(slab), slot, &gen_ptr, &slot_ptr);
    if (out_val && slab->elem_size > 0) {
        std::memcpy(out_val, slot_ptr, slab->elem_size);
    }
    return 1;
}

int32_t __tamarin_slab_remove(tamarin::runtime::TamarinSlab* slab, uint64_t handle, void (*dtor)(void*)) {
    if (!__tamarin_slab_is_valid(slab, handle)) return 0;
    uint32_t slot = static_cast<uint32_t>(handle & 0xFFFFFFFF);
    uint32_t* gen_ptr = nullptr;
    uint8_t* slot_ptr = nullptr;
    find_slab_slot(slab, slot, &gen_ptr, &slot_ptr);

    if (dtor) {
        dtor(slot_ptr);
    }

    uint32_t new_gen = *gen_ptr + 1; // advances to even = free
    if (new_gen >= SLAB_RETIRE_THRESHOLD) {
        *gen_ptr = SLAB_RETIRED_GEN; // permanently retired
        slab->count--;
        return 1;
    }

    *gen_ptr = new_gen;
    *reinterpret_cast<uint32_t*>(slot_ptr) = static_cast<uint32_t>(slab->free_head);
    slab->free_head = slot;
    slab->count--;
    return 1;
}

uint64_t __tamarin_slab_count(const tamarin::runtime::TamarinSlab* slab) {
    return slab ? slab->count : 0;
}

uint64_t __tamarin_slab_capacity(const tamarin::runtime::TamarinSlab* slab) {
    return slab ? slab->capacity : 0;
}

void __tamarin_slab_clear(tamarin::runtime::TamarinSlab* slab, void (*dtor)(void*)) {
    if (!slab) return;

    // Destruct secondary chunks active items in LIFO reverse order
    std::vector<tamarin::runtime::TamarinSlabChunk*> chunk_list;
    for (auto* c = slab->chunks; c != nullptr; c = c->next) {
        chunk_list.push_back(c);
    }
    for (auto it = chunk_list.rbegin(); it != chunk_list.rend(); ++it) {
        auto* c = *it;
        for (int64_t i = static_cast<int64_t>(c->capacity) - 1; i >= 0; --i) {
            if (c->generations[i] != SLAB_RETIRED_GEN && (c->generations[i] & 1) != 0) {
                if (dtor) {
                    dtor(c->slots + static_cast<size_t>(i) * slab->slot_stride);
                }
                uint32_t ng = c->generations[i] + 1;
                if (ng >= SLAB_RETIRE_THRESHOLD) {
                    c->generations[i] = SLAB_RETIRED_GEN;
                } else {
                    c->generations[i] = ng;
                }
            }
        }
    }

    // Destruct primary chunk active items in reverse order
    uint32_t cap0 = slab->chunks ? slab->chunks->slot_offset : static_cast<uint32_t>(slab->capacity);
    for (int64_t i = static_cast<int64_t>(cap0) - 1; i >= 0; --i) {
        if (slab->generations[i] != SLAB_RETIRED_GEN && (slab->generations[i] & 1) != 0) {
            if (dtor) {
                dtor(slab->slots + static_cast<size_t>(i) * slab->slot_stride);
            }
            uint32_t ng = slab->generations[i] + 1;
            if (ng >= SLAB_RETIRE_THRESHOLD) {
                slab->generations[i] = SLAB_RETIRED_GEN;
            } else {
                slab->generations[i] = ng;
            }
        }
    }

    // Rebuild free list: ONLY include non-retired slots (< SLAB_RETIRE_THRESHOLD)
    slab->free_head = 0xFFFFFFFF;

    // From back to front
    for (auto it = chunk_list.rbegin(); it != chunk_list.rend(); ++it) {
        auto* c = *it;
        for (int64_t i = static_cast<int64_t>(c->capacity) - 1; i >= 0; --i) {
            if (c->generations[i] != SLAB_RETIRED_GEN && c->generations[i] < SLAB_RETIRE_THRESHOLD) {
                uint32_t s_idx = c->slot_offset + static_cast<uint32_t>(i);
                *reinterpret_cast<uint32_t*>(c->slots + static_cast<size_t>(i) * slab->slot_stride) = static_cast<uint32_t>(slab->free_head);
                slab->free_head = s_idx;
            }
        }
    }
    for (int64_t i = static_cast<int64_t>(cap0) - 1; i >= 0; --i) {
        if (slab->generations[i] != SLAB_RETIRED_GEN && slab->generations[i] < SLAB_RETIRE_THRESHOLD) {
            *reinterpret_cast<uint32_t*>(slab->slots + static_cast<size_t>(i) * slab->slot_stride) = static_cast<uint32_t>(slab->free_head);
            slab->free_head = static_cast<uint32_t>(i);
        }
    }

    slab->count = 0;
}

void __tamarin_slab_destroy(tamarin::runtime::TamarinSlab* slab, void (*dtor)(void*)) {
    if (!slab) return;
    if (slab->count > 0 && dtor) {
        __tamarin_slab_clear(slab, dtor);
    }

    auto* curr = slab->chunks;
    while (curr) {
        auto* nxt = curr->next;
        tamarin::runtime::t_chunk_cache.put(curr->memory_base, curr->memory_reserved, curr->memory_committed, curr->memory_committed);
        delete curr;
        curr = nxt;
    }
    slab->chunks = nullptr;

    if (slab->memory_base) {
        tamarin::runtime::t_chunk_cache.put(slab->memory_base, slab->memory_reserved, slab->memory_committed, slab->memory_committed);
        slab->memory_base = nullptr;
    }

    std::memset(slab, 0, sizeof(tamarin::runtime::TamarinSlab));
}

} // extern "C"
