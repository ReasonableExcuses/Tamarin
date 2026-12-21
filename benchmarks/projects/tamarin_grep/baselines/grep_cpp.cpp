#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

static inline uint8_t ascii_lower(uint8_t b) {
    return (b >= 'A' && b <= 'Z') ? static_cast<uint8_t>(b + 32) : b;
}

static bool should_skip_dir(std::string_view name) {
    return name == ".git" || name == "build" || name == "node_modules" ||
           name == "target" || name == ".vs" || name == "__pycache__";
}

static bool is_binary_prefix(const uint8_t* buf, size_t n) {
    size_t limit = std::min<size_t>(n, 1024);
    for (size_t i = 0; i < limit; ++i) {
        if (buf[i] == 0) return true;
    }
    return false;
}

static void build_skip_table(const uint8_t* pat, int patLen, std::array<int, 256>& skip, bool ignoreCase) {
    skip.fill(patLen);
    int last = patLen - 1;
    for (int i = 0; i < last; ++i) {
        int shift = last - i;
        uint8_t ch = pat[i];
        if (ignoreCase) {
            uint8_t lo = ascii_lower(ch);
            skip[lo] = shift;
            if (lo >= 'a' && lo <= 'z') skip[lo - 32] = shift;
        } else {
            skip[ch] = shift;
        }
    }
}

static int horspool_find(const uint8_t* buf, int bufLen, int start,
                         const uint8_t* pat, int patLen,
                         const std::array<int, 256>& skip, bool ignoreCase) {
    if (patLen <= 0 || bufLen - start < patLen) return -1;
    int last = patLen - 1;
    int maxPos = bufLen - patLen;
    int pos = start;
    if (!ignoreCase) {
        uint8_t lastByte = pat[last];
        while (pos <= maxPos) {
            uint8_t c = buf[pos + last];
            if (c == lastByte) {
                int j = last - 1;
                while (j >= 0 && buf[pos + j] == pat[j]) --j;
                if (j < 0) return pos;
            }
            pos += skip[c];
        }
        return -1;
    }
    uint8_t lastLo = ascii_lower(pat[last]);
    while (pos <= maxPos) {
        uint8_t c = buf[pos + last];
        if (ascii_lower(c) == lastLo) {
            int j = last - 1;
            while (j >= 0 && ascii_lower(buf[pos + j]) == ascii_lower(pat[j])) --j;
            if (j < 0) return pos;
        }
        pos += skip[c];
    }
    return -1;
}

static int count_newlines(const uint8_t* buf, int from, int to) {
    int count = 0;
    for (int i = from; i < to; ++i) {
        if (buf[i] == '\n') ++count;
    }
    return count;
}

static void search_file(const fs::path& p, uint64_t knownSize, const std::string& pat,
                        const std::array<int, 256>& skip,
                        bool ignoreCase, bool benchMode, bool countOnly,
                        int64_t& totalFiles, int64_t& totalBytes,
                        int64_t& totalMatches, int64_t& lineSum,
                        std::vector<uint8_t>& scratch) {
    uint64_t fsz = knownSize;
    if (fsz == 0 || fsz > 16777216ULL) return;
    if (scratch.size() < fsz) {
        size_t cap = std::max<size_t>(scratch.size(), 65536);
        while (cap < fsz) cap *= 2;
        scratch.resize(cap);
    }
    FILE* fp = std::fopen(p.string().c_str(), "rb");
    if (!fp) return;
    size_t n = std::fread(scratch.data(), 1, static_cast<size_t>(fsz), fp);
    std::fclose(fp);
    if (n == 0 || is_binary_prefix(scratch.data(), n)) return;

    ++totalFiles;
    totalBytes += static_cast<int64_t>(n);

    int patLen = static_cast<int>(pat.size());
    const uint8_t* patPtr = reinterpret_cast<const uint8_t*>(pat.data());
    int bufLen = static_cast<int>(n);
    int fileMatches = 0;
    int pos = 0;
    int lineNum = 1;
    int lastCounted = 0;

    while (pos <= bufLen - patLen) {
        int hit = horspool_find(scratch.data(), bufLen, pos, patPtr, patLen, skip, ignoreCase);
        if (hit < 0) break;
        lineNum += count_newlines(scratch.data(), lastCounted, hit);
        lastCounted = hit;
        ++fileMatches;
        ++totalMatches;
        lineSum += lineNum;
        if (!benchMode && !countOnly) {
            std::cout << p.generic_string() << ":" << lineNum << "\n";
        }
        int nl = hit;
        while (nl < bufLen && scratch[nl] != '\n') ++nl;
        if (nl >= bufLen) break;
        pos = nl + 1;
    }
    if (!benchMode && countOnly && fileMatches > 0) {
        std::cout << p.generic_string() << ":" << fileMatches << "\n";
    }
}

static void walk_and_search(const fs::path& root, const std::string& pat,
                            const std::array<int, 256>& skip,
                            bool ignoreCase, bool benchMode, bool countOnly,
                            int64_t& totalFiles, int64_t& totalBytes,
                            int64_t& totalMatches, int64_t& lineSum,
                            std::vector<uint8_t>& scratch) {
    std::error_code ec;
    if (fs::is_regular_file(root, ec)) {
        auto sz = fs::file_size(root, ec);
        if (!ec) search_file(root, sz, pat, skip, ignoreCase, benchMode, countOnly,
                             totalFiles, totalBytes, totalMatches, lineSum, scratch);
        return;
    }
    if (!fs::is_directory(root, ec)) return;

    std::vector<fs::path> stack{root};
    while (!stack.empty()) {
        fs::path cur = std::move(stack.back());
        stack.pop_back();
        fs::directory_iterator it(cur, ec);
        if (ec) { ec.clear(); continue; }
        for (const auto& entry : it) {
            auto name = entry.path().filename().string();
            std::error_code tec;
            if (entry.is_directory(tec)) {
                if (!should_skip_dir(name)) stack.push_back(entry.path());
            } else if (entry.is_regular_file(tec)) {
                auto sz = entry.file_size(tec);
                if (!tec) search_file(entry.path(), sz, pat, skip, ignoreCase, benchMode, countOnly,
                                      totalFiles, totalBytes, totalMatches, lineSum, scratch);
            }
        }
    }
}

int main(int argc, char** argv) {
    std::string pat;
    std::string root = ".";
    bool ignoreCase = false;
    bool benchMode = false;
    bool countOnly = false;
    int reps = 1;
    int posIdx = 0;

    for (int i = 1; i < argc; ++i) {
        std::string_view a(argv[i]);
        if (a == "-i" || a == "--ignore-case") ignoreCase = true;
        else if (a == "--bench") benchMode = true;
        else if (a == "-c" || a == "--count") countOnly = true;
        else if (a == "--reps" && i + 1 < argc) reps = std::max(1, std::atoi(argv[++i]));
        else if (posIdx == 0) { pat = std::string(a); ++posIdx; }
        else if (posIdx == 1) { root = std::string(a); ++posIdx; }
    }
    if (pat.empty()) return 1;

    std::array<int, 256> skip{};
    build_skip_table(reinterpret_cast<const uint8_t*>(pat.data()), static_cast<int>(pat.size()), skip, ignoreCase);
    std::vector<uint8_t> scratch(65536);

    int64_t totalFiles = 0, totalBytes = 0, totalMatches = 0, lineSum = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (int r = 0; r < reps; ++r) {
        totalFiles = totalBytes = totalMatches = lineSum = 0;
        walk_and_search(root, pat, skip, ignoreCase, benchMode, countOnly,
                        totalFiles, totalBytes, totalMatches, lineSum, scratch);
    }
    auto t1 = std::chrono::steady_clock::now();

    if (benchMode) {
        double elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        double totalMB = (static_cast<double>(totalBytes) * reps) / (1024.0 * 1024.0);
        double mbPerSec = totalMB / (elapsedMs / 1000.0);
        std::printf("cpp20-grep: files=%lld bytes=%lld matches=%lld line_sum=%lld reps=%d elapsed_ms=%.4f throughput_MBs=%.3f\n",
                    (long long)totalFiles, (long long)totalBytes,
                    (long long)totalMatches, (long long)lineSum,
                    reps, elapsedMs, mbPerSec);
    }
    return 0;
}
