// package_manager.cpp - Troop scaffolding, build, test, and manifest operations.
#include "troop/package_manager.h"
#include "troop/version.h"
#include "tamarin/target/target_triple.h"
#include "tamarin/target/process_util.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <unistd.h>
#else
#include <unistd.h>
#endif

namespace troop {

static std::filesystem::path getSelfExeDir() {
#if defined(_WIN32)
    wchar_t buf[1024];
    DWORD len = GetModuleFileNameW(nullptr, buf, 1024);
    if (len > 0) {
        return std::filesystem::path(buf).parent_path();
    }
#elif defined(__APPLE__)
    char pathBuf[1024];
    uint32_t size = sizeof(pathBuf);
    if (_NSGetExecutablePath(pathBuf, &size) == 0) {
        std::error_code ec;
        return std::filesystem::canonical(pathBuf, ec).parent_path();
    }
#else
    char pathBuf[1024];
    ssize_t len = readlink("/proc/self/exe", pathBuf, sizeof(pathBuf) - 1);
    if (len > 0) {
        pathBuf[len] = '\0';
        std::error_code ec;
        return std::filesystem::canonical(pathBuf, ec).parent_path();
    }
#endif
    return std::filesystem::current_path();
}

// Search order: TAMARIN_STDLIB_DIR, exe-relative lib/, ancestor lib/ dirs, then source tree.
static std::optional<std::filesystem::path> findBundledSdkLibDir(const std::filesystem::path& targetDir,
                                                                 const std::string& sdkName) {
    std::error_code ec;
    auto hasSdk = [&](const std::filesystem::path& libDir) -> bool {
        auto cand = libDir / sdkName / "troop.toml";
        return std::filesystem::exists(cand, ec) && std::filesystem::is_regular_file(cand, ec);
    };

    std::vector<std::filesystem::path> candidates;
    if (const char* envLib = std::getenv("TAMARIN_STDLIB_DIR")) {
        candidates.emplace_back(envLib);
    }

    auto selfDir = getSelfExeDir();
    candidates.push_back(selfDir / "lib");
    candidates.push_back(selfDir.parent_path() / "lib");
    candidates.push_back(selfDir.parent_path().parent_path() / "lib");

    auto addAncestors = [&](std::filesystem::path base) {
        auto absBase = std::filesystem::weakly_canonical(base, ec);
        if (!ec && !absBase.empty()) base = absBase;
        for (int i = 0; i < 8; ++i) {
            candidates.push_back(base / "lib");
            if (!base.has_parent_path() || base.parent_path() == base) break;
            base = base.parent_path();
        }
    };
    addAncestors(targetDir);
    addAncestors(std::filesystem::current_path(ec));

    // Source-tree fallback for out-of-tree dev/scratch builds
    std::filesystem::path srcRoot = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
    candidates.push_back(srcRoot / "lib");

    for (const auto& c : candidates) {
        if (hasSdk(c)) {
            auto can = std::filesystem::canonical(c / sdkName, ec);
            if (!ec) return can;
            return (c / sdkName).lexically_normal();
        }
    }
    return std::nullopt;
}

static std::string makeDependencyPathString(const std::filesystem::path& targetDir,
                                            const std::filesystem::path& sdkPkgDir) {
    std::error_code ec;
    auto absTarget = std::filesystem::weakly_canonical(targetDir, ec);
    if (ec || absTarget.empty()) absTarget = std::filesystem::absolute(targetDir, ec);
    auto rel = std::filesystem::relative(sdkPkgDir, absTarget, ec);
    if (!ec && !rel.empty()) {
        std::string relStr = rel.generic_string();
        // Use relative path if it is reasonably local (no drive mismatch)
        if (relStr.find(':') == std::string::npos) {
            return relStr;
        }
    }
    return sdkPkgDir.generic_string();
}

std::filesystem::path PackageManager::getCompilerExecutable() {
    std::error_code ec;
    const char* envTam = std::getenv("TAMARIN_EXE");
    if (envTam && std::filesystem::exists(envTam, ec)) {
        return std::filesystem::path(envTam);
    }

    auto selfDir = getSelfExeDir();
    auto cand1 = selfDir / "tamarin.exe";
    if (std::filesystem::exists(cand1, ec)) return cand1;
    auto cand2 = selfDir / "tamarin";
    if (std::filesystem::exists(cand2, ec)) return cand2;

    auto cand3 = selfDir.parent_path() / "Release" / "tamarin.exe";
    if (std::filesystem::exists(cand3, ec)) return cand3;
    auto cand4 = selfDir.parent_path() / "Release" / "tamarin";
    if (std::filesystem::exists(cand4, ec)) return cand4;
    auto cand5 = selfDir.parent_path() / "tamarin";
    if (std::filesystem::exists(cand5, ec)) return cand5;

#if defined(_WIN32)
    return "tamarin.exe";
#else
    return "tamarin";
#endif
}

std::optional<std::filesystem::path> PackageManager::findManifest(const std::filesystem::path& startDir) {
    std::error_code ec;
    auto curr = std::filesystem::weakly_canonical(startDir, ec);
    if (ec || curr.empty()) curr = startDir;
    while (true) {
        auto manifestFile = curr / "troop.toml";
        if (std::filesystem::exists(manifestFile, ec)) {
            return manifestFile;
        }
        if (!curr.has_parent_path() || curr.parent_path() == curr) {
            break;
        }
        curr = curr.parent_path();
    }
    return std::nullopt;
}

// Scaffolds raylib-game / sdl3-app against a bundled SDK path dep when available,
// falling back to a local native/ folder with Windows lib-dirs and placeholder README.
static void applyTemplate(Manifest& m, const std::string& templateName, const std::filesystem::path& targetDir, const std::string& name) {
    std::error_code ec;
    if (templateName == "raylib-game" || templateName == "raylib") {
        m.package.entryPoint = "src/main.tmn";
        m.package.links = {"raylib"};
        m.targetConfigs["windows"].links = {"winmm", "gdi32", "user32", "shell32", "opengl32"};
        m.targetConfigs["linux"].links = {"m", "pthread", "dl", "GL", "rt", "X11"};
        m.targetConfigs["macos"].links = {"-framework OpenGL", "-framework Cocoa", "-framework IOKit", "-framework CoreVideo"};
        m.targetConfigs["macos"].libDirs = {"/opt/homebrew/lib", "/usr/local/lib"};

        if (auto sdkDir = findBundledSdkLibDir(targetDir, "raylib")) {
            DependencySpec dep;
            dep.name = "raylib";
            dep.sourceKind = DependencySourceKind::Path;
            dep.path = makeDependencyPathString(targetDir, *sdkDir);
            m.dependencies["raylib"] = std::move(dep);
        } else {
            std::filesystem::create_directories(targetDir / "native", ec);
            m.targetConfigs["windows"].libDirs = {"native"};
            std::ofstream readme(targetDir / "native" / "README.txt");
            if (readme.is_open()) {
                readme << "Place raylib.lib and raylib.dll here, or add raylib as a path dependency in troop.toml.\n";
            }
        }

        std::ofstream binSrc(targetDir / "src" / "main.tmn");
        if (binSrc.is_open()) {
            binSrc << "// " << name << " - Raylib 5.5 Game in Tamarin\n"
                   << "import raylib as rl;\n\n"
                   << "int main() {\n"
                   << "    rl::InitWindow(800, 450, \"Tamarin Raylib Game\");\n"
                   << "    rl::SetTargetFPS(60);\n\n"
                   << "    rl::Color bgColor = { 245u8, 245u8, 245u8, 255u8 };\n"
                   << "    rl::Color textColor = { 230u8, 41u8, 55u8, 255u8 };\n\n"
                   << "    while (!rl::WindowShouldClose()) {\n"
                   << "        rl::BeginDrawing();\n"
                   << "        rl::ClearBackground(bgColor);\n"
                   << "        rl::DrawText(\"Welcome to Tamarin + Raylib!\", 190, 200, 20, textColor);\n"
                   << "        rl::EndDrawing();\n"
                   << "    }\n\n"
                   << "    rl::CloseWindow();\n"
                   << "    return 0;\n"
                   << "}\n";
        }
    } else if (templateName == "sdl3-app" || templateName == "sdl3") {
        m.package.entryPoint = "src/main.tmn";
        m.package.links = {"SDL3"};
        m.targetConfigs["linux"].libDirs = {"/usr/local/lib"};
        m.targetConfigs["macos"].libDirs = {"/opt/homebrew/lib", "/usr/local/lib"};

        if (auto sdkDir = findBundledSdkLibDir(targetDir, "sdl3")) {
            DependencySpec dep;
            dep.name = "sdl3";
            dep.sourceKind = DependencySourceKind::Path;
            dep.path = makeDependencyPathString(targetDir, *sdkDir);
            m.dependencies["sdl3"] = std::move(dep);
        } else {
            std::filesystem::create_directories(targetDir / "native", ec);
            m.targetConfigs["windows"].libDirs = {"native"};
            std::ofstream readme(targetDir / "native" / "README.txt");
            if (readme.is_open()) {
                readme << "Place SDL3.lib and SDL3.dll here, or add sdl3 as a path dependency in troop.toml.\n";
            }
        }

        std::ofstream binSrc(targetDir / "src" / "main.tmn");
        if (binSrc.is_open()) {
            binSrc << "// " << name << " - SDL3 Application in Tamarin\n"
                   << "import sdl3 as sdl;\n\n"
                   << "int main() {\n"
                   << "    bool initOk = sdl::SDL_Init((u32)sdl::SDL_INIT_VIDEO);\n"
                   << "    if (!initOk) {\n"
                   << "        print(\"Failed to initialize SDL3: \");\n"
                   << "        print(sdl::SDL_GetError());\n"
                   << "        print(\"\\n\");\n"
                   << "        return 1;\n"
                   << "    }\n\n"
                   << "    *sdl::SDL_Window window = sdl::SDL_CreateWindow(\"Tamarin SDL3 App\", 800, 600, 0u64);\n"
                   << "    if (window == null) {\n"
                   << "        print(\"Failed to create SDL3 window\\n\");\n"
                   << "        sdl::SDL_Quit();\n"
                   << "        return 1;\n"
                   << "    }\n\n"
                   << "    bool running = true;\n"
                   << "    sdl::SDL_Event event;\n"
                   << "    while (running) {\n"
                   << "        while (sdl::SDL_PollEvent(&event)) {\n"
                   << "            // Process window/input events\n"
                   << "        }\n"
                   << "        running = false;\n"
                   << "    }\n\n"
                   << "    sdl::SDL_DestroyWindow(window);\n"
                   << "    sdl::SDL_Quit();\n"
                   << "    return 0;\n"
                   << "}\n";
        }
    }
}

bool PackageManager::newPackage(const std::filesystem::path& targetDir, const std::string& name, bool isLib, std::string& errorMsg, const std::string& templateName) {
    if (name.empty() || name == "." || name == "..") {
        errorMsg = "invalid package name '" + name + "'";
        return false;
    }

    std::error_code ec;
    if (std::filesystem::exists(targetDir, ec) && !std::filesystem::is_empty(targetDir, ec)) {
        errorMsg = "target directory already exists and is not empty: " + targetDir.string();
        return false;
    }

    std::filesystem::create_directories(targetDir / "src", ec);
    if (ec) {
        errorMsg = "failed to create src directory: " + ec.message();
        return false;
    }
    std::filesystem::create_directories(targetDir / "tests", ec);
    if (ec) {
        errorMsg = "failed to create tests directory: " + ec.message();
        return false;
    }

    Manifest m = Manifest::createDefault(name, isLib);
    if (!templateName.empty()) {
        applyTemplate(m, templateName, targetDir, name);
    }
    auto manifestPath = targetDir / "troop.toml";
    if (!m.saveToFile(manifestPath, errorMsg)) {
        return false;
    }

    // Write .gitignore
    {
        std::ofstream gi(targetDir / ".gitignore");
        if (gi.is_open()) {
            gi << "/bin/\n/build/\n/.troop/\ntroop.lock\n";
        }
    }

    // Write default source file if not created by template
    if (templateName.empty()) {
        if (isLib) {
            std::ofstream libSrc(targetDir / "src" / "lib.tam");
            if (libSrc.is_open()) {
                libSrc << "// " << name << " - Tamarin Library\n\n"
                       << "public int add(int a, int b) {\n"
                       << "    return a + b;\n"
                       << "}\n";
            }
        } else {
            std::ofstream binSrc(targetDir / "src" / "main.tam");
            if (binSrc.is_open()) {
                binSrc << "// " << name << " - Tamarin Application\n\n"
                       << "int main() {\n"
                       << "    println(\"Hello from " << name << "!\");\n"
                       << "    return 0;\n"
                       << "}\n";
            }
        }
    }

    // Write default basic test
    {
        std::ofstream testSrc(targetDir / "tests" / "test_basic.tam");
        if (testSrc.is_open()) {
            testSrc << "// Basic test for " << name << "\n\n"
                    << "int main() {\n"
                    << "    println(\"Test passed for " << name << "!\");\n"
                    << "    return 0;\n"
                    << "}\n";
        }
    }

    return true;
}

bool PackageManager::initPackage(const std::filesystem::path& targetDir, bool isLib, std::string& errorMsg, const std::string& templateName) {
    std::error_code ec;
    auto manifestPath = targetDir / "troop.toml";
    if (std::filesystem::exists(manifestPath, ec)) {
        errorMsg = "troop.toml already exists in: " + targetDir.string();
        return false;
    }

    std::string name = targetDir.filename().string();
    if (name.empty() || name == "." || name == "..") {
        auto can = std::filesystem::weakly_canonical(targetDir, ec);
        if (!ec) name = can.filename().string();
    }
    if (name.empty() || name == "." || name == "..") {
        name = "app";
    }

    Manifest m = Manifest::createDefault(name, isLib);
    std::filesystem::create_directories(targetDir / "src", ec);
    std::filesystem::create_directories(targetDir / "tests", ec);

    if (!templateName.empty()) {
        applyTemplate(m, templateName, targetDir, name);
    }
    if (!m.saveToFile(manifestPath, errorMsg)) {
        return false;
    }

    if (templateName.empty()) {
        auto entryFile = targetDir / (isLib ? "src/lib.tam" : "src/main.tam");
        if (!std::filesystem::exists(entryFile, ec)) {
            std::ofstream src(entryFile);
            if (isLib) {
                src << "public int add(int a, int b) {\n    return a + b;\n}\n";
            } else {
                src << "int main() {\n    println(\"Hello from " << name << "!\");\n    return 0;\n}\n";
            }
        }
    }

    return true;
}

// Without --locked, lockfile drift is ignored and troop.lock is rewritten after a green build.
static bool verifyLockfileConsistency(const std::filesystem::path& rootDir,
                                      const ResolutionResult& res,
                                      bool strictLocked,
                                      std::string& errorMsg) {
    std::error_code ec;
    auto lockPath = rootDir / "troop.lock";
    if (!std::filesystem::exists(lockPath, ec)) {
        if (strictLocked) {
            errorMsg = "troop.lock is missing and --locked was specified";
            return false;
        }
        return true;
    }

    std::string loadErr;
    auto existingLock = Lockfile::loadFromFile(lockPath, loadErr);
    if (!existingLock) {
        if (strictLocked) {
            errorMsg = "failed to read troop.lock under --locked: " + loadErr;
            return false;
        }
        return true;
    }

    if (!strictLocked) {
        return true;
    }

    for (const auto& dep : res.buildOrder) {
        const auto* lockedPkg = existingLock->findPackage(dep.name);
        if (!lockedPkg) {
            errorMsg = "troop.lock is out of date: missing package '" + dep.name + "'";
            return false;
        }
        if (!(lockedPkg->version == dep.version)) {
            errorMsg = "troop.lock mismatch for '" + dep.name + "': lockfile has " +
                       lockedPkg->version.toString() + ", resolved " + dep.version.toString();
            return false;
        }
        if (!lockedPkg->checksum.empty() && !dep.checksum.empty() && lockedPkg->checksum != dep.checksum) {
            errorMsg = "troop.lock checksum mismatch for '" + dep.name + "'";
            return false;
        }
    }
    return true;
}

// Collects native lib-dirs and links in leaves-first dependency order before the root package,
// resolving relative lib-dirs against each owning package's directory.
static void gatherLibDirsAndLinks(const Manifest& manifest,
                                  const ResolutionResult& res,
                                  const tamarin::target::TargetTriple& triple,
                                  std::vector<std::string>& allLibDirs,
                                  std::vector<std::string>& allLinks) {
    std::string osName;
    if (triple.isWindows()) osName = "windows";
    else if (triple.isMacOS()) osName = "macos";
    else if (triple.isLinux()) osName = "linux";

    auto rootDir = manifest.getPackageRootDir();

    for (const auto& dep : res.buildOrder) {
        for (const auto& d : dep.manifest.package.libDirs) {
            std::filesystem::path resolved = d;
            if (resolved.is_relative()) {
                resolved = dep.rootDir / resolved;
            }
            allLibDirs.push_back(resolved.string());
        }
        auto itTarget = dep.manifest.targetConfigs.find(osName);
        if (itTarget != dep.manifest.targetConfigs.end()) {
            for (const auto& d : itTarget->second.libDirs) {
                std::filesystem::path resolved = d;
                if (resolved.is_relative()) {
                    resolved = dep.rootDir / resolved;
                }
                allLibDirs.push_back(resolved.string());
            }
        }
        for (const auto& l : dep.manifest.package.links) {
            allLinks.push_back(l);
        }
        if (itTarget != dep.manifest.targetConfigs.end()) {
            for (const auto& l : itTarget->second.links) {
                allLinks.push_back(l);
            }
        }
    }

    for (const auto& d : manifest.package.libDirs) {
        std::filesystem::path resolved = d;
        if (resolved.is_relative()) {
            resolved = rootDir / resolved;
        }
        allLibDirs.push_back(resolved.string());
    }
    auto itRootTarget = manifest.targetConfigs.find(osName);
    if (itRootTarget != manifest.targetConfigs.end()) {
        for (const auto& d : itRootTarget->second.libDirs) {
            std::filesystem::path resolved = d;
            if (resolved.is_relative()) {
                resolved = rootDir / resolved;
            }
            allLibDirs.push_back(resolved.string());
        }
    }
    for (const auto& l : manifest.package.links) {
        allLinks.push_back(l);
    }
    if (itRootTarget != manifest.targetConfigs.end()) {
        for (const auto& l : itRootTarget->second.links) {
            allLinks.push_back(l);
        }
    }
}

// Copies top-level *.dll files from resolved libDirs alongside the built executable.
static void deployWindowsDlls(const std::vector<std::string>& libDirs,
                              const std::filesystem::path& rootDir,
                              const std::filesystem::path& destDir) {
    std::error_code ec;
    for (const auto& d : libDirs) {
        std::filesystem::path p(d);
        if (!p.is_absolute()) p = rootDir / p;
        if (std::filesystem::exists(p, ec) && std::filesystem::is_directory(p, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(p, ec)) {
                if (entry.is_regular_file(ec) && entry.path().extension() == ".dll") {
                    std::filesystem::copy_file(entry.path(), destDir / entry.path().filename(),
                        std::filesystem::copy_options::overwrite_existing, ec);
                }
            }
        }
    }
}

// Build pipeline: resolve DAG -> verify troop.lock (--locked) -> invoke tamarin with
// deduplicated -I/-L/-l flags -> copy Windows DLLs -> persist troop.lock on success.
int PackageManager::buildPackage(const std::filesystem::path& manifestPath,
                                 bool isRelease,
                                 const std::string& targetTriple,
                                 const std::vector<std::string>& extraArgs,
                                 bool locked) {
    std::string loadErr;
    auto manifest = Manifest::loadFromFile(manifestPath, loadErr);
    if (!manifest) {
        std::cerr << "troop: error: " << loadErr << "\n";
        return 1;
    }

    DependencyResolver resolver;
    auto res = resolver.resolve(*manifest);
    if (!res.success) {
        std::cerr << "troop: error: " << res.error << "\n";
        return 1;
    }

    auto rootDir = manifest->getPackageRootDir();
    std::string lockCheckErr;
    if (!verifyLockfileConsistency(rootDir, res, locked, lockCheckErr)) {
        std::cerr << "troop: error: " << lockCheckErr << "\n";
        return 1;
    }

    auto profile = isRelease ? manifest->profileRelease : manifest->profileDev;
    auto binDir = rootDir / "bin" / (isRelease ? "release" : "debug");
    std::error_code ec;
    std::filesystem::create_directories(binDir, ec);

    auto entryPath = manifest->getEntryPointPath();
    if (!std::filesystem::exists(entryPath, ec)) {
        std::cerr << "troop: error: entry point not found: " << entryPath.string() << "\n";
        return 1;
    }

    tamarin::target::TargetTriple triple = targetTriple.empty()
        ? tamarin::target::TargetTriple::getHost()
        : tamarin::target::TargetTriple::parse(targetTriple);
    std::string ext = (manifest->package.kind == "lib") ? triple.staticLibraryExtension() : triple.executableExtension();
    auto outBinary = binDir / (manifest->package.name + ext);

    auto compiler = getCompilerExecutable();
    std::vector<std::string> args;
    args.push_back(compiler.string());
    args.push_back("build");
    args.push_back(entryPath.string());
    args.push_back("-o");
    args.push_back(outBinary.string());

    int optLevel = std::clamp(profile.optLevel, 0, 3);
    args.push_back("-O" + std::to_string(optLevel));

    if (profile.fastMath) {
        args.push_back("--fast-math");
    }
    args.push_back(profile.crt == "static" ? "--static" : "--dynamic");

    if (manifest->package.kind == "lib") {
        args.push_back("--lib");
    }

    if (!targetTriple.empty()) {
        args.push_back("--target");
        args.push_back(targetTriple);
    }

    for (const auto& inc : res.includePaths) {
        args.push_back("-I");
        args.push_back(inc.string());
    }

    std::vector<std::string> allLibDirs;
    std::vector<std::string> allLinks;
    gatherLibDirsAndLinks(*manifest, res, triple, allLibDirs, allLinks);

    std::unordered_set<std::string> seenDirs;
    for (const auto& d : allLibDirs) {
        if (seenDirs.insert(d).second) {
            args.push_back("-L");
            args.push_back(d);
        }
    }

    std::unordered_set<std::string> seenLinks;
    for (const auto& l : allLinks) {
        if (seenLinks.insert(l).second) {
            args.push_back("-l");
            args.push_back(l);
        }
    }

    for (const auto& extra : extraArgs) {
        args.push_back(extra);
    }

    std::cout << "  Compiling " << manifest->package.name << " v" << manifest->package.version.toString()
              << " (" << (isRelease ? "release" : "debug") << ")...\n";

    int exitCode = tamarin::target::runProcess(args);
    if (exitCode == 0) {
        if (triple.isWindows()) {
            deployWindowsDlls(allLibDirs, rootDir, outBinary.parent_path());
        }

        // Persist troop.lock only after a successful build (unless --locked).
        if (!locked) {
            auto lockPath = rootDir / "troop.lock";
            std::string lockErr;
            if (!res.lockfile.saveToFile(lockPath, lockErr)) {
                std::cerr << "troop: warning: failed to write lockfile: " << lockErr << "\n";
            }
        }

        std::cout << "   Finished " << (isRelease ? "release [optimized]" : "dev [unoptimized]")
                  << " target(s) in " << outBinary.string() << "\n";
    } else {
        std::cerr << "troop: compilation failed with exit code " << exitCode << "\n";
    }

    return exitCode;
}

int PackageManager::runPackage(const std::filesystem::path& manifestPath,
                               bool isRelease,
                               const std::vector<std::string>& runArgs,
                               const std::string& targetTriple) {
    int buildExit = buildPackage(manifestPath, isRelease, targetTriple);
    if (buildExit != 0) return buildExit;

    std::string loadErr;
    auto manifest = Manifest::loadFromFile(manifestPath, loadErr);
    if (!manifest) return 1;

    if (manifest->package.kind == "lib") {
        std::cerr << "troop: cannot run a library package; use 'troop test' instead.\n";
        return 1;
    }

    auto rootDir = manifest->getPackageRootDir();
    auto binDir = rootDir / "bin" / (isRelease ? "release" : "debug");
    auto triple = targetTriple.empty()
        ? tamarin::target::TargetTriple::getHost()
        : tamarin::target::TargetTriple::parse(targetTriple);
    auto exePath = binDir / (manifest->package.name + triple.executableExtension());

    std::error_code ec;
    if (!std::filesystem::exists(exePath, ec)) {
        std::cerr << "troop: executable not found at: " << exePath.string() << "\n";
        return 1;
    }

    std::cout << "    Running `" << exePath.filename().string() << "`...\n";

    std::vector<std::string> execArgs;
    execArgs.push_back(exePath.string());
    for (const auto& arg : runArgs) {
        execArgs.push_back(arg);
    }

    return tamarin::target::runProcess(execArgs);
}

static bool isTestFileName(const std::filesystem::path& p) {
    std::string ext = p.extension().string();
    if (ext != ".tmn" && ext != ".tam") return false;
    std::string stem = p.stem().string();
    return stem.starts_with("test_") || stem.ends_with("_test");
}

static bool fileContainsMainEntry(const std::filesystem::path& p) {
    std::ifstream in(p);
    if (!in.is_open()) return false;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return content.find("main(") != std::string::npos || content.find("main (") != std::string::npos;
}

int PackageManager::testPackage(const std::filesystem::path& manifestPath, bool isRelease, bool locked) {
    std::string loadErr;
    auto manifest = Manifest::loadFromFile(manifestPath, loadErr);
    if (!manifest) {
        std::cerr << "troop: error: " << loadErr << "\n";
        return 1;
    }

    std::error_code ec;
    auto rootDir = manifest->getPackageRootDir();
    auto testsDir = rootDir / "tests";
    if (!std::filesystem::exists(testsDir, ec) || std::filesystem::is_empty(testsDir, ec)) {
        std::cout << "troop: no tests found in: " << testsDir.string() << "\n";
        return 0;
    }

    // Resolve both [dependencies] and [dev-dependencies]
    DependencyResolver resolver;
    auto res = resolver.resolve(*manifest, /*includeDev=*/true);
    if (!res.success) {
        std::cerr << "troop: error: " << res.error << "\n";
        return 1;
    }

    std::string lockCheckErr;
    if (!verifyLockfileConsistency(rootDir, res, locked, lockCheckErr)) {
        std::cerr << "troop: error: " << lockCheckErr << "\n";
        return 1;
    }

    // Recursively collect test_*.{tmn,tam} / *_test.{tmn,tam}; fall back to files defining main(.
    std::vector<std::filesystem::path> testFiles;
    std::vector<std::filesystem::path> fallbackMainFiles;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(testsDir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        std::string ext = entry.path().extension().string();
        if (ext != ".tmn" && ext != ".tam") continue;
        if (isTestFileName(entry.path())) {
            testFiles.push_back(entry.path());
        } else if (fileContainsMainEntry(entry.path())) {
            fallbackMainFiles.push_back(entry.path());
        }
    }
    if (testFiles.empty()) {
        testFiles = std::move(fallbackMainFiles);
    }
    std::sort(testFiles.begin(), testFiles.end());

    if (testFiles.empty()) {
        std::cout << "troop: no test files (*_test.tmn / test_*.tmn) found in: " << testsDir.string() << "\n";
        return 0;
    }

    auto binTestsDir = rootDir / "bin" / "tests";
    std::filesystem::create_directories(binTestsDir, ec);

    auto hostTriple = tamarin::target::TargetTriple::getHost();
    std::vector<std::string> allLibDirs;
    std::vector<std::string> allLinks;
    gatherLibDirsAndLinks(*manifest, res, hostTriple, allLibDirs, allLinks);

    if (hostTriple.isWindows()) {
        deployWindowsDlls(allLibDirs, rootDir, binTestsDir);
    }

    std::vector<std::string> baseFlags;
    std::unordered_set<std::string> seenIncs;
    for (const auto& inc : res.includePaths) {
        if (seenIncs.insert(inc.string()).second) {
            baseFlags.push_back("-I");
            baseFlags.push_back(inc.string());
        }
    }
    // Allow tests to import shared helper modules from tests/
    if (seenIncs.insert(testsDir.string()).second) {
        baseFlags.push_back("-I");
        baseFlags.push_back(testsDir.string());
    }

    std::unordered_set<std::string> seenDirs;
    for (const auto& d : allLibDirs) {
        if (seenDirs.insert(d).second) {
            baseFlags.push_back("-L");
            baseFlags.push_back(d);
        }
    }
    std::unordered_set<std::string> seenLinks;
    for (const auto& l : allLinks) {
        if (seenLinks.insert(l).second) {
            baseFlags.push_back("-l");
            baseFlags.push_back(l);
        }
    }

    auto compiler = getCompilerExecutable();
    auto profile = isRelease ? manifest->profileRelease : manifest->profileDev;
    int optLevel = std::clamp(profile.optLevel, 0, 3);
    int passed = 0;
    int failed = 0;

    // Flatten relative test paths into bin/tests/ so nested tests cannot collide on filename.
    for (const auto& testFile : testFiles) {
        auto relTest = std::filesystem::relative(testFile, testsDir, ec);
        std::string testDisplayName = (!ec && !relTest.empty()) ? relTest.generic_string() : testFile.stem().string();
        std::string flatExeStem = testDisplayName;
        std::replace(flatExeStem.begin(), flatExeStem.end(), '/', '_');
        std::replace(flatExeStem.begin(), flatExeStem.end(), '.', '_');
        auto outTestExe = binTestsDir / (flatExeStem + hostTriple.executableExtension());

        std::vector<std::string> buildArgs;
        buildArgs.push_back(compiler.string());
        buildArgs.push_back("build");
        buildArgs.push_back(testFile.string());
        buildArgs.push_back("-o");
        buildArgs.push_back(outTestExe.string());
        buildArgs.push_back("-O" + std::to_string(optLevel));
        if (profile.fastMath) {
            buildArgs.push_back("--fast-math");
        }
        buildArgs.push_back(profile.crt == "static" ? "--static" : "--dynamic");
        for (const auto& f : baseFlags) {
            buildArgs.push_back(f);
        }

        int compileRes = tamarin::target::runProcess(buildArgs);
        if (compileRes != 0) {
            std::cout << " [FAIL] " << testDisplayName << " (compile failed)\n";
            failed++;
            continue;
        }

        int runRes = tamarin::target::runProcess({outTestExe.string()});
        if (runRes == 0) {
            std::cout << " [PASS] " << testDisplayName << "\n";
            passed++;
        } else {
            std::cout << " [FAIL] " << testDisplayName << " (exit code " << runRes << ")\n";
            failed++;
        }
    }

    std::cout << "\nTest Result: " << (failed == 0 ? "PASSED" : "FAILED")
              << " (" << passed << " passed, " << failed << " failed)\n";
    return failed == 0 ? 0 : 1;
}

int PackageManager::checkPackage(const std::filesystem::path& manifestPath,
                                 const std::string& targetTriple,
                                 const std::vector<std::string>& extraArgs) {
    std::string loadErr;
    auto manifest = Manifest::loadFromFile(manifestPath, loadErr);
    if (!manifest) {
        std::cerr << "troop: error: " << loadErr << "\n";
        return 1;
    }

    DependencyResolver resolver;
    auto res = resolver.resolve(*manifest);
    if (!res.success) {
        std::cerr << "troop: error: " << res.error << "\n";
        return 1;
    }

    std::error_code ec;
    auto entryPath = manifest->getEntryPointPath();
    if (!std::filesystem::exists(entryPath, ec)) {
        std::cerr << "troop: error: entry point not found: " << entryPath.string() << "\n";
        return 1;
    }

    auto compiler = getCompilerExecutable();
    std::vector<std::string> args;
    args.push_back(compiler.string());
    args.push_back("check");
    if (manifest->package.kind == "lib") {
        args.push_back("--lib");
    }
    if (!targetTriple.empty()) {
        args.push_back("--target");
        args.push_back(targetTriple);
    }
    args.push_back(entryPath.string());

    for (const auto& inc : res.includePaths) {
        args.push_back("-I");
        args.push_back(inc.string());
    }
    for (const auto& extra : extraArgs) {
        args.push_back(extra);
    }

    std::cout << "    Checking " << manifest->package.name << " v" << manifest->package.version.toString() << "...\n";

    int exitCode = tamarin::target::runProcess(args);
    if (exitCode == 0) {
        std::cout << "    Finished dev target(s) [checked]\n";
    }
    return exitCode;
}

bool PackageManager::addDependency(const std::filesystem::path& manifestPath, const std::string& depName, const DependencySpec& spec, std::string& errorMsg, bool isDev) {
    auto manifest = Manifest::loadFromFile(manifestPath, errorMsg);
    if (!manifest) return false;

    if (isDev) {
        manifest->devDependencies[depName] = spec;
    } else {
        manifest->dependencies[depName] = spec;
    }
    if (!manifest->saveToFile(manifestPath, errorMsg)) return false;

    // Re-resolve and update lockfile if resolution succeeds
    DependencyResolver resolver;
    auto res = resolver.resolve(*manifest);
    if (res.success) {
        auto rootDir = manifest->getPackageRootDir();
        res.lockfile.saveToFile(rootDir / "troop.lock", errorMsg);
    }

    return true;
}

bool PackageManager::removeDependency(const std::filesystem::path& manifestPath, const std::string& depName, std::string& errorMsg) {
    auto manifest = Manifest::loadFromFile(manifestPath, errorMsg);
    if (!manifest) return false;

    bool found = false;
    auto it = manifest->dependencies.find(depName);
    if (it != manifest->dependencies.end()) {
        manifest->dependencies.erase(it);
        found = true;
    }
    auto itDev = manifest->devDependencies.find(depName);
    if (itDev != manifest->devDependencies.end()) {
        manifest->devDependencies.erase(itDev);
        found = true;
    }

    if (!found) {
        errorMsg = "dependency `" + depName + "` not found in `troop.toml`";
        return false;
    }

    if (!manifest->saveToFile(manifestPath, errorMsg)) return false;

    // Re-resolve and update lockfile
    DependencyResolver resolver;
    auto res = resolver.resolve(*manifest);
    if (res.success) {
        auto rootDir = manifest->getPackageRootDir();
        res.lockfile.saveToFile(rootDir / "troop.lock", errorMsg);
    }

    return true;
}

static void printTreeRecursive(const std::string& pkgName,
                               const std::map<std::string, ResolvedDependency>& packages,
                               const std::string& prefix,
                               bool isLast,
                               bool isDevRoot,
                               std::set<std::string>& globallyExpanded) {
    auto it = packages.find(pkgName);
    if (it == packages.end()) return;

    const auto& dep = it->second;
    // Collapse repeated diamond dependencies with "(*)" after their first expansion.
    bool alreadyExpanded = (globallyExpanded.count(pkgName) > 0);
    std::cout << prefix << (isLast ? "\\-- " : "|-- ")
              << dep.name << " v" << dep.version.toString();
    if (!dep.source.empty() && dep.source != "root") {
        std::cout << " (" << (dep.rootDir.empty() ? dep.source : dep.rootDir.string()) << ")";
    }
    if (isDevRoot) {
        std::cout << " [dev]";
    }
    if (alreadyExpanded && !dep.directDeps.empty()) {
        std::cout << " (*)";
    } else if (alreadyExpanded) {
        std::cout << " (*)";
    }
    std::cout << "\n";

    if (alreadyExpanded) {
        return;
    }
    globallyExpanded.insert(pkgName);

    std::string childPrefix = prefix + (isLast ? "    " : "|   ");
    for (size_t i = 0; i < dep.directDeps.size(); ++i) {
        bool childLast = (i + 1 == dep.directDeps.size());
        printTreeRecursive(dep.directDeps[i], packages, childPrefix, childLast, false, globallyExpanded);
    }
}

int PackageManager::printTree(const std::filesystem::path& manifestPath) {
    std::string loadErr;
    auto manifest = Manifest::loadFromFile(manifestPath, loadErr);
    if (!manifest) {
        std::cerr << "troop: error: " << loadErr << "\n";
        return 1;
    }

    DependencyResolver resolver;
    auto res = resolver.resolve(*manifest, /*includeDev=*/true);
    if (!res.success) {
        std::cerr << "troop: error: " << res.error << "\n";
        return 1;
    }

    auto rootDir = manifest->getPackageRootDir();
    std::cout << manifest->package.name << " v" << manifest->package.version.toString()
              << " (" << rootDir.string() << ")\n";

    struct RootEdge {
        std::string name;
        bool isDev;
    };
    std::vector<RootEdge> rootDirectDeps;
    for (const auto& [name, _] : manifest->dependencies) {
        rootDirectDeps.push_back({name, false});
    }
    for (const auto& [name, _] : manifest->devDependencies) {
        if (!manifest->dependencies.count(name)) {
            rootDirectDeps.push_back({name, true});
        }
    }

    std::set<std::string> globallyExpanded;
    for (size_t i = 0; i < rootDirectDeps.size(); ++i) {
        bool isLast = (i + 1 == rootDirectDeps.size());
        printTreeRecursive(rootDirectDeps[i].name, res.packages, "", isLast, rootDirectDeps[i].isDev, globallyExpanded);
    }
    return 0;
}

bool PackageManager::clean(const std::filesystem::path& manifestPath, std::string& errorMsg) {
    auto manifest = Manifest::loadFromFile(manifestPath, errorMsg);
    if (!manifest) return false;

    auto rootDir = manifest->getPackageRootDir();
    std::error_code ec;
    std::filesystem::remove_all(rootDir / "bin", ec);
    std::filesystem::remove_all(rootDir / "build", ec);
    std::filesystem::remove_all(rootDir / ".troop", ec);
    return true;
}

} // namespace troop
