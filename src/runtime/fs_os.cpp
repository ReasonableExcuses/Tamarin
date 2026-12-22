// fs_os.cpp - Portable filesystem, metadata, mmap, and process env runtime.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
  #include <stdlib.h>
  #include <sys/stat.h>
#else
  #include <fcntl.h>
  #include <sys/mman.h>
  #include <sys/stat.h>
  #include <unistd.h>
  #ifdef __APPLE__
    #include <crt_externs.h>
  #else
    #include <fstream>
  #endif
#endif

namespace {

static std::once_flag g_argsOnce;
static std::vector<std::string> g_args;

// Loads argv once per process: Win32 __argc/__argv, macOS _NSGetArg*, Linux /proc/self/cmdline.
static void ensureArgsLoaded() {
    std::call_once(g_argsOnce, []() {
#ifdef _WIN32
        int argc = __argc;
        char** argv = __argv;
        if (argv && argc > 0) {
            g_args.reserve(static_cast<size_t>(argc));
            for (int i = 0; i < argc; ++i) {
                g_args.emplace_back(argv[i] ? argv[i] : "");
            }
        }
#elif defined(__APPLE__)
        int* argcPtr = _NSGetArgc();
        char*** argvPtr = _NSGetArgv();
        if (argcPtr && argvPtr && *argvPtr && *argcPtr > 0) {
            g_args.reserve(static_cast<size_t>(*argcPtr));
            for (int i = 0; i < *argcPtr; ++i) {
                g_args.emplace_back((*argvPtr)[i] ? (*argvPtr)[i] : "");
            }
        }
#else
        std::ifstream f("/proc/self/cmdline", std::ios::binary);
        if (!f) return;
        std::string data((std::istreambuf_iterator<char>(f)),
                         std::istreambuf_iterator<char>());
        size_t start = 0;
        for (size_t i = 0; i < data.size(); ++i) {
            if (data[i] == '\0') {
                g_args.emplace_back(data.data() + start, i - start);
                start = i + 1;
            }
        }
        if (start < data.size()) {
            g_args.emplace_back(data.data() + start, data.size() - start);
        }
#endif
    });
}

// Copies s as NUL-terminated UTF-8/bytes into outBuf; returns byte length or -1 if truncated.
static int copyToBuf(const std::string& s, uint8_t* outBuf, int bufCap) {
    if (!outBuf || bufCap <= 0) return -1;
    if (s.size() >= static_cast<size_t>(bufCap)) return -1;
    if (!s.empty()) {
        std::memcpy(outBuf, s.data(), s.size());
    }
    outBuf[s.size()] = 0;
    return static_cast<int>(s.size());
}

} // namespace

extern "C" {

int tamarin_fs_is_dir(const char* path) {
    if (!path || path[0] == '\0') return 0;
    std::error_code ec;
    return std::filesystem::is_directory(std::filesystem::path(path), ec) ? 1 : 0;
}

int tamarin_fs_is_file(const char* path) {
    if (!path || path[0] == '\0') return 0;
    std::error_code ec;
    return std::filesystem::is_regular_file(std::filesystem::path(path), ec) ? 1 : 0;
}

// Win32 uses _stat64 for >2 GiB files; narrow paths use active code page unless UTF-8 manifest is set.
int64_t tamarin_fs_file_size(const char* path) {
    if (!path || path[0] == '\0') return -1;
#ifdef _WIN32
    struct _stat64 st {};
    if (_stat64(path, &st) != 0) return -1;
    return static_cast<int64_t>(st.st_size);
#else
    struct stat st {};
    if (stat(path, &st) != 0) return -1;
    return static_cast<int64_t>(st.st_size);
#endif
}

int64_t tamarin_fs_mtime_sec(const char* path) {
    if (!path || path[0] == '\0') return -1;
#ifdef _WIN32
    struct _stat64 st {};
    if (_stat64(path, &st) != 0) return -1;
    return static_cast<int64_t>(st.st_mtime);
#else
    struct stat st {};
    if (stat(path, &st) != 0) return -1;
    return static_cast<int64_t>(st.st_mtime);
#endif
}

int tamarin_fs_read_dir(const char* path, uint8_t* outBuf, int bufCap) {
    if (!path || path[0] == '\0' || !outBuf || bufCap <= 0) return -1;
    std::error_code ec;
    std::filesystem::directory_iterator it(std::filesystem::path(path), ec);
    if (ec) return -1;

    int pos = 0;
    for (const auto& entry : it) {
        std::string name = entry.path().filename().string();
        if (name.empty()) continue;
        // Need name.size() + 1 ('\n') + 1 ('\0')
        if (pos + static_cast<int>(name.size()) + 2 > bufCap) {
            return -1;
        }
        std::memcpy(outBuf + pos, name.data(), name.size());
        pos += static_cast<int>(name.size());
        outBuf[pos++] = '\n';
    }
    outBuf[pos] = 0;
    return pos;
}

// Writes typed records separated by '\n':
//   "D:<name>\n"          for directories
//   "F:<size>:<name>\n"   for regular files
// Win32 reads type and 64-bit size directly from WIN32_FIND_DATAA (skipping "." and "..")
// to avoid per-entry stat calls; POSIX relies on directory_iterator entry metadata.
int tamarin_fs_read_dir_typed(const char* path, uint8_t* outBuf, int bufCap) {
    if (!path || path[0] == '\0' || !outBuf || bufCap <= 0) return -1;
#ifdef _WIN32
    std::string pattern(path);
    if (pattern.back() != '\\' && pattern.back() != '/') {
        pattern.push_back('\\');
    }
    pattern.push_back('*');
    WIN32_FIND_DATAA ffd {};
    HANDLE hFind = FindFirstFileA(pattern.c_str(), &ffd);
    if (hFind == INVALID_HANDLE_VALUE) return -1;
    int pos = 0;
    do {
        const char* name = ffd.cFileName;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
            continue;
        }
        size_t nameLen = std::strlen(name);
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (pos + 2 + static_cast<int>(nameLen) + 2 > bufCap) {
                FindClose(hFind);
                return -1;
            }
            outBuf[pos++] = 'D';
            outBuf[pos++] = ':';
            std::memcpy(outBuf + pos, name, nameLen);
            pos += static_cast<int>(nameLen);
            outBuf[pos++] = '\n';
        } else {
            uint64_t sz = (static_cast<uint64_t>(ffd.nFileSizeHigh) << 32) |
                          static_cast<uint64_t>(ffd.nFileSizeLow);
            char header[32];
            int hlen = std::snprintf(header, sizeof(header), "F:%llu:", static_cast<unsigned long long>(sz));
            if (hlen <= 0 || pos + hlen + static_cast<int>(nameLen) + 2 > bufCap) {
                FindClose(hFind);
                return -1;
            }
            std::memcpy(outBuf + pos, header, static_cast<size_t>(hlen));
            pos += hlen;
            std::memcpy(outBuf + pos, name, nameLen);
            pos += static_cast<int>(nameLen);
            outBuf[pos++] = '\n';
        }
    } while (FindNextFileA(hFind, &ffd) != 0);
    FindClose(hFind);
    outBuf[pos] = 0;
    return pos;
#else
    std::error_code ec;
    std::filesystem::directory_iterator it(std::filesystem::path(path), ec);
    if (ec) return -1;
    int pos = 0;
    for (const auto& entry : it) {
        std::string name = entry.path().filename().string();
        if (name.empty()) continue;
        std::error_code tec;
        if (entry.is_directory(tec)) {
            if (pos + 2 + static_cast<int>(name.size()) + 2 > bufCap) return -1;
            outBuf[pos++] = 'D';
            outBuf[pos++] = ':';
            std::memcpy(outBuf + pos, name.data(), name.size());
            pos += static_cast<int>(name.size());
            outBuf[pos++] = '\n';
        } else if (entry.is_regular_file(tec)) {
            auto sz = entry.file_size(tec);
            if (tec) sz = 0;
            char header[32];
            int hlen = std::snprintf(header, sizeof(header), "F:%llu:", static_cast<unsigned long long>(sz));
            if (hlen <= 0 || pos + hlen + static_cast<int>(name.size()) + 2 > bufCap) return -1;
            std::memcpy(outBuf + pos, header, static_cast<size_t>(hlen));
            pos += hlen;
            std::memcpy(outBuf + pos, name.data(), name.size());
            pos += static_cast<int>(name.size());
            outBuf[pos++] = '\n';
        }
    }
    outBuf[pos] = 0;
    return pos;
#endif
}

// FlushFileBuffers requires GENERIC_WRITE on Win32; POSIX fsync accepts an O_RDONLY fd.
int tamarin_fs_sync(const char* path) {
    if (!path || path[0] == '\0') return -1;
#ifdef _WIN32
    HANDLE h = CreateFileA(path,
                           GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr,
                           OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) return -1;
    BOOL ok = FlushFileBuffers(h);
    CloseHandle(h);
    return ok ? 0 : -1;
#else
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return (rc == 0) ? 0 : -1;
#endif
}

// Maps the file read-only; closing the file/mapping handles (or fd) leaves the mapping valid.
void* tamarin_fs_mmap_ro(const char* path, int64_t* outLen) {
    if (!path || path[0] == '\0' || !outLen) return nullptr;
    *outLen = 0;
#ifdef _WIN32
    HANDLE hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER sz {};
    if (!GetFileSizeEx(hFile, &sz) || sz.QuadPart <= 0) {
        CloseHandle(hFile);
        return nullptr;
    }
    HANDLE hMap = CreateFileMappingA(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
    CloseHandle(hFile);
    if (!hMap) return nullptr;
    void* ptr = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(hMap);
    if (!ptr) return nullptr;
    *outLen = static_cast<int64_t>(sz.QuadPart);
    return ptr;
#else
    int fd = open(path, O_RDONLY);
    if (fd < 0) return nullptr;
    struct stat st {};
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return nullptr;
    }
    void* ptr = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED) return nullptr;
    *outLen = static_cast<int64_t>(st.st_size);
    return ptr;
#endif
}

// Win32 UnmapViewOfFile ignores len; POSIX munmap requires the original byte length.
void tamarin_fs_munmap(void* ptr, int64_t len) {
    if (!ptr) return;
#ifdef _WIN32
    (void)len;
    UnmapViewOfFile(ptr);
#else
    if (len > 0) {
        munmap(ptr, static_cast<size_t>(len));
    }
#endif
}

// Uses generic_string() (forward slashes) for consistent paths across Win32 and POSIX.
int tamarin_env_cwd(uint8_t* outBuf, int bufCap) {
    std::error_code ec;
    auto cwd = std::filesystem::current_path(ec);
    if (ec) return -1;
    return copyToBuf(cwd.generic_string(), outBuf, bufCap);
}

int tamarin_env_set_cwd(const char* path) {
    if (!path || path[0] == '\0') return -1;
    std::error_code ec;
    std::filesystem::current_path(std::filesystem::path(path), ec);
    return ec ? -1 : 0;
}

int tamarin_env_argc() {
    ensureArgsLoaded();
    return static_cast<int>(g_args.size());
}

int tamarin_env_argv(int idx, uint8_t* outBuf, int bufCap) {
    ensureArgsLoaded();
    if (idx < 0 || static_cast<size_t>(idx) >= g_args.size()) return -1;
    return copyToBuf(g_args[static_cast<size_t>(idx)], outBuf, bufCap);
}

} // extern "C"
